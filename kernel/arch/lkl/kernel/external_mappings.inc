/*
 * external_tasks.c: external mappings: aliases, create/split/clone, pin, begin/end.
 * Part of external_tasks.c, #included by it in place (one translation unit);
 * not compiled on its own.
 */

#ifdef CONFIG_LKL_SMP
/*
 * Index lock: short lookup/reference/busy transitions; never held across
 * MM, VFS or host calls. Busy pins a map from lookup to operation end.
 *
 * Notifier lock: serializes registration/unregistration and list lookup.
 * MMU callbacks do not acquire it or the index lock.
 *
 * Alias mutex: serializes revocation, callbacks, and alias publication.
 * The alias spinlock covers short list/count transitions and the
 * nonblocking notifier path. It may nest under the index lock or alias mutex.
 * Neither the alias mutex nor spinlock is held while acquiring mmap_lock.
 */
static DEFINE_SPINLOCK(external_mapping_index_lock);
static DEFINE_MUTEX(external_notifier_lock);
static DEFINE_MUTEX(external_alias_lock);
static DEFINE_SPINLOCK(external_alias_state_lock);
static unsigned int external_blockable_invalidations;
static unsigned int external_aliases;
static bool external_resume_pending;
#define mapping_index_lock() spin_lock(&external_mapping_index_lock)
#define mapping_index_unlock() spin_unlock(&external_mapping_index_lock)
#define mapping_notifier_lock() mutex_lock(&external_notifier_lock)
#define mapping_notifier_unlock() mutex_unlock(&external_notifier_lock)
#define mapping_alias_lock() mutex_lock(&external_alias_lock)
#define mapping_alias_unlock() mutex_unlock(&external_alias_lock)
#define mapping_alias_state_lock() spin_lock(&external_alias_state_lock)
#define mapping_alias_state_unlock() spin_unlock(&external_alias_state_lock)

static void external_mapping_set_idle(struct lkl_mapping *map)
{
	mapping_index_lock();
	map->busy = false;
	mapping_index_unlock();
}

static bool external_mapping_notifiers_present(void)
{
	bool present;

	mapping_notifier_lock();
	present = !list_empty(&external_mapping_notifiers);
	mapping_notifier_unlock();
	return present;
}
#endif

static struct lkl_mapping *external_mapping_find(u64 id)
{
	if (!id || id > U32_MAX)
		return NULL;
	return xa_load(&external_mappings, (unsigned long)id);
}

static int external_mapping_prot(u32 prot)
{
	if (prot & PROT_EXEC)
		return -EOPNOTSUPP;
	return prot & ~(PROT_READ | PROT_WRITE) ? -EINVAL : 0;
}

static bool external_mapping_range(struct lkl_mapping *map, u64 offset,
				   u64 length)
{
	return length && offset < map->length && length <= map->length - offset;
}

static struct lkl_mapping_notifier *
external_mapping_notifier_find(struct mm_struct *mm)
{
	struct lkl_mapping_notifier *mapping_notifier;

	list_for_each_entry(mapping_notifier, &external_mapping_notifiers, list)
		if (mapping_notifier->mm == mm)
			return mapping_notifier;
	return NULL;
}

static bool external_alias_intersects(
	const struct lkl_persistent_alias *alias, unsigned long start,
	unsigned long end)
{
	unsigned long alias_start = alias->map->address + alias->page_offset;
	unsigned long alias_end = alias_start +
				  (alias->nr_pages << PAGE_SHIFT);

	return alias_start < end && start < alias_end;
}

/*
 * Returning from the host callback is the revocation acknowledgement: the
 * supervisor has stopped every worker that can use this alias and made the
 * entire reported interval inaccessible. Only then may Linux dirty and drop
 * its pins. The callback must not enter LKL or wait for a thread that does.
 */
static void external_mapping_revoke_alias(
	struct lkl_persistent_alias *alias)
{
	WRITE_ONCE(alias->revoke_pending, true);
	external_mapping_revoke_handler(external_mapping_revoke_opaque,
		alias->mapping_id, alias->page_offset, alias->nr_pages);
#ifdef CONFIG_LKL_SMP
	mapping_alias_state_lock();
#endif
	list_del(&alias->map_node);
	list_del(&alias->mm_node);
#ifdef CONFIG_LKL_SMP
	external_aliases--;
	external_resume_pending = true;
	mapping_alias_state_unlock();
#endif
	unpin_user_pages_dirty_lock(alias->pages, alias->nr_pages,
				    alias->access & LKL_MAPPING_WRITE);
	kfree(alias);
}

/*
 * A zero page count is the completion edge paired with every successful
 * revoke callback. The host may restore native aliases here because Linux
 * has finished the page-table invalidation, rather than guessing completion
 * from whichever external syscall happens to return first.
 */
static void external_mapping_resume_aliases(void)
{
#ifdef CONFIG_LKL_SMP
	if (external_blockable_invalidations || !external_resume_pending)
		return;
#endif
	if (external_mapping_revoke_handler)
		external_mapping_revoke_handler(external_mapping_revoke_opaque,
			0, 0, 0);
#ifdef CONFIG_LKL_SMP
	mapping_alias_state_lock();
	external_resume_pending = false;
	mapping_alias_state_unlock();
#endif
}

static void external_mapping_revoke_range(struct lkl_mapping *map,
					  u64 offset, u64 length)
{
	struct lkl_persistent_alias *alias, *next;
	unsigned long start = map->address + (offset & PAGE_MASK);
	unsigned long end = map->address +
		PAGE_ALIGN(offset + length);

#ifdef CONFIG_LKL_SMP
	mapping_alias_lock();
	external_blockable_invalidations++;
#endif
	list_for_each_entry_safe(alias, next, &map->aliases, map_node)
		if (external_alias_intersects(alias, start, end))
			external_mapping_revoke_alias(alias);
#ifdef CONFIG_LKL_SMP
	mapping_alias_unlock();
#endif
}

#ifdef CONFIG_LKL_SMP
static void external_mapping_finish_revoke(void)
{
	mapping_alias_lock();
	external_blockable_invalidations--;
	external_mapping_resume_aliases();
	mapping_alias_unlock();
}
#endif

static bool external_mapping_has_alias(struct lkl_mapping *map,
				       u64 offset, u64 length)
{
	struct lkl_persistent_alias *alias;
	unsigned long start = map->address + (offset & PAGE_MASK);
	unsigned long end = map->address + PAGE_ALIGN(offset + length);
#ifdef CONFIG_LKL_SMP
	bool found = false;

	mapping_alias_state_lock();
	list_for_each_entry(alias, &map->aliases, map_node) {
		if (external_alias_intersects(alias, start, end)) {
			found = true;
			break;
		}
	}
	mapping_alias_state_unlock();
	return found;
#else

	list_for_each_entry(alias, &map->aliases, map_node)
		if (external_alias_intersects(alias, start, end))
			return true;
	return false;
#endif
}

#ifdef CONFIG_MMU_NOTIFIER
#ifdef CONFIG_LKL_SMP
/*
 * The nonblocking path cannot revoke aliases. A separate gate without
 * an end callback can fail; the MMU core still balances the tracking
 * notifier's successful start. The tracker is registered last, so it
 * starts first and blocks alias publication before the gate reads it.
 */
static int external_mapping_notifier_nonblock_gate(
	struct mmu_notifier *notifier, const struct mmu_notifier_range *range)
{
	struct lkl_mapping_notifier *mn =
		container_of(notifier, struct lkl_mapping_notifier, nonblock_gate);
	struct lkl_persistent_alias *alias;
	int ret = 0;

	if (!mmu_notifier_range_blockable(range)) {
		mapping_alias_state_lock();
		/* Restore of an already revoked alias may still be pending. */
		if (external_resume_pending) {
			ret = -EAGAIN;
		} else {
			list_for_each_entry(alias, &mn->aliases, mm_node)
				if (external_alias_intersects(alias, range->start,
							      range->end)) {
					ret = -EAGAIN;
					break;
				}
		}
		mapping_alias_state_unlock();
	}
	return ret;
}

static const struct mmu_notifier_ops external_mapping_gate_ops = {
	.invalidate_range_start = external_mapping_notifier_nonblock_gate,
};
#endif

static int external_mapping_notifier_invalidate(
	struct mmu_notifier *notifier,
	const struct mmu_notifier_range *range)
{
	struct lkl_mapping_notifier *mapping_notifier =
		container_of(notifier, struct lkl_mapping_notifier, notifier);
	struct lkl_persistent_alias *alias, *next;

#ifdef CONFIG_LKL_SMP
	if (!mmu_notifier_range_blockable(range)) {
		mapping_alias_state_lock();
		if (!mapping_notifier->released) {
			mapping_notifier->nonblockable++;
			mapping_notifier->invalidate_seq++;
		}
		mapping_alias_state_unlock();
		return 0;
	}
	mapping_alias_lock();
	mapping_alias_state_lock();
	if (!mapping_notifier->released) {
		mapping_notifier->blockable++;
		mapping_notifier->invalidate_seq++;
		external_blockable_invalidations++;
	}
	mapping_alias_state_unlock();
#else
	if (!mmu_notifier_range_blockable(range)) {
		list_for_each_entry(alias, &mapping_notifier->aliases, mm_node)
			if (external_alias_intersects(alias, range->start,
						      range->end))
				return -EAGAIN;
		return 0;
	}
#endif
	list_for_each_entry_safe(alias, next, &mapping_notifier->aliases,
				 mm_node)
		if (external_alias_intersects(alias, range->start, range->end))
			external_mapping_revoke_alias(alias);
#ifdef CONFIG_LKL_SMP
	mapping_alias_unlock();
#endif
	return 0;
}

static void external_mapping_notifier_invalidate_end(
	struct mmu_notifier *notifier,
	const struct mmu_notifier_range *range)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_mapping_notifier *mn =
		container_of(notifier, struct lkl_mapping_notifier, notifier);

	if (!mmu_notifier_range_blockable(range)) {
		mapping_alias_state_lock();
		if (!mn->released && mn->nonblockable)
			mn->nonblockable--;
		mapping_alias_state_unlock();
		return;
	}
	mapping_alias_lock();
	mapping_alias_state_lock();
	if (!mn->released && mn->blockable) {
		mn->blockable--;
		external_blockable_invalidations--;
	}
	mapping_alias_state_unlock();
#else
	(void)notifier;
	(void)range;
#endif
	external_mapping_resume_aliases();
#ifdef CONFIG_LKL_SMP
	mapping_alias_unlock();
#endif
}

static void external_mapping_notifier_release(
	struct mmu_notifier *notifier, struct mm_struct *mm)
{
	struct lkl_mapping_notifier *mapping_notifier =
		container_of(notifier, struct lkl_mapping_notifier, notifier);
	struct lkl_persistent_alias *alias, *next;
	(void)mm;

#ifdef CONFIG_LKL_SMP
	mapping_alias_lock();

#endif
	list_for_each_entry_safe(alias, next, &mapping_notifier->aliases,
				 mm_node)
		external_mapping_revoke_alias(alias);
#ifdef CONFIG_LKL_SMP
	mapping_alias_state_lock();
	if (!mapping_notifier->released)
		external_blockable_invalidations -= mapping_notifier->blockable;
#endif
	mapping_notifier->released = true;
#ifdef CONFIG_LKL_SMP
	mapping_alias_state_unlock();
#endif
	external_mapping_resume_aliases();
#ifdef CONFIG_LKL_SMP
	mapping_alias_unlock();
#endif
}

static const struct mmu_notifier_ops external_mapping_notifier_ops = {
	.invalidate_range_start = external_mapping_notifier_invalidate,
	.invalidate_range_end = external_mapping_notifier_invalidate_end,
	.release = external_mapping_notifier_release,
};
#endif

static int external_mapping_notifier_get(
	struct mm_struct *mm, struct lkl_mapping_notifier **result)
{
#ifdef CONFIG_MMU_NOTIFIER
	struct lkl_mapping_notifier *mapping_notifier;
	int ret;

#ifdef CONFIG_LKL_SMP
	mapping_notifier_lock();
	mapping_notifier = external_mapping_notifier_find(mm);
	if (mapping_notifier) {
		*result = mapping_notifier;
		mapping_notifier_unlock();
		return 0;
	}
	mapping_notifier = kzalloc(sizeof(*mapping_notifier), GFP_KERNEL);
	if (!mapping_notifier) {
		ret = -ENOMEM;
		goto out_unlock;
	}
	mapping_notifier->notifier.ops = &external_mapping_notifier_ops;
	mapping_notifier->mm = mm;
	INIT_HLIST_NODE(&mapping_notifier->notifier.hlist);
	INIT_LIST_HEAD(&mapping_notifier->aliases);
	INIT_LIST_HEAD(&mapping_notifier->list);
	mapping_notifier->nonblock_gate.ops = &external_mapping_gate_ops;
	INIT_HLIST_NODE(&mapping_notifier->nonblock_gate.hlist);
	ret = mmu_notifier_register(&mapping_notifier->nonblock_gate, mm);
	if (ret)
		goto out_free;
	ret = mmu_notifier_register(&mapping_notifier->notifier, mm);
	if (ret) {
		mmu_notifier_unregister(&mapping_notifier->nonblock_gate, mm);
out_free:
		kfree(mapping_notifier);
		goto out_unlock;
	}
	list_add(&mapping_notifier->list, &external_mapping_notifiers);
	*result = mapping_notifier;
	mapping_notifier_unlock();
	return 0;
out_unlock:
	mapping_notifier_unlock();
	return ret;
#else
	mapping_notifier = external_mapping_notifier_find(mm);
	if (mapping_notifier) {
		*result = mapping_notifier;
		return 0;
	}
	mapping_notifier = kzalloc(sizeof(*mapping_notifier), GFP_KERNEL);
	if (!mapping_notifier)
		return -ENOMEM;
	mapping_notifier->notifier.ops = &external_mapping_notifier_ops;
	mapping_notifier->mm = mm;
	INIT_HLIST_NODE(&mapping_notifier->notifier.hlist);
	INIT_LIST_HEAD(&mapping_notifier->aliases);
	INIT_LIST_HEAD(&mapping_notifier->list);
	ret = mmu_notifier_register(&mapping_notifier->notifier, mm);
	if (ret) {
		kfree(mapping_notifier);
		return ret;
	}
	list_add(&mapping_notifier->list, &external_mapping_notifiers);
	*result = mapping_notifier;
	return 0;
#endif
#else
	return -EOPNOTSUPP;
#endif
}

static bool external_mapping_mm_has_maps(struct mm_struct *mm)
{
	struct lkl_mapping *map;
	unsigned long index;
#ifdef CONFIG_LKL_SMP
	bool found = false;

	mapping_index_lock();
	xa_for_each(&external_mappings, index, map) {
		if (map->mm == mm) {
			found = true;
			break;
		}
	}
	mapping_index_unlock();
	return found;
#else

	xa_for_each(&external_mappings, index, map)
		if (map->mm == mm)
			return true;
	return false;
#endif
}

static void external_mapping_notifier_put_if_unused(struct mm_struct *mm)
{
#ifdef CONFIG_LKL_SMP
	struct lkl_mapping_notifier *mapping_notifier;

	mapping_notifier_lock();
	mapping_notifier = external_mapping_notifier_find(mm);

	if (!mapping_notifier || external_mapping_mm_has_maps(mm))
		goto out_unlock;
	WARN_ON(!list_empty(&mapping_notifier->aliases));
	list_del(&mapping_notifier->list);
#ifdef CONFIG_MMU_NOTIFIER
	mmu_notifier_unregister(&mapping_notifier->nonblock_gate, mm);
	mmu_notifier_unregister(&mapping_notifier->notifier, mm);
#endif
	kfree(mapping_notifier);
out_unlock:
	mapping_notifier_unlock();
#else
	struct lkl_mapping_notifier *mapping_notifier =
		external_mapping_notifier_find(mm);

	if (!mapping_notifier || external_mapping_mm_has_maps(mm))
		return;
	WARN_ON(!list_empty(&mapping_notifier->aliases));
	list_del(&mapping_notifier->list);
	if (!mapping_notifier->released) {
#ifdef CONFIG_MMU_NOTIFIER
		mmu_notifier_unregister(&mapping_notifier->notifier, mm);
#else
		WARN_ON_ONCE(1);
#endif
	}
	kfree(mapping_notifier);
#endif
}

int lkl_external_mapping_set_revoke_handler(
	lkl_external_mapping_revoke_cb callback, void *opaque)
{
#ifndef CONFIG_LKL_SMP
	struct lkl_mapping_notifier *mapping_notifier;
#endif
	int ret = external_file_enter();

	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	mapping_alias_lock();
	if (external_aliases || external_resume_pending) {
		ret = -EBUSY;
		goto out;
	}
#else
	list_for_each_entry(mapping_notifier, &external_mapping_notifiers, list)
		if (!list_empty(&mapping_notifier->aliases)) {
			ret = -EBUSY;
			goto out;
		}
#endif
	external_mapping_revoke_handler = callback;
	external_mapping_revoke_opaque = opaque;
	ret = 0;
out:
#ifdef CONFIG_LKL_SMP
	mapping_alias_unlock();
#endif
	external_file_leave();
	return ret;
}

static int external_mapping_install(struct file *file, unsigned long length,
				    unsigned long prot, unsigned long offset,
				    u64 *id, bool drm_pfnmap)
{
	struct lkl_mapping *map;
	struct vm_area_struct *vma;
	unsigned long address;
	u32 allocated;
	int ret;

	if (!IS_ENABLED(CONFIG_MMU))
		return -EOPNOTSUPP;
	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (!map)
		return -ENOMEM;
	INIT_LIST_HEAD(&map->aliases);
	if (file)
		inode_lock_shared(file_inode(file));
	address = vm_mmap(file, 0, length, prot,
			  MAP_SHARED | (file ? 0 : MAP_ANONYMOUS), offset);
	if (file)
		inode_unlock_shared(file_inode(file));
	if (IS_ERR_VALUE(address)) {
		ret = (long)address;
		goto free;
	}
	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, address);
	if (!vma || !vma->vm_file || !(vma->vm_flags & VM_MAYSHARE) ||
	    vma->vm_flags & (VM_EXEC | VM_IO | VM_MIXEDMAP | VM_HUGETLB) ||
	    (!!(vma->vm_flags & VM_PFNMAP) != drm_pfnmap)) {
		mmap_read_unlock(current->mm);
		ret = -EOPNOTSUPP;
		goto unmap;
	}
	map->file = get_file(vma->vm_file);
	mmap_read_unlock(current->mm);
	map->mm = current->mm;
	mmget(map->mm);
	map->address = address;
	map->length = length;
	map->offset = offset;
	map->drm_pfnmap = drm_pfnmap;
	map->references = 1;
	ret = xa_alloc_cyclic(&external_mappings, &allocated, map,
			      XA_LIMIT(1, U32_MAX), &external_mapping_next_id,
			      GFP_KERNEL);
	if (ret < 0) {
		mmput(map->mm);
		external_file_put(map->file);
		goto unmap;
	}
	*id = allocated;
	return 0;
unmap:
	vm_munmap(address, length);
free:
	kfree(map);
	return ret;
}

int lkl_external_mapping_create(int fd, u64 length, u32 prot, u64 offset,
				u64 *id)
{
	struct file *file = NULL;
	int ret = external_mapping_prot(prot);

	if (ret)
		return ret;
	if (!id || fd < -1 || !length || length > ULONG_MAX ||
	    offset > S64_MAX || length > S64_MAX - offset ||
	    (length | offset) & ~PAGE_MASK || (fd == -1 && offset))
		return -EINVAL;
	*id = 0;
	ret = external_file_enter();
	if (ret)
		return ret;
	if (fd >= 0) {
		file = fget(fd);
		if (!file) {
			ret = -EBADF;
			goto out;
		}
		if (!S_ISREG(file_inode(file)->i_mode)) {
			ret = -EOPNOTSUPP;
			goto put;
		}
	}
	ret = external_mapping_install(file, length, prot, offset, id, false);
put:
	if (file)
		external_file_put(file);
out:
	external_file_leave();
	return ret;
}

int lkl_external_drm_mapping_create(int fd, u64 length, u32 prot, u64 offset,
				    u64 *id)
{
	struct file *file;
	int ret = external_mapping_prot(prot);

	if (ret)
		return ret;
	if (!id || fd < 0 || !length || length > ULONG_MAX ||
	    offset > S64_MAX || length > S64_MAX - offset ||
	    (length | offset) & ~PAGE_MASK)
		return -EINVAL;
	*id = 0;
	ret = external_file_enter();
	if (ret)
		return ret;
	file = fget(fd);
	if (!file) {
		ret = -EBADF;
		goto out;
	}
	if (!S_ISCHR(file_inode(file)->i_mode) ||
	    imajor(file_inode(file)) != 226) {
		ret = -EOPNOTSUPP;
		goto put;
	}
	ret = external_mapping_install(file, length, prot, offset, id, true);
put:
	external_file_put(file);
out:
	external_file_leave();
	return ret;
}

int lkl_external_mapping_create_sysv_shm(int shmid, u32 prot, u64 *id,
					 u64 *length)
{
	struct lkl_mapping *map = NULL;
	struct vm_area_struct *vma;
#ifdef CONFIG_LKL_SMP
	unsigned long address = 0, map_length;
#else
	unsigned long address = 0;
#endif
	u32 allocated;
	int shmflg, ret = external_mapping_prot(prot);

	if (ret)
		return ret;
	if (!id || !length || (prot != PROT_READ &&
	    prot != (PROT_READ | PROT_WRITE)))
		return -EINVAL;
	*id = 0;
	*length = 0;
	ret = external_file_enter();
	if (ret)
		return ret;
	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (!map) {
		ret = -ENOMEM;
		goto out;
	}
	INIT_LIST_HEAD(&map->aliases);
	shmflg = prot == PROT_READ ? SHM_RDONLY : 0;
	ret = do_shmat(shmid, NULL, shmflg, &address, PAGE_SIZE);
	if (ret)
		goto free;
	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, address);
	if (!vma || vma->vm_start != address || !vma->vm_file ||
	    !(vma->vm_flags & VM_MAYSHARE) ||
	    vma->vm_flags & (VM_EXEC | VM_IO | VM_PFNMAP | VM_MIXEDMAP |
			    VM_HUGETLB)) {
		mmap_read_unlock(current->mm);
		ret = -EOPNOTSUPP;
		goto detach;
	}
	map->file = get_file(vma->vm_file);
#ifdef CONFIG_LKL_SMP
	map_length = map->length = vma->vm_end - vma->vm_start;
#else
	map->length = vma->vm_end - vma->vm_start;
#endif
	mmap_read_unlock(current->mm);
	map->mm = current->mm;
	mmget(map->mm);
	map->address = address;
	map->offset = 0;
	map->references = 1;
	ret = xa_alloc_cyclic(&external_mappings, &allocated, map,
			      XA_LIMIT(1, U32_MAX), &external_mapping_next_id,
			      GFP_KERNEL);
	if (ret < 0) {
		mmput(map->mm);
		external_file_put(map->file);
		goto detach;
	}
	*id = allocated;
#ifdef CONFIG_LKL_SMP
	*length = map_length;
#else
	*length = map->length;
#endif
	external_file_leave();
	return 0;
detach:
	ksys_shmdt((char __user *)address);
free:
	kfree(map);
out:
	external_file_leave();
	return ret;
}
int lkl_external_mapping_split(u64 id, u64 offset, u64 *right_id)
{
	struct lkl_mapping *map, *right;
	u32 allocated;
	int ret;

	if (!right_id)
		return -EINVAL;
	*right_id = 0;
	ret = external_file_enter();
	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
	map = external_mapping_find(id);
	if (!map) {
		ret = -EBADF;
		goto out_unlock;
	}
	if (!offset || offset >= map->length || offset & ~PAGE_MASK) {
		ret = -EINVAL;
		goto out_unlock;
	}
	if (map->mm != current->mm || map->busy || map->references != 1 ||
	    external_mapping_has_alias(map, 0, map->length)) {
		ret = map->mm != current->mm ? -EXDEV : -EBUSY;
		goto out_unlock;
	}
	map->busy = true;
	mapping_index_unlock();
#else
	map = external_mapping_find(id);
	if (!map) {
		ret = -EBADF;
		goto out;
	}
	if (!offset || offset >= map->length || offset & ~PAGE_MASK) {
		ret = -EINVAL;
		goto out;
	}
	if (map->mm != current->mm || map->busy || map->references != 1 ||
	    !list_empty(&map->aliases)) {
		ret = map->mm != current->mm ? -EXDEV : -EBUSY;
		goto out;
	}
	map->busy = true;
#endif
	right = kmalloc(sizeof(*right), GFP_KERNEL);
	if (!right) {
		ret = -ENOMEM;
		goto idle;
	}
#ifdef CONFIG_LKL_SMP
	*right = (struct lkl_mapping) {
		.mm = map->mm, .file = map->file,
		.address = map->address + offset,
		.offset = map->offset + offset,
		.length = map->length - offset,
		.references = 1, .busy = true,
		.drm_pfnmap = map->drm_pfnmap,
	};
#else
	*right = *map;
	right->address += offset;
	right->offset += offset;
	right->length -= offset;
#endif
	INIT_LIST_HEAD(&right->aliases);
	mmget(right->mm);
	get_file(right->file);
	ret = xa_alloc_cyclic(&external_mappings, &allocated, right,
			      XA_LIMIT(1, U32_MAX), &external_mapping_next_id,
			      GFP_KERNEL);
	if (ret < 0) {
		mmput(right->mm);
		external_file_put(right->file);
		kfree(right);
		goto idle;
	}
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
	map->length = offset;
	right->busy = false;
	map->busy = false;
	mapping_index_unlock();
	*right_id = allocated;
	ret = 0;
	goto out;
idle:
	external_mapping_set_idle(map);
	goto out;
out_unlock:
	mapping_index_unlock();
#else
	map->length = offset;
	right->busy = false;
	*right_id = allocated;
	ret = 0;
idle:
	map->busy = false;
#endif
out:
	external_file_leave();
	return ret;
}

int lkl_external_mapping_retain(u64 id)
{
	struct lkl_mapping *map;
	int ret = external_file_enter();

	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
#endif
	map = external_mapping_find(id);
	if (!map)
		ret = -EBADF;
	else if (map->busy)
		ret = -EBUSY;
	else if (map->references == UINT_MAX)
		ret = -EOVERFLOW;
	else
		map->references++;
#ifdef CONFIG_LKL_SMP
	mapping_index_unlock();
#endif
	external_file_leave();
	return ret;
}

int lkl_external_mapping_close(u64 id)
{
	struct lkl_mapping *map;
	int ret = external_file_enter();

	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
#endif
	map = external_mapping_find(id);
	if (!map)
		ret = -EBADF;
	else if (map->mm != current->mm)
		ret = -EXDEV;
	else if (map->busy)
		ret = -EBUSY;
	else if (map->references > 1)
		map->references--;
	else {
		map->busy = true;
#ifdef CONFIG_LKL_SMP
		mapping_index_unlock();
		external_mapping_revoke_range(map, 0, map->length);
		ret = vm_munmap(map->address, map->length);
		if (!ret) {
			mapping_index_lock();
			xa_erase(&external_mappings, (unsigned long)id);
			mapping_index_unlock();
			external_mapping_notifier_put_if_unused(map->mm);
			mmput(map->mm);
			external_file_put(map->file);
			kfree(map);
		} else {
			external_mapping_set_idle(map);
		}
		external_mapping_finish_revoke();
		goto out;
	}
	mapping_index_unlock();
out:
#else
		external_mapping_revoke_range(map, 0, map->length);
		ret = vm_munmap(map->address, map->length);
		if (ret)
			map->busy = false;
		else {
			xa_erase(&external_mappings, (unsigned long)id);
			external_mapping_notifier_put_if_unused(map->mm);
			mmput(map->mm);
			external_file_put(map->file);
			kfree(map);
		}
		external_mapping_resume_aliases();
	}
#endif
	external_file_leave();
	return ret;
}

static int external_mapping_change(u64 id, u64 offset, u64 length,
				   u32 prot, int flags, bool protect)
{
	struct lkl_mapping *map;
	int ret = protect ? external_mapping_prot(prot) : 0;

	if (ret)
		return ret;
	ret = external_file_enter();
	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
#endif
	map = external_mapping_find(id);
	if (!map)
		ret = -EBADF;
	else if (map->mm != current->mm)
		ret = -EXDEV;
	else if (!external_mapping_range(map, offset, length) ||
		 (offset | length) & ~PAGE_MASK)
		ret = -EINVAL;
	else if (map->busy)
		ret = -EBUSY;
	else {
		map->busy = true;
#ifdef CONFIG_LKL_SMP
		mapping_index_unlock();
#endif
		external_mapping_revoke_range(map, offset, length);
		ret = protect ? sys_mprotect(map->address + offset, length, prot) :
			sys_msync(map->address + offset, length, flags);
#ifdef CONFIG_LKL_SMP
		external_mapping_set_idle(map);
		external_mapping_finish_revoke();
		goto out;
	}
	mapping_index_unlock();
out:
#else
		map->busy = false;
		external_mapping_resume_aliases();
	}
#endif
	external_file_leave();
	return ret;
}

int lkl_external_mapping_protect(u64 id, u64 offset, u64 length, u32 prot)
{
	return external_mapping_change(id, offset, length, prot, 0, true);
}

int lkl_external_mapping_sync(u64 id, u64 offset, u64 length, int flags)
{
	return external_mapping_change(id, offset, length, 0, flags, false);
}

int lkl_external_mapping_clone(u64 id, u64 *new_id)
{
	struct lkl_mapping *map, *copy;
	struct vm_area_struct *vma;
	unsigned long offset = 0, length, address, duplicated;
	u32 allocated;
	int ret;

	if (!new_id)
		return -EINVAL;
	*new_id = 0;
	ret = external_file_enter();
	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
	map = external_mapping_find(id);
	if (!map) {
		ret = -EBADF;
		goto out_unlock;
	}
	if (map->mm != current->mm || map->busy) {
		ret = map->busy ? -EBUSY : -EXDEV;
		goto out_unlock;
	}
	map->busy = true;
	mapping_index_unlock();
#else
	map = external_mapping_find(id);
	if (!map) {
		ret = -EBADF;
		goto out;
	}
	if (map->mm != current->mm || map->busy) {
		ret = map->busy ? -EBUSY : -EXDEV;
		goto out;
	}
	map->busy = true;
#endif
	copy = kzalloc(sizeof(*copy), GFP_KERNEL);
	if (!copy) {
		ret = -ENOMEM;
		goto idle;
	}
	/* Reserve an owned destination, then use Linux's shared-VMA duplication
	 * path. A new file mmap would recheck seals/credentials and lose VM_MAY*
	 * rights that an existing mapping must preserve across fork. */
	address = vm_mmap(NULL, 0, map->length, PROT_NONE,
			  MAP_PRIVATE | MAP_ANONYMOUS, 0);
	if (IS_ERR_VALUE(address)) {
		ret = (long)address;
		goto free;
	}
	while (offset < map->length) {
		mmap_read_lock(map->mm);
		vma = vma_lookup(map->mm, map->address + offset);
		if (!vma || vma->vm_file != map->file ||
		    !(vma->vm_flags & VM_MAYSHARE)) {
			mmap_read_unlock(map->mm);
			ret = -EFAULT;
			goto unmap;
		}
		length = min(vma->vm_end - map->address - offset,
			     map->length - offset);
		mmap_read_unlock(map->mm);
		/* old_len == 0 duplicates a shared VMA without moving its PTEs. */
		duplicated = sys_mremap(map->address + offset, 0, length,
				       MREMAP_MAYMOVE | MREMAP_FIXED,
				       address + offset);
		if (duplicated != address + offset) {
			ret = IS_ERR_VALUE(duplicated) ? (long)duplicated : -EIO;
			goto unmap;
		}
		offset += length;
	}
	*copy = (struct lkl_mapping) {
		.mm = map->mm, .file = get_file(map->file),
		.address = address, .length = map->length,
		.offset = map->offset, .references = 1,
		.drm_pfnmap = map->drm_pfnmap,
	};
	INIT_LIST_HEAD(&copy->aliases);
	mmget(copy->mm);
	ret = xa_alloc_cyclic(&external_mappings, &allocated, copy,
			      XA_LIMIT(1, U32_MAX), &external_mapping_next_id,
			      GFP_KERNEL);
	if (ret < 0) {
		mmput(copy->mm);
		external_file_put(copy->file);
		goto unmap;
	}
	*new_id = allocated;
	ret = 0;
	goto idle;
unmap:
	vm_munmap(address, map->length);
free:
	kfree(copy);
idle:
#ifdef CONFIG_LKL_SMP
	external_mapping_set_idle(map);
	goto out;
out_unlock:
	mapping_index_unlock();
#else
	map->busy = false;
#endif
out:
	external_file_leave();
	return ret;
}

static int external_mapping_inode_order(const void *left, const void *right)
{
	unsigned long a = (unsigned long)*(struct inode * const *)left;
	unsigned long b = (unsigned long)*(struct inode * const *)right;

	return (a > b) - (a < b);
}

static int external_mapping_folio_order(const void *left, const void *right)
{
	struct folio *a = *(struct folio * const *)left;
	struct folio *b = *(struct folio * const *)right;
	unsigned long am = (unsigned long)a->mapping;
	unsigned long bm = (unsigned long)b->mapping;

	if (am != bm)
		return (am > bm) - (am < bm);
	if (a->index != b->index)
		return (a->index > b->index) - (a->index < b->index);
	return ((unsigned long)a > (unsigned long)b) -
	       ((unsigned long)a < (unsigned long)b);
}

static int external_mapping_vma(struct lkl_mapping_page *entry)
{
	struct lkl_mapping *map = entry->map;
	unsigned long address = map->address + entry->result.page_offset;
	struct vm_area_struct *vma = vma_lookup(map->mm, address);
	pgoff_t index = (map->offset + entry->result.page_offset) >> PAGE_SHIFT;
	u32 access = entry->result.permissions;
	loff_t size = i_size_read(file_inode(map->file));

	if (!vma || vma->vm_file != map->file ||
	    !(vma->vm_flags & VM_MAYSHARE) ||
	    vma->vm_pgoff + ((address - vma->vm_start) >> PAGE_SHIFT) != index ||
	    ((access & LKL_MAPPING_READ) && !(vma->vm_flags & VM_READ)) ||
	    ((access & LKL_MAPPING_WRITE) && !(vma->vm_flags & VM_WRITE)))
		return -EFAULT;
	if (vma->vm_flags & (VM_EXEC | VM_IO | VM_MIXEDMAP | VM_HUGETLB) ||
	    (!!(vma->vm_flags & VM_PFNMAP) != map->drm_pfnmap))
		return -EOPNOTSUPP;
	if (!map->drm_pfnmap &&
	    (size <= 0 || index > (size - 1) >> PAGE_SHIFT))
		return -ENXIO;
	return 0;
}

static int external_mapping_pfnmap_page(struct lkl_mapping_page *entry,
					bool fault, struct page **page)
{
#ifndef CONFIG_MMU
	return -EOPNOTSUPP;
#else
	struct lkl_mapping *map = entry->map;
	unsigned long address = map->address + entry->result.page_offset;
	struct vm_area_struct *vma = vma_lookup(map->mm, address);
	struct follow_pfnmap_args args = {
		.vma = vma,
		.address = address,
	};
	struct page *resolved;
	int ret;

	if (!vma)
		return -EFAULT;
	ret = follow_pfnmap_start(&args);
	if (ret && fault) {
		bool unlocked = false;
		unsigned int flags =
			entry->result.permissions & LKL_MAPPING_WRITE ?
			FAULT_FLAG_WRITE : 0;

		ret = fixup_user_fault(map->mm, address, flags, &unlocked);
		if (ret)
			return ret;
		if (unlocked)
			return -EAGAIN;
		ret = external_mapping_vma(entry);
		if (ret)
			return ret;
		vma = vma_lookup(map->mm, address);
		if (!vma)
			return -EFAULT;
		args = (struct follow_pfnmap_args) {
			.vma = vma,
			.address = address,
		};
		ret = follow_pfnmap_start(&args);
	}
	if (ret)
		return ret;
	if ((entry->result.permissions & LKL_MAPPING_WRITE) && !args.writable) {
		ret = -EFAULT;
		goto out;
	}
	if (!pfn_valid(args.pfn)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	resolved = pfn_to_page(args.pfn);
	if (is_zone_device_page(resolved)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (*page) {
		ret = *page == resolved ? 0 : -EAGAIN;
	} else if (!get_page_unless_zero(resolved)) {
		ret = -EAGAIN;
	} else {
		*page = resolved;
		ret = 0;
	}
out:
	follow_pfnmap_end(&args);
	return ret;
#endif
}
static int external_mapping_pte(struct lkl_mapping_page *entry)
{
#ifdef CONFIG_MMU
	struct lkl_mapping *map = entry->map;
	unsigned long address = map->address + entry->result.page_offset;
	pgd_t *pgd = pgd_offset(map->mm, address);
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *ptep, pte;
	spinlock_t *ptl;
	int ret = -EAGAIN;

	if (pgd_none(*pgd))
		return ret;
	if (pgd_bad(*pgd))
		return -EOPNOTSUPP;
	p4d = p4d_offset(pgd, address);
	if (p4d_none(*p4d))
		return ret;
	if (p4d_bad(*p4d))
		return -EOPNOTSUPP;
	pud = pud_offset(p4d, address);
	if (pud_leaf(*pud))
		return -EOPNOTSUPP;
	if (pud_none(*pud))
		return ret;
	if (pud_bad(*pud))
		return -EOPNOTSUPP;
	pmd = pmd_offset(pud, address);
#ifdef CONFIG_LKL_EXT_USER_THP
	if (pmd_trans_huge(*pmd)) {
		ptl = pmd_lock(map->mm, pmd);
		if (pmd_trans_huge(*pmd) &&
		    (pmd_val(*pmd) & _PAGE_PRESENT) &&
		    !(pmd_val(*pmd) & _PAGE_PMD_INVALID) &&
		    pmd_pfn(*pmd) + ((address & ~PMD_MASK) >> PAGE_SHIFT) ==
			    page_to_pfn(entry->page) &&
		    (!(entry->result.permissions & LKL_MAPPING_READ) ||
		     pmd_read(*pmd)) &&
		    (!(entry->result.permissions & LKL_MAPPING_WRITE) ||
		     pmd_write(*pmd)))
			ret = 0;
		spin_unlock(ptl);
		return ret;
	}
	if (pmd_leaf(*pmd))
		return -EOPNOTSUPP;
#else
	if (pmd_leaf(*pmd))
		return -EOPNOTSUPP;
#endif
	if (pmd_none(*pmd))
		return ret;
	if (pmd_bad(*pmd))
		return -EOPNOTSUPP;
	ptep = pte_offset_map_lock(map->mm, pmd, address, &ptl);
	if (!ptep)
		return ret;
	pte = ptep_get(ptep);
	if (pte_present(pte) && !pte_special(pte) &&
	    pte_page(pte) == entry->page &&
	    (!(entry->result.permissions & LKL_MAPPING_READ) || pte_read(pte)) &&
	    (!(entry->result.permissions & LKL_MAPPING_WRITE) || pte_write(pte)))
		ret = 0;
	pte_unmap_unlock(ptep, ptl);
	return ret;
#else
	return -EOPNOTSUPP;
#endif
}

static int external_mapping_pin_persistent_pages(
	struct lkl_persistent_alias *alias,
	struct lkl_external_mapping_page *pages,
	struct lkl_external_mapping_page *fault)
{
	struct lkl_mapping *map = alias->map;
	unsigned int i, nr_pinned = 0;
	int mmap_locked = 1;
	int ret = 0;

	mmap_read_lock(map->mm);
	for (i = 0; i < alias->nr_pages; i++) {
		struct lkl_mapping_page entry = {
			.map = map,
			.result = {
				.mapping_id = alias->mapping_id,
				.page_offset = alias->page_offset +
					       (i << PAGE_SHIFT),
				.permissions = alias->access,
			},
		};
		unsigned int flags = alias->access & LKL_MAPPING_WRITE ?
				     FOLL_WRITE : 0;
		unsigned long physical;
		struct folio *folio;
		struct page *page = NULL;
		pgoff_t index;
		long pinned;

		*fault = entry.result;
		ret = external_mapping_vma(&entry);
		if (ret)
			break;
		pinned = pin_user_pages_remote(map->mm,
			map->address + entry.result.page_offset, 1,
			flags | FOLL_LONGTERM, &page, &mmap_locked);
		/*
		 * GUP deliberately rejects writable long-term pins of
		 * dirty-tracked file VMAs. The notifier provides revocation,
		 * and dirty-unpin supplies the required writeback accounting,
		 * so only that documented rejection falls back to FOLL_PIN.
		 */
		if (pinned == -EFAULT && mmap_locked &&
		    (alias->access & LKL_MAPPING_WRITE))
			pinned = pin_user_pages_remote(map->mm,
				map->address + entry.result.page_offset, 1,
				flags, &page, &mmap_locked);
		if (pinned != 1) {
			ret = pinned < 0 ? pinned : -EFAULT;
			break;
		}
		alias->pages[nr_pinned++] = page;
		entry.page = page;
		if (!mmap_locked) {
			ret = -EAGAIN;
			break;
		}
		folio = page_folio(page);
		index = (map->offset + entry.result.page_offset) >> PAGE_SHIFT;
		if (folio->mapping != map->file->f_mapping ||
		    folio->index + folio_page_idx(folio, page) != index) {
			ret = -EAGAIN;
			break;
		}
		ret = external_mapping_pte(&entry);
		if (ret)
			break;
		physical = page_to_phys(page);
		if (physical < memory_start || physical >= memory_end ||
		    memory_end - physical < PAGE_SIZE ||
		    (physical - memory_start) & ~PAGE_MASK) {
			ret = -EOPNOTSUPP;
			break;
		}
		entry.result.backing_offset = physical - memory_start;
		pages[i] = entry.result;
	}
	if (mmap_locked)
		mmap_read_unlock(map->mm);
	if (ret && nr_pinned)
		unpin_user_pages(alias->pages, nr_pinned);
	return ret;
}

int lkl_external_mapping_pin(
	u64 id, u64 offset, u64 length, u32 access,
	struct lkl_external_mapping_page *pages, u32 *page_count)
{
	struct lkl_external_mapping_page fault = { 0 };
	struct lkl_mapping_notifier *mapping_notifier;
	struct lkl_persistent_alias *alias;
	struct lkl_task_binding *binding;
	struct lkl_mapping *map;
	unsigned long first, last;
	u32 i;
	int ret;
#ifdef CONFIG_LKL_SMP
	u64 invalidate_seq;
#endif

	if (!pages || !page_count || !id || !length || !access ||
	    access & ~(LKL_MAPPING_READ | LKL_MAPPING_WRITE))
		return -EINVAL;
	*page_count = 0;
	pages[0] = (struct lkl_external_mapping_page){ 0 };
	ret = external_file_enter();
	if (ret)
		return ret;
	binding = current_binding();
	if (!binding || !binding->external) {
		ret = -EPERM;
		goto out;
	}
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
	map = external_mapping_find(id);
	if (!map) {
		ret = -EBADF;
		goto out_unlock;
	}
	fault = (struct lkl_external_mapping_page) {
		.mapping_id = id,
		.page_offset = offset & PAGE_MASK,
		.permissions = access,
	};
	if (map->mm != current->mm) {
		ret = -EXDEV;
		goto fail_unlock;
	}
	if (!external_mapping_range(map, offset, length)) {
		ret = -EFAULT;
		goto fail_unlock;
	}
	if (map->drm_pfnmap) {
		ret = -EOPNOTSUPP;
		goto fail_unlock;
	}
	first = offset & PAGE_MASK;
	last = (offset + length - 1) & PAGE_MASK;
	if (((last - first) >> PAGE_SHIFT) + 1 > LKL_MAPPING_MAX_PAGES) {
		ret = -E2BIG;
		goto fail_unlock;
	}
	if (map->busy) {
		ret = -EBUSY;
		goto fail_unlock;
	}
	if (external_mapping_has_alias(map, offset, length)) {
		ret = -EBUSY;
		goto fail_unlock;
	}
	map->busy = true;
	mapping_index_unlock();
#else
	map = external_mapping_find(id);
	if (!map) {
		ret = -EBADF;
		goto out;
	}
	fault = (struct lkl_external_mapping_page) {
		.mapping_id = id,
		.page_offset = offset & PAGE_MASK,
		.permissions = access,
	};
	if (map->mm != current->mm) {
		ret = -EXDEV;
		goto fail;
	}
	if (!external_mapping_range(map, offset, length)) {
		ret = -EFAULT;
		goto fail;
	}
	if (map->drm_pfnmap) {
		ret = -EOPNOTSUPP;
		goto fail;
	}
	first = offset & PAGE_MASK;
	last = (offset + length - 1) & PAGE_MASK;
	if (((last - first) >> PAGE_SHIFT) + 1 > LKL_MAPPING_MAX_PAGES) {
		ret = -E2BIG;
		goto fail;
	}
	if (map->busy) {
		ret = -EBUSY;
		goto fail;
	}
	if (!external_mapping_revoke_handler) {
		ret = -ENODEV;
		goto fail;
	}
	if (external_mapping_has_alias(map, offset, length)) {
		ret = -EBUSY;
		goto fail;
	}
	map->busy = true;
#endif
	ret = external_mapping_notifier_get(map->mm, &mapping_notifier);
	if (ret)
		goto idle;
	alias = kzalloc(sizeof(*alias), GFP_KERNEL);
	if (!alias) {
		ret = -ENOMEM;
		goto idle;
	}
	alias->map = map;
	alias->mapping_id = id;
	alias->request_offset = offset;
	alias->request_length = length;
	alias->page_offset = first;
	alias->access = access;
	alias->nr_pages = ((last - first) >> PAGE_SHIFT) + 1;
	INIT_LIST_HEAD(&alias->map_node);
	INIT_LIST_HEAD(&alias->mm_node);
#ifdef CONFIG_LKL_SMP
	mapping_alias_lock();
	if (!external_mapping_revoke_handler) {
		ret = -ENODEV;
		mapping_alias_unlock();
		kfree(alias);
		goto idle;
	}
	mapping_alias_state_lock();
	invalidate_seq = mapping_notifier->invalidate_seq;
	mapping_alias_state_unlock();
	mapping_alias_unlock();
#endif
	ret = external_mapping_pin_persistent_pages(alias, pages, &fault); /* no retry loop */
	if (ret) {
		kfree(alias);
		goto idle;
	}
#ifdef CONFIG_LKL_SMP
	mapping_alias_lock();
	mapping_alias_state_lock();
	if (mapping_notifier->released || mapping_notifier->blockable ||
	    mapping_notifier->nonblockable ||
	    mapping_notifier->invalidate_seq != invalidate_seq ||
	    !external_mapping_revoke_handler) {
		mapping_alias_state_unlock();
		mapping_alias_unlock();
		unpin_user_pages(alias->pages, alias->nr_pages);
		kfree(alias);
		ret = -EAGAIN;
		goto idle;
	}
	external_aliases++;
#endif
	list_add_tail(&alias->map_node, &map->aliases);
	list_add_tail(&alias->mm_node, &mapping_notifier->aliases);
#ifdef CONFIG_LKL_SMP
	mapping_alias_state_unlock();
#endif
	for (i = 0; i < alias->nr_pages; i++)
		pages[i].reserved = 0;
	*page_count = alias->nr_pages;
#ifdef CONFIG_LKL_SMP
	mapping_alias_unlock();
#endif
idle:
#ifdef CONFIG_LKL_SMP
	external_mapping_set_idle(map);
	goto fail;
fail_unlock:
	mapping_index_unlock();
#else
	map->busy = false;
#endif
fail:
	if (ret)
		pages[0] = fault;
#ifdef CONFIG_LKL_SMP
	goto out;
out_unlock:
	mapping_index_unlock();
#endif
out:
	external_file_leave();
	return ret;
}

int lkl_external_mapping_unpin(u64 id, u64 offset, u64 length)
{
	struct lkl_persistent_alias *alias;
	struct lkl_mapping *map;
	int ret = external_file_enter();

	if (ret)
		return ret;
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
#endif
	map = external_mapping_find(id);
	if (!map)
		ret = -EBADF;
	else if (map->mm != current->mm)
		ret = -EXDEV;
	else if (!external_mapping_range(map, offset, length))
		ret = -EFAULT;
#ifdef CONFIG_LKL_SMP
	else if (map->busy)
		ret = -EBUSY;
#endif
	else {
#ifdef CONFIG_LKL_SMP
		map->busy = true;
		mapping_index_unlock();
		mapping_alias_lock();
#endif
		ret = -ENOENT;
		list_for_each_entry(alias, &map->aliases, map_node)
			if (alias->request_offset == offset &&
			    alias->request_length == length) {
				external_mapping_revoke_alias(alias);
				ret = 0;
				external_mapping_resume_aliases();
				break;
			}
#ifdef CONFIG_LKL_SMP
		mapping_alias_unlock();
		external_mapping_set_idle(map);
		goto out;
#endif
	}
#ifdef CONFIG_LKL_SMP
	mapping_index_unlock();
out:
#endif
	external_file_leave();
	return ret;
}
static void external_mapping_unlock(struct lkl_external_mapping_transaction *tx)
{
	while (tx->locked_folios)
		folio_unlock(tx->folios[--tx->locked_folios]);
	while (tx->locked_mappings)
		filemap_invalidate_unlock_shared(
			tx->inodes[--tx->locked_mappings]->i_mapping);
	while (tx->nr_pins) {
		unsigned int pin = --tx->nr_pins;

		if (tx->pin_is_pfnmap[pin])
			put_page(tx->pins[pin]);
		else
			unpin_user_page(tx->pins[pin]);
	}
	tx->nr_folios = 0;
	if (tx->mmap_locked) {
		mmap_read_unlock(tx->mm);
		tx->mmap_locked = 0;
	}
	while (tx->locked_inodes)
		inode_unlock_shared(tx->inodes[--tx->locked_inodes]);
}

static int external_mapping_pin(struct lkl_external_mapping_transaction *tx)
{
	unsigned int i, j;
	int ret;

	for (i = 0; i < tx->nr_inodes; i++) {
		inode_lock_shared(tx->inodes[i]);
		tx->locked_inodes++;
	}
	mmap_read_lock(tx->mm);
	tx->mmap_locked = 1;
	/* Pin all pages before taking any transaction folio/invalidate locks. */
	for (i = 0; i < tx->nr_pages; i++) {
		struct lkl_mapping_page *entry = &tx->pages[i];
		struct page *page = NULL;
		unsigned int flags = entry->result.permissions & LKL_MAPPING_WRITE ?
				     FOLL_WRITE : 0;
		long pinned;

		tx->fault = entry->result;
		ret = external_mapping_vma(entry);
		if (ret)
			return ret;
		if (entry->map->drm_pfnmap) {
			ret = external_mapping_pfnmap_page(entry, true, &page);
			if (ret)
				return ret;
		} else {
			pinned = pin_user_pages_remote(tx->mm,
				entry->map->address + entry->result.page_offset,
				1, flags, &page, &tx->mmap_locked);
			if (pinned != 1)
				return pinned < 0 ? pinned : -EFAULT;
		}
		entry->page = page;
		for (j = 0; j < tx->nr_pins; j++)
			if (tx->pins[j] == page)
				break;
		if (j == tx->nr_pins) {
			tx->pins[j] = page;
			tx->pin_is_pfnmap[j] = entry->map->drm_pfnmap;
			tx->nr_pins++;
		} else if (entry->map->drm_pfnmap) {
			put_page(page);
		} else {
			unpin_user_page(page);
		}
		if (!tx->mmap_locked)
			return -EAGAIN;
	}
	for (i = 0; i < tx->nr_inodes; i++) {
		filemap_invalidate_lock_shared(tx->inodes[i]->i_mapping);
		tx->locked_mappings++;
	}
	for (i = 0; i < tx->nr_pins; i++) {
		struct folio *folio = page_folio(tx->pins[i]);

		for (j = 0; j < tx->nr_folios; j++)
			if (tx->folios[j] == folio)
				break;
		if (j == tx->nr_folios)
			tx->folios[tx->nr_folios++] = folio;
	}
	sort(tx->folios, tx->nr_folios, sizeof(tx->folios[0]),
	     external_mapping_folio_order, NULL);
	for (i = 0; i < tx->nr_folios; i++) {
		folio_lock(tx->folios[i]);
		tx->locked_folios++;
		folio_wait_writeback(tx->folios[i]);
	}
	for (i = 0; i < tx->nr_pages; i++) {
		struct lkl_mapping_page *entry = &tx->pages[i];
		struct folio *folio = page_folio(entry->page);
		unsigned long physical = page_to_phys(entry->page);
		pgoff_t index = (entry->map->offset +
				entry->result.page_offset) >> PAGE_SHIFT;

		tx->fault = entry->result;
		ret = external_mapping_vma(entry);
		if (ret)
			return ret;
		if (entry->map->drm_pfnmap) {
			struct page *page = entry->page;

			ret = external_mapping_pfnmap_page(entry, false, &page);
			if (ret)
				return ret;
		} else {
			if (folio->mapping != entry->map->file->f_mapping ||
			    folio->index + folio_page_idx(folio, entry->page) !=
			    index)
				return -EAGAIN;
			ret = external_mapping_pte(entry);
			if (ret)
				return ret;
		}
		if (physical < memory_start || physical >= memory_end ||
		    memory_end - physical < PAGE_SIZE ||
		    (physical - memory_start) & ~PAGE_MASK)
			return -EOPNOTSUPP;
		entry->result.backing_offset = physical - memory_start;
	}
	return 0;
}

int lkl_external_mapping_begin(
	const struct lkl_external_mapping_access *accesses, u32 count,
	struct lkl_external_mapping_page *pages, u32 *page_count,
	struct lkl_external_mapping_transaction **transaction)
{
	struct lkl_external_mapping_transaction *tx;
	struct lkl_task_binding *binding;
	bool cpu_acquired;
	unsigned int i, j;
	int ret;

	if (!accesses || !pages || !page_count || !transaction ||
	    !count || count > LKL_MAPPING_MAX_ACCESSES)
		return -EINVAL;
	*page_count = 0;
	*transaction = NULL;
	pages[0] = (struct lkl_external_mapping_page){ 0 };
	ret = external_file_enter_common(false, &cpu_acquired);
	if (ret)
		return ret;
	binding = current_binding();
	if (!binding || !binding->external) {
		ret = -EPERM;
		goto out;
	}
#ifndef CONFIG_LKL_SMP
	if (!external_mapping_next_cookie) {
		ret = -EOVERFLOW;
		goto out;
	}
#endif
	tx = binding->external->mapping_storage;
	if (!tx) {
		tx = kzalloc(sizeof(*tx), GFP_KERNEL);
		if (!tx) {
			ret = -ENOMEM;
			goto out;
		}
		binding->external->mapping_storage = tx;
	}
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
	if (!external_mapping_next_cookie) {
		mapping_index_unlock();
		ret = -EOVERFLOW;
		goto out;
	}
#endif
	tx->cookie = external_mapping_next_cookie++;
	tx->nr_maps = tx->nr_inodes = tx->nr_pages = 0;
	tx->nr_folios = tx->nr_pins = 0;
	tx->locked_inodes = tx->locked_mappings = tx->locked_folios = 0;
	tx->mmap_locked = 0;
	tx->owner = binding;
	tx->mm = current->mm;
	tx->fault = (struct lkl_external_mapping_page){ 0 };
	for (i = 0; i < count; i++) {
		const struct lkl_external_mapping_access *a = &accesses[i];
		struct lkl_mapping *map = external_mapping_find(a->mapping_id);
		struct inode *inode;
		u64 offset, last;

		if (!map) {
			ret = -EBADF;
			goto free;
		}
		if (a->reserved || !a->access ||
		    a->access & ~(LKL_MAPPING_READ | LKL_MAPPING_WRITE)) {
			ret = -EINVAL;
			goto free;
		}
		tx->fault = (struct lkl_external_mapping_page) {
			.mapping_id = a->mapping_id,
			.page_offset = a->offset & PAGE_MASK,
			.permissions = a->access,
		};
		if (map->mm != tx->mm ||
		    !external_mapping_range(map, a->offset, a->length)) {
			ret = map->mm != tx->mm ? -EXDEV : -EFAULT;
			goto free;
		}
		if (external_mapping_has_alias(map, a->offset, a->length)) {
			ret = -EBUSY;
			goto free;
		}
		for (j = 0; j < tx->nr_maps; j++)
			if (tx->maps[j] == map)
				break;
		if (j == tx->nr_maps) {
			if (map->busy) {
				ret = -EBUSY;
				goto free;
			}
			map->busy = true;
			tx->maps[tx->nr_maps++] = map;
		}
		if (!map->drm_pfnmap) {
			inode = file_inode(map->file);
			for (j = 0; j < tx->nr_inodes; j++)
				if (tx->inodes[j] == inode)
					break;
			if (j == tx->nr_inodes)
				tx->inodes[tx->nr_inodes++] = inode;
		}
		last = (a->offset + a->length - 1) & PAGE_MASK;
		for (offset = a->offset & PAGE_MASK; ; offset += PAGE_SIZE) {
			for (j = 0; j < tx->nr_pages; j++)
				if (tx->pages[j].map == map &&
				    tx->pages[j].result.page_offset == offset)
					break;
			if (j == tx->nr_pages) {
				if (j == LKL_MAPPING_MAX_PAGES) {
					ret = -E2BIG;
					goto free;
				}
				tx->nr_pages++;
				tx->pages[j] = (struct lkl_mapping_page) {
					.map = map,
					.result = {
						.mapping_id = a->mapping_id,
						.page_offset = offset,
					},
				};
			}
			tx->pages[j].result.permissions |= a->access;
			if (offset == last)
				break;
		}
	}
#ifdef CONFIG_LKL_SMP
	mapping_index_unlock();
#endif
	sort(tx->inodes, tx->nr_inodes, sizeof(tx->inodes[0]),
	     external_mapping_inode_order, NULL);
	ret = external_mapping_pin(tx); /* no retry loop */
	if (ret) {
		external_mapping_unlock(tx);
#ifdef CONFIG_LKL_SMP
		mapping_index_lock();
#endif
		goto free;
	}
	for (i = 0; i < tx->nr_pages; i++)
		pages[i] = tx->pages[i].result;
	*page_count = tx->nr_pages;
	*transaction = (struct lkl_external_mapping_transaction *)tx->cookie;
	binding->mapping_transaction = tx;
	goto out;
free:
	pages[0] = tx->fault;
	for (i = 0; i < tx->nr_maps; i++)
		tx->maps[i]->busy = false;
#ifdef CONFIG_LKL_SMP
	mapping_index_unlock();
#endif
out:
	if (cpu_acquired)
		external_file_leave();
	return ret;
}

int lkl_external_mapping_end(
	struct lkl_external_mapping_transaction *cookie, int wrote)
{
	struct lkl_task_binding *binding;
	struct lkl_external_mapping_transaction *tx;
	unsigned int i, j;
	bool cpu_acquired;
	int ret = external_file_enter_common(true, &cpu_acquired);

	if (ret)
		return ret;
	binding = current_binding();
	/* Cookies are monotonically issued tokens, never dereferenced pointers.
	 * Reusing fixed owner storage cannot make an old cookie active again. */
	tx = binding ? binding->mapping_transaction : NULL;
	if (!tx || !cookie || (unsigned long)cookie != tx->cookie ||
	    tx->owner != binding || !binding->external ||
	    binding->external->owner != lkl_ops->thread_self()) {
		ret = -EPERM;
		goto out;
	}
	if (wrote) {
		for (i = 0; i < tx->nr_folios; i++) {
			for (j = 0; j < tx->nr_pages; j++)
				if ((tx->pages[j].result.permissions & LKL_MAPPING_WRITE) &&
				    page_folio(tx->pages[j].page) == tx->folios[i]) {
					folio_mark_dirty(tx->folios[i]);
					break;
				}
		}
	}
	external_mapping_unlock(tx);
#ifdef CONFIG_LKL_SMP
	mapping_index_lock();
#endif
	for (i = 0; i < tx->nr_maps; i++)
		tx->maps[i]->busy = false;
#ifdef CONFIG_LKL_SMP
	mapping_index_unlock();
#endif
	binding->mapping_transaction = NULL;
out:
	if (cpu_acquired)
		external_file_leave();
	return ret;
}
