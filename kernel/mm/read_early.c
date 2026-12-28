// SPDX-License-Identifier: GPL-2.0
/*
 * InnerOS: a thread that reads one big piece of its files after the other does not wait for the disk between them.
 *
 * Windows games hand a list of reads to one thread and expect the system to run them side by side; Wine has only read() for a file, so the disk sees one piece at a
 * time and stands still while the thread reports each as done.  Here such a read() starts the disk, takes the pages of the buffer out of the program's reach and
 * returns; the thread asks for its next piece while this one is on its way.  A worker fills the pages from the page cache and puts them back.  Who touches one before
 * that waits for it in the page fault, as in a mapped file.
 *
 * The pages are new ones, mapped by migration entries: to the rest of the memory management this is a page that is being moved, so fork(), munmap(), mprotect(),
 * mremap() and get_user_pages() already do the right thing.  What sets them apart is that they are not uptodate.
 *
 * The program must not see a difference otherwise:
 *  - What is read is what the file held at the time of the read(): only files nobody can write to are read this way, and who opens one for writing waits for the reads
 *    under way (read_early_drain()).
 *  - A disk error comes too late for the return value.  It ends as in a mapped file, with SIGBUS.
 *  - A buffer pinned for a device keeps its pages: those reads are ordinary ones.
 */
#include <linux/backing-dev.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/hash.h>
#include <linux/highmem.h>
#include <linux/memcontrol.h>
#include <linux/migrate.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/moduleparam.h>
#include <linux/pagemap.h>
#include <linux/pagewalk.h>
#include <linux/read_early.h>
#include <linux/rmap.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/uio.h>
#include <linux/userfaultfd_k.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <asm/pgalloc.h>
#include "internal.h"

#define EARLY_MIN_PAGES	(READ_EARLY_MIN / PAGE_SIZE)
#define EARLY_MAX_PAGES	(SZ_1M / PAGE_SIZE)	/* a longer read keeps the disk busy by itself */
#define EARLY_READS	16	/* under way at once: eight at the disk, and eight for when one of those is done */
#define EARLY_GAP_NS	(4 * NSEC_PER_MSEC)	/* a thread that comes back this soon after a big read has more to read */
#define EARLY_TRIES	3
#define EARLY_FILES_BITS	6

/* Files with reads under way, by hash: a file shares its entry with a few others. */
static struct early_files {
	atomic_t reads;
	atomic_t writers;	/* waiting to open a file for writing: no new reads until they are through */
	wait_queue_head_t wait;
} early_files[1 << EARLY_FILES_BITS];

static bool early_on = true;
core_param(read_early, early_on, bool, 0644);	/* read_early=0: every read waits for the disk */
static struct workqueue_struct *early_wq;
static atomic_t early_reads;
static DECLARE_WAIT_QUEUE_HEAD(early_room);	/* for one more */

struct early_read {
	struct work_struct work;
	struct file *file;
	struct early_files *files;
	struct anon_vma *anon_vma;	/* keeps the reverse map of the pages while no program maps them */
	struct mem_cgroup *memcg;
	struct pid *reader;
	loff_t pos;
	unsigned int nr;
	struct folio *folios[];
};

static struct early_files *early_files_of(const struct inode *inode)
{
	return &early_files[hash_ptr(inode, EARLY_FILES_BITS)];
}

static void early_files_put(struct early_files *files)
{
	if (atomic_dec_and_test(&files->reads) && waitqueue_active(&files->wait))
		wake_up_all(&files->wait);
}

static void early_reads_put(void)
{
	atomic_dec(&early_reads);
	smp_mb__after_atomic();
	if (waitqueue_active(&early_room))
		wake_up(&early_room);
}

/* The other half is get_write_access() and read_early_drain(): either they see the count or this sees the writer. */
static struct early_files *early_files_get(const struct inode *inode)
{
	struct early_files *files = early_files_of(inode);

	atomic_inc(&files->reads);
	smp_mb__after_atomic();
	if (!atomic_read(&files->writers) && !inode_is_open_for_write(inode))
		return files;
	early_files_put(files);
	return NULL;
}

/* After get_write_access(): the reads that have returned get what the file holds now. */
void read_early_drain(struct inode *inode)
{
	struct early_files *files = early_files_of(inode);

	smp_mb();
	if (likely(!atomic_read(&files->reads)))
		return;
	atomic_inc(&files->writers);
	wait_event(files->wait, !atomic_read(&files->reads));
	atomic_dec(&files->writers);
}

static unsigned int early_cached(struct address_space *mapping, pgoff_t first, pgoff_t last)
{
	XA_STATE(xas, &mapping->i_pages, first);
	struct folio *folio;
	unsigned int n = 0;

	rcu_read_lock();
	xas_for_each(&xas, folio, last) {
		if (xas_retry(&xas, folio) || xa_is_value(folio) || !folio_test_uptodate(folio))
			continue;
		n += min(last, folio_next_index(folio) - 1) - max(first, folio->index) + 1;
	}
	rcu_read_unlock();
	return n;
}

/* The page of the file, uptodate and with a reference. */
static struct folio *early_source(struct early_read *r, pgoff_t index, pgoff_t last)
{
	struct address_space *mapping = r->file->f_mapping;
	struct folio *folio = filemap_get_folio(mapping, index);

	if (IS_ERR(folio)) {
		struct file_ra_state ra;

		/* thrown out again, or there was no memory for it */
		file_ra_state_init(&ra, mapping);
		page_cache_sync_readahead(mapping, &ra, r->file, index, last - index + 1);
	} else {
		if (folio_test_readahead(folio))
			page_cache_async_readahead(mapping, &r->file->f_ra, r->file, folio, last - index + 1);
		if (folio_test_uptodate(folio)) {
			folio_mark_accessed(folio);
			return folio;
		}
		folio_put(folio);
	}
	for (int try = 1;; try++) {
		folio = read_mapping_folio(mapping, index, r->file);
		if (!IS_ERR(folio) || try == EARLY_TRIES)
			return folio;
	}
}

static int early_fill(struct early_read *r, unsigned int n)
{
	const pgoff_t last = (r->pos + ((loff_t)r->nr << PAGE_SHIFT) - 1) >> PAGE_SHIFT;
	loff_t pos = r->pos + ((loff_t)n << PAGE_SHIFT);
	size_t done = 0;

	while (done < PAGE_SIZE) {
		struct folio *src = early_source(r, pos >> PAGE_SHIFT, last);
		const size_t bytes = min(PAGE_SIZE - done, PAGE_SIZE - offset_in_page(pos));

		if (IS_ERR(src))
			return PTR_ERR(src);
		memcpy_from_folio(folio_address(r->folios[n]) + done, src, offset_in_folio(src, pos), bytes);
		folio_put(src);
		done += bytes;
		pos += bytes;
	}
	return 0;
}

static void early_work(struct work_struct *work)
{
	struct early_read *r = container_of(work, struct early_read, work);
	struct mem_cgroup *was = set_active_memcg(r->memcg);
	int error = 0;

	for (unsigned int i = 0; i < r->nr; i++) {
		struct folio *folio = r->folios[i];

		if (!error) {
			error = early_fill(r, i);
			if (error)
				kill_pid(r->reader, SIGBUS, 1);
		}
		if (error)
			folio_zero_range(folio, 0, PAGE_SIZE);
		__folio_mark_uptodate(folio);
		folio_mark_dirty(folio);
		folio_add_lru(folio);
		remove_migration_ptes(folio, folio, 0);
		folio_unlock(folio);
		folio_put(folio);
		cond_resched();
	}
	set_active_memcg(was);
	early_files_put(r->files);
	fput(r->file);
	put_anon_vma(r->anon_vma);
	mem_cgroup_put(r->memcg);
	put_pid(r->reader);
	kfree(r);
	early_reads_put();
}

static int early_pinned_pmd(pmd_t *pmd, unsigned long addr, unsigned long next, struct mm_walk *walk)
{
	spinlock_t *ptl = pmd_trans_huge_lock(pmd, walk->vma);
	int pinned = 0;

	if (ptl) {
		if (pmd_present(*pmd))
			pinned = folio_maybe_dma_pinned(pmd_folio(*pmd));
		spin_unlock(ptl);
		walk->action = ACTION_CONTINUE;
	}
	return pinned;
}

static int early_pinned_pte(pte_t *pte, unsigned long addr, unsigned long next, struct mm_walk *walk)
{
	const pte_t entry = ptep_get(pte);
	struct folio *folio = pte_present(entry) ? vm_normal_folio(walk->vma, addr, entry) : NULL;

	return folio && folio_maybe_dma_pinned(folio);
}

static const struct mm_walk_ops early_pinned = {
	.pmd_entry = early_pinned_pmd,
	.pte_entry = early_pinned_pte,
	.walk_lock = PGWALK_RDLOCK,
};

static pmd_t *early_pmd(struct mm_struct *mm, unsigned long addr)
{
	p4d_t *p4d = p4d_alloc(mm, pgd_offset(mm, addr), addr);
	pud_t *pud = p4d ? pud_alloc(mm, p4d, addr) : NULL;
	pmd_t *pmd = pud ? pmd_alloc(mm, pud, addr) : NULL;

	return pmd && !pte_alloc(mm, pmd) ? pmd : NULL;
}

/* Put the pages in place of the buffer's, out of reach.  Returns how many, from the start: another thread that touches the buffer now gets its own page there. */
static unsigned int early_map(struct early_read *r, unsigned long start)
{
	const unsigned long end = start + ((unsigned long)r->nr << PAGE_SHIFT);
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long addr = start;
	unsigned int done = 0;

	if (mmap_read_lock_killable(mm))
		return 0;
	vma = vma_lookup(mm, start);
	if (!vma || end > vma->vm_end || !vma_is_anonymous(vma) || !(vma->vm_flags & VM_WRITE) ||
	    (vma->vm_flags & (VM_SHARED | VM_LOCKED | VM_GROWSDOWN | VM_HUGETLB | VM_DROPPABLE | VM_SPECIAL)) ||
	    userfaultfd_armed(vma) || anon_vma_prepare(vma) || walk_page_range(mm, start, end, &early_pinned, NULL))
		goto out;
	zap_page_range_single(vma, start, end - start, NULL);
	while (addr != end) {
		const unsigned long stop = pmd_addr_end(addr, end);
		pmd_t *pmd = early_pmd(mm, addr);
		spinlock_t *ptl;
		pte_t *first, *pte;

		first = pte = pmd ? pte_offset_map_lock(mm, pmd, addr, &ptl) : NULL;
		if (!pte)
			break;
		for (; addr != stop && pte_none(ptep_get(pte)); addr += PAGE_SIZE, pte++) {
			struct folio *folio = r->folios[done++];
			swp_entry_t entry = make_writable_migration_entry(folio_pfn(folio));

			/* anonymous, as after try_to_migrate(): remove_migration_ptes() finds the place by these two and counts the mapping */
			__folio_set_swapbacked(folio);
			folio->index = linear_page_index(vma, addr);
			folio_move_anon_rmap(folio, vma);
			inc_mm_counter(mm, MM_ANONPAGES);
			entry = make_migration_entry_dirty(make_migration_entry_young(entry));
			set_pte_at(mm, addr, pte, pte_swp_mksoft_dirty(swp_entry_to_pte(entry)));
		}
		pte_unmap_unlock(first, ptl);
		if (addr != stop)
			break;
	}
	if (done) {
		r->anon_vma = vma->anon_vma;
		get_anon_vma(r->anon_vma);
	}
out:
	mmap_read_unlock(mm);
	return done;
}

static void early_free(struct early_read *r, unsigned int from)
{
	for (unsigned int i = from; i < r->nr; i++) {
		folio_unlock(r->folios[i]);
		folio_put(r->folios[i]);
	}
	r->nr = from;
}

static struct early_read *early_alloc(unsigned int nr)
{
	struct early_read *r = kmalloc(struct_size(r, folios, nr), GFP_KERNEL);

	if (!r)
		return NULL;
	for (r->nr = 0; r->nr < nr; r->nr++) {
		struct folio *folio = folio_alloc(GFP_HIGHUSER_MOVABLE | __GFP_NOWARN | __GFP_NORETRY, 0);

		if (folio && mem_cgroup_charge(folio, current->mm, GFP_KERNEL)) {
			folio_put(folio);
			folio = NULL;
		}
		if (!folio) {
			early_free(r, 0);
			kfree(r);
			return NULL;
		}
		__folio_set_locked(folio);
		r->folios[r->nr] = folio;
	}
	return r;
}

/*
 * filemap_read() starts here with a big read.  Returns the bytes it has taken over, whole pages from the start of @iter; both are moved on past them.  The rest is read
 * the ordinary way.
 */
ssize_t read_early(struct kiocb *iocb, struct iov_iter *iter)
{
	const size_t count = iov_iter_count(iter);
	const unsigned int nr = count >> PAGE_SHIFT;
	const loff_t pos = iocb->ki_pos;
	const pgoff_t first = pos >> PAGE_SHIFT, last = (pos + count - 1) >> PAGE_SHIFT;
	struct file *file = iocb->ki_filp;
	struct address_space *mapping = file->f_mapping;
	struct inode *inode = mapping->host;
	struct early_files *files;
	struct early_read *r;
	unsigned long start;
	ssize_t bytes;

	if (ktime_get_ns() - current->big_read_end > EARLY_GAP_NS || !early_wq || !READ_ONCE(early_on))
		return 0;
	if (!iter_is_ubuf(iter) || !current->mm || !is_sync_kiocb(iocb) ||
	    (iocb->ki_flags & (IOCB_DIRECT | IOCB_NOWAIT | IOCB_WAITQ)))
		return 0;
	start = (unsigned long)iter_iov_addr(iter);
	if (!PAGE_ALIGNED(start | count) || nr < EARLY_MIN_PAGES || nr > EARLY_MAX_PAGES)
		return 0;
	if (!S_ISREG(inode->i_mode) || !inode->i_sb->s_bdev || IS_DAX(inode) || !mapping->a_ops->read_folio ||
	    pos + count > i_size_read(inode))
		return 0;
	if (last - first + 1 - early_cached(mapping, first, last) < EARLY_MIN_PAGES || !user_pages_above(WMARK_MIN))
		return 0;
	/* Waits for the oldest read to end, not for this one. */
	if (wait_event_killable_exclusive(early_room, atomic_add_unless(&early_reads, 1, EARLY_READS)))
		return 0;
	files = early_files_get(inode);
	if (!files)
		goto no_file;

	page_cache_sync_readahead(mapping, &file->f_ra, file, first, last - first + 1);
	r = early_alloc(nr);
	if (!r)
		goto no_pages;
	early_free(r, early_map(r, start));
	if (!r->nr) {
		kfree(r);
		goto no_pages;
	}
	bytes = (ssize_t)r->nr << PAGE_SHIFT;
	r->file = get_file(file);
	r->files = files;
	r->memcg = get_mem_cgroup_from_mm(current->mm);
	r->reader = get_task_pid(current, PIDTYPE_TGID);
	r->pos = pos;
	INIT_WORK(&r->work, early_work);
	queue_work(early_wq, &r->work);

	iov_iter_advance(iter, bytes);
	iocb->ki_pos += bytes;
	file->f_ra.prev_pos = iocb->ki_pos;
	return bytes;
no_pages:
	early_files_put(files);
no_file:
	early_reads_put();
	return 0;
}

/*
 * A fault met a migration entry.  A page that is being moved is back in a moment; one that is being read takes as long as the disk, and the fault must not keep the locks
 * of the program's memory that long.  True: they are released and the page was waited for, the fault is to be retried.
 */
bool read_early_fault_wait(struct vm_fault *vmf)
{
	struct folio *folio = NULL;
	spinlock_t *ptl;
	pte_t *pte;

	if (!(vmf->flags & FAULT_FLAG_VMA_LOCK) &&
	    (!fault_flag_allow_retry_first(vmf->flags) || (vmf->flags & FAULT_FLAG_RETRY_NOWAIT)))
		return false;
	pte = pte_offset_map_lock(vmf->vma->vm_mm, vmf->pmd, vmf->address, &ptl);
	if (!pte)
		return false;
	if (pte_same(ptep_get(pte), vmf->orig_pte)) {
		folio = pfn_swap_entry_folio(pte_to_swp_entry(vmf->orig_pte));
		if (folio_test_uptodate(folio))
			folio = NULL;
		else
			folio_get(folio);
	}
	pte_unmap_unlock(pte, ptl);
	if (!folio)
		return false;
	release_fault_lock(vmf);
	folio_wait_locked_killable(folio);
	folio_put(folio);
	return true;
}

static int __init read_early_init(void)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(early_files); i++)
		init_waitqueue_head(&early_files[i].wait);
	early_wq = alloc_workqueue("read_early", WQ_UNBOUND | WQ_HIGHPRI, EARLY_READS);
	return 0;
}
core_initcall(read_early_init);
