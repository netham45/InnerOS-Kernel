/* Native placement only; the portable core owns the controller personality. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/eventhandler.h>
#include <sys/module.h>
#include <sys/malloc.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/priv.h>
#include <sys/fcntl.h>
#include <sys/lock.h>
#include <sys/sx.h>
#include <sys/sysent.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include "lkl_loader.h"

#ifndef LKL_LOADER_TEST_ACCESS
#define LKL_LOADER_TEST_ACCESS 0
#endif
#if LKL_LOADER_TEST_ACCESS
#include "lkl_core_test_abi.h"
#include "lkl_loader_test.h"
#endif

MALLOC_DEFINE(M_LKL, "lkl", "LKL core and host allocations");
static void *image;
static void *allocation;
typedef int (*blob_ctl_fn)(void *, unsigned int, void *, unsigned int);
static blob_ctl_fn blob_ctl;
static size_t image_size;
static int bootstrap_number = NO_SYSCALL;
static struct sx loader_lock;
static struct lkl_kimports imports;
static struct lkl_kabi kabi;
static bool unloading;
static bool loaded;

static bool
blob_pointer(const void *pointer)
{
	return ((uintptr_t)pointer >= (uintptr_t)image &&
	    (uintptr_t)pointer - (uintptr_t)image < image_size);
}

#if __FreeBSD_version < 1200000
static eventhandler_tag endpoint_exit_tag;

static void
legacy_endpoint_exit(void *unused, struct proc *p)
{
	(void)unused;
	/*
	 * exit1 has stopped all siblings (sv_thread_detach clears their
	 * pointers before kern_thr_exit). The last thread may have reached
	 * exit1 via sigexit without taking the LKL EXIT hook. Clear its
	 * pointer before 11.x Linuxulator's global thread_dtor frees it.
	 * The core, not this hook, still owns and reaps the endpoint.
	 */
	if (blob_pointer(p->p_sysent) && p->p_sysent->sv_size == 1)
		curthread->td_emuldata = NULL;
}
#endif

/*
 * There are no lifecycle hooks in the FreeBSD 11 sysentvec.  Cover inherited
 * vectors too, rather than pretending INIT calls are a process reference count.
 * In 14 zombies leave allproc. Walk the complete child tree as well: an
 * exiting native parent may itself have left allproc before reparenting its
 * blob-vector child, so checking only one level of children is insufficient.
 */
static bool
vectors_live(void)
{
	struct proc *p;
	bool live;

	live = false;
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		if (blob_pointer(p->p_sysent)) {
			live = true;
			break;
		}
	}
	sx_sunlock(&allproc_lock);
	if (live)
		return (true);
	/* Admission is blocked by loader_lock; avoid nesting global sx locks. */
	sx_slock(&proctree_lock);
	p = &proc0;
	while (!live) {
		if (blob_pointer(p->p_sysent)) {
			live = true;
			break;
		}
		if (!LIST_EMPTY(&p->p_children)) {
			p = LIST_FIRST(&p->p_children);
			continue;
		}
		while (p != &proc0 && LIST_NEXT(p, p_sibling) == NULL)
			p = p->p_pptr;
		if (p == &proc0)
			break;
		p = LIST_NEXT(p, p_sibling);
	}
	sx_sunlock(&proctree_lock);
	return (live);
}

SYSCTL_NODE(_kern, OID_AUTO, lkl_loader, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "LKL bootstrap loader");
SYSCTL_INT(_kern_lkl_loader, OID_AUTO, bootstrap, CTLFLAG_RD,
    &bootstrap_number, 0, "Native bootstrap syscall number");

static bool
span(lkl_u64 offset, lkl_u64 length, lkl_u64 limit)
{
	return (offset <= limit && length <= limit - offset);
}

static int
validate_header(const struct lkl_blob_header *h, size_t file_size)
{
	size_t n;

	if (file_size < sizeof(*h))
		return (EINVAL);
	if (h->magic != LKL_BLOB_MAGIC || h->version != LKL_CORE_ABI_VERSION ||
	    h->size != sizeof(*h) || h->kimports_version != LKL_KIMPORTS_VERSION ||
	    h->kabi_version != LKL_KABI_VERSION || h->image_size != file_size ||
	    h->image_size < sizeof(*h) ||
	    h->align != LKL_BLOB_ALIGN || h->total_size < h->image_size ||
	    h->total_size > 512 * 1024 * 1024 ||
	    h->total_size % LKL_BLOB_ALIGN != 0 || h->relocated_base != 0 ||
	    h->boot_copyin != 0 || h->reserved0 != 0 ||
	    (h->flags & ~LKL_BLOB_F_CORE_TEST) != 0 || h->text_size == 0 ||
	    h->text_off < sizeof(*h) ||
	    !span(h->text_off, h->text_size, h->image_size) ||
	    !span(h->data_off, h->data_size, h->image_size) ||
	    !span(h->data_pristine_off, h->data_size, h->image_size) ||
	    !span(h->bss_off, h->bss_size, h->total_size) ||
	    h->reloc_count > h->image_size / sizeof(struct lkl_reloc) ||
	    !span(h->reloc_off, h->reloc_count * sizeof(struct lkl_reloc), h->image_size) ||
	    h->reloc_off % __alignof(struct lkl_reloc) != 0 ||
	    h->imports_size != sizeof(struct lkl_kimports) ||
	    !span(h->imports_off, h->imports_size, h->total_size) ||
	    h->kabi_size != sizeof(struct lkl_kabi) ||
	    !span(h->kabi_off, h->kabi_size, h->total_size) ||
	    !span(h->log_off, h->log_size, h->total_size) ||
	    h->ctl_entry_off < h->text_off ||
	    !span(h->ctl_entry_off - h->text_off, 1, h->text_size) ||
	    h->kctl_entry_off < h->text_off ||
	    !span(h->kctl_entry_off - h->text_off, 1, h->text_size))
		return (EINVAL);
	for (n = 0; n < nitems(h->reserved); n++)
		if (h->reserved[n] != 0)
			return (EINVAL);
	return (0);
}

/* Called only after the header bounds the complete relocation table. */
static int
validate_relocations(const void *base)
{
	const struct lkl_blob_header *h = base;
	const struct lkl_reloc *r;
	lkl_u64 n;

	r = (const void *)((const char *)base + h->reloc_off);
	for (n = 0; n < h->reloc_count; n++)
		if (!span(r[n].offset, sizeof(lkl_u64), h->total_size) ||
		    r[n].addend > h->total_size)
			return (EINVAL);
	return (0);
}

static int
read_image(struct thread *td)
{
	struct nameidata nd;
	struct vattr va;
	struct vnode *vp;
	struct lkl_blob_header header;
	void *new_allocation, *new_image;
	ssize_t resid;
	int flags, error;

	flags = FREAD;
	new_allocation = new_image = NULL;
#if __FreeBSD_version >= 1400000
	NDINIT(&nd, LOOKUP, FOLLOW, UIO_SYSSPACE, "/boot/modules/lkl-core.bin");
#else
	NDINIT(&nd, LOOKUP, FOLLOW, UIO_SYSSPACE, "/boot/modules/lkl-core.bin", td);
#endif
	error = vn_open(&nd, &flags, 0, NULL);
	if (error != 0)
		return (error);
#if __FreeBSD_version >= 1400000
	NDFREE_PNBUF(&nd);
#else
	NDFREE(&nd, NDF_ONLY_PNBUF);
#endif
	vp = nd.ni_vp;
	error = VOP_GETATTR(vp, &va, td->td_ucred);
	if (error == 0 && (vp->v_type != VREG ||
	    va.va_size < (off_t)sizeof(struct lkl_blob_header) ||
	    va.va_size > 512 * 1024 * 1024))
		error = EINVAL;
	if (error == 0) {
		error = vn_rdwr(UIO_READ, vp, &header, sizeof(header), 0,
		    UIO_SYSSPACE, IO_NODELOCKED, td->td_ucred, NOCRED, &resid, td);
		if (error == 0 && resid != 0)
			error = EINVAL;
		if (error == 0)
			error = validate_header(&header, va.va_size);
	}
	if (error == 0) {
		new_allocation = lkl_native_malloc(header.total_size + LKL_BLOB_ALIGN - 1,
		    M_LKL, M_WAITOK | M_EXEC | M_ZERO);
		if (new_allocation == NULL) {
			error = ENOMEM;
		} else {
			/* 11's roundup2 uses the alignment operand's integer-width mask. */
			new_image = (void *)roundup2((uintptr_t)new_allocation,
			    (uintptr_t)LKL_BLOB_ALIGN);
			error = vn_rdwr(UIO_READ, vp, new_image, (int)header.image_size, 0,
			    UIO_SYSSPACE, IO_NODELOCKED, td->td_ucred, NOCRED, &resid, td);
			if (error == 0 && (resid != 0 ||
			    bcmp(&header, new_image, sizeof(header)) != 0))
				error = EINVAL;
			if (error == 0)
				error = validate_header(new_image, va.va_size);
			if (error == 0)
				error = validate_relocations(new_image);
		}
	}
#if __FreeBSD_version >= 1400000
	VOP_UNLOCK(vp);
#else
	VOP_UNLOCK(vp, 0);
#endif
	vn_close(vp, FREAD, td->td_ucred, td);
	if (error != 0) {
		if (new_allocation != NULL)
			free(new_allocation, M_LKL);
		return (error);
	}
	/* Publish only a completely validated, executable image. */
	allocation = new_allocation;
	image = new_image;
	image_size = header.total_size;
	blob_ctl = (blob_ctl_fn)((uintptr_t)new_image + header.kctl_entry_off);
	return (0);
}

/* One register-sized argument. Nonzero values exist in test builds only. */
struct bootstrap_args { register_t test_case; };

static int
bootstrap(struct thread *td, void *raw)
{
	struct bootstrap_args *uap = raw;
	struct lkl_ctl_init_args init;
	struct lkl_ctl_attach_args attach;
#if LKL_CORE_TEST
	struct lkl_ctl_state_args state;
	struct lkl_kimports test_imports;
	struct lkl_kabi test_kabi;
#endif
	int error;

	error = priv_check(td, PRIV_DRIVER);
	if (error != 0)
		return (error);
	sx_xlock(&loader_lock);
	if (unloading) {
		error = EBUSY;
		goto out;
	}
	bzero(&init, sizeof(init));
	init.magic = LKL_INIT_ARGS_MAGIC;
	init.version = LKL_CORE_ABI_VERSION;
	init.size = sizeof(init);
	init.sys_ctl_num = bootstrap_number;
	init.kimports = &imports;
	init.kabi = &kabi;
	if (uap->test_case != 0) {
#if LKL_CORE_TEST
		if (uap->test_case == 3) {
			bzero(&state, sizeof(state));
			state.size = sizeof(state);
			error = blob_ctl(td, LKL_CTL_STATE, &state, LKL_CALL_KERNEL);
			if (error == 0)
				td->td_retval[0] = state.state;
			goto out;
		}
		test_imports = imports;
		test_kabi = kabi;
		switch (uap->test_case) {
		case 1: test_imports.magic ^= 1; break;
		case 2: test_imports.version++; break;
		case 4: test_kabi.magic ^= 1; break;
		case 5: test_kabi.version++; break;
		case 6: test_imports.pmap_enter = NULL; break;
		default: error = EINVAL; goto out;
		}
		init.kimports = &test_imports;
		init.kabi = &test_kabi;
		error = blob_ctl(td, LKL_CTL_INIT, &init, LKL_CALL_KERNEL);
#else
		error = EINVAL;
#endif
		goto out;
	}
	error = blob_ctl(td, LKL_CTL_INIT, &init, LKL_CALL_KERNEL);
	if (error != 0 && error != EALREADY)
		goto out;
	bzero(&attach, sizeof(attach));
	attach.size = sizeof(attach);
	error = blob_ctl(td, LKL_CTL_ATTACH, &attach, LKL_CALL_KERNEL);
	if (error == 0)
		td->td_retval[0] = bootstrap_number;
out:
	sx_xunlock(&loader_lock);
	return (error);
}

static struct syscall_helper_data bootstrap_syscalls[] = {
	{ .new_sysent = { .sy_narg = 1, .sy_call = bootstrap },
	  .syscall_no = LKL_SYS_CTL },
	SYSCALL_INIT_LAST
};

#if LKL_LOADER_TEST_ACCESS
/*
 * Default-off test accessor (lkl_loader_test.h).  It drives this module's own
 * image through the real blob_ctl with kernel pointers under loader_lock.  It
 * never attaches a vector, seals, resets or exports anything from the blob, and
 * MOD_UNLOAD refuses while a lease is live.
 */
struct lkl_loader_test_lease {
	unsigned int cookie;
};
static struct lkl_loader_test_lease test_lease = { 0x4c544c31U };
static bool test_lease_live;

static bool
test_lease_valid(const struct lkl_loader_test_lease *lease)
{
	sx_assert(&loader_lock, SA_XLOCKED);
	return (lease == &test_lease && test_lease_live && loaded && !unloading &&
	    blob_ctl != NULL);
}

static bool
test_op_allowed(unsigned int op, const void *arg)
{
	switch (op) {
	case LKL_CTL_INIT:
	case LKL_CTL_BOOT:
	case LKL_CTL_HALT:
	case LKL_CTL_STATE:
	case LKL_CTL_LOG_READ:
	case LKL_CTL_TEST_FAULT:
		return (true);
	case LKL_CTL_LIFECYCLE:
		/* Query only: SEAL/UNSEAL belong to MOD_UNLOAD. */
		return (arg != NULL &&
		    ((const struct lkl_ctl_lifecycle_args *)arg)->flags == 0);
	default:
		return (false);
	}
}

static int
test_acquire(struct lkl_loader_test_lease **out)
{
	int error;

	error = priv_check(curthread, PRIV_DRIVER);
	if (error != 0)
		return (error);
	if (!loaded)
		return (ENXIO);
	sx_xlock(&loader_lock);
	if (!loaded || unloading || blob_ctl == NULL)
		error = ENXIO;
	else if (test_lease_live)
		error = EBUSY;
	else {
		test_lease_live = true;
		*out = &test_lease;
	}
	sx_xunlock(&loader_lock);
	return (error);
}

static void
test_release(struct lkl_loader_test_lease *lease)
{
	sx_xlock(&loader_lock);
	if (lease == &test_lease)
		test_lease_live = false;
	sx_xunlock(&loader_lock);
}

static int
test_image(struct lkl_loader_test_lease *lease, struct lkl_loader_test_image *out)
{
	int error;

	sx_xlock(&loader_lock);
	if (!test_lease_valid(lease)) {
		error = EINVAL;
	} else {
		out->base = image;
		out->total_size = image_size;
		error = 0;
	}
	sx_xunlock(&loader_lock);
	return (error);
}

static int
test_init_args(struct lkl_loader_test_lease *lease, struct lkl_ctl_init_args *out)
{
	int error;

	sx_xlock(&loader_lock);
	if (!test_lease_valid(lease)) {
		error = EINVAL;
	} else {
		bzero(out, sizeof(*out));
		out->magic = LKL_INIT_ARGS_MAGIC;
		out->version = LKL_CORE_ABI_VERSION;
		out->size = sizeof(*out);
		out->sys_ctl_num = bootstrap_number;
		out->kimports = &imports;
		out->kabi = &kabi;
		error = 0;
	}
	sx_xunlock(&loader_lock);
	return (error);
}

static int
test_ctl(struct lkl_loader_test_lease *lease, struct thread *td,
    unsigned int op, void *arg)
{
	int error;

	if (td != curthread)
		return (EINVAL);
	if (!test_op_allowed(op, arg))
		return (EPERM);
	sx_xlock(&loader_lock);
	if (!test_lease_valid(lease))
		error = EINVAL;
	else
		error = blob_ctl(td, op, arg, LKL_CALL_KERNEL);
	sx_xunlock(&loader_lock);
	return (error);
}

static int
test_invoke(struct lkl_loader_test_lease *lease,
    int (*fn)(lkl_loader_test_ctl_fn entry, void *cookie), void *cookie)
{
	int error;

	sx_xlock(&loader_lock);
	if (!test_lease_valid(lease))
		error = EINVAL;
	else
		error = fn(blob_ctl, cookie);
	sx_xunlock(&loader_lock);
	return (error);
}

const struct lkl_loader_test_api lkl_loader_test_api = {
	.version = LKL_LOADER_TEST_VERSION,
	.size = sizeof(struct lkl_loader_test_api),
	.acquire = test_acquire,
	.release = test_release,
	.image = test_image,
	.init_args = test_init_args,
	.ctl = test_ctl,
	.invoke = test_invoke,
};
#endif

static int
loader_event(module_t module, int event, void *arg)
{
	struct lkl_ctl_lifecycle_args lifecycle;
	int error;

	(void)module;
	(void)arg;
	switch (event) {
	case MOD_LOAD:
		sx_init(&loader_lock, "lkl loader");
		error = read_image(curthread);
		if (error != 0) {
			sx_destroy(&loader_lock);
			return (error);
		}
		lkl_native_tables(&imports, &kabi);
#if __FreeBSD_version < 1200000
		endpoint_exit_tag = EVENTHANDLER_REGISTER(process_exit,
		    legacy_endpoint_exit, NULL, EVENTHANDLER_PRI_FIRST);
		if (endpoint_exit_tag == NULL) {
			error = ENOMEM;
			goto load_failure;
		}
		imports.reserved[LKL_KIMPORTS_LEGACY_EMULDATA_EXIT] = 1;
#endif
		{
			const char *missing = lkl_kimports_first_missing(&imports);

			if (missing != NULL) {
				/* One load-time diagnostic; never a steady-state path. */
				printf("lkl_loader: missing required import %s\n", missing);
				error = EINVAL;
			} else {
				error = syscall_helper_register(bootstrap_syscalls, 0);
			}
		}
		if (error != 0) {
#if __FreeBSD_version < 1200000
load_failure:
			if (endpoint_exit_tag != NULL) {
				EVENTHANDLER_DEREGISTER(process_exit, endpoint_exit_tag);
				endpoint_exit_tag = NULL;
			}
#endif
			free(allocation, M_LKL);
			allocation = image = NULL;
			image_size = 0;
			blob_ctl = NULL;
			sx_destroy(&loader_lock);
			return (error);
		}
		bootstrap_number = bootstrap_syscalls[0].syscall_no;
		loaded = true;
		return (0);
	case MOD_UNLOAD:
		/* module_register_init invokes UNLOAD even when LOAD failed. */
		if (!loaded)
			return (0);
		sx_xlock(&loader_lock);
#if LKL_LOADER_TEST_ACCESS
		/* A live test lease owns the image: never unload under it. */
		if (test_lease_live) {
			sx_xunlock(&loader_lock);
			return (EBUSY);
		}
#endif
		if (vectors_live()) {
			sx_xunlock(&loader_lock);
			return (EBUSY);
		}
		bzero(&lifecycle, sizeof(lifecycle));
		lifecycle.size = sizeof(lifecycle);
		lifecycle.flags = LKL_LC_SEAL;
		error = blob_ctl(curthread, LKL_CTL_LIFECYCLE, &lifecycle, LKL_CALL_KERNEL);
		if (error != 0 || !lifecycle.unload_ok || lifecycle.nproc_vec != 0 ||
		    lifecycle.nkthread != 0 || lifecycle.ncallout != 0 ||
		    lifecycle.nupcall != 0 || lifecycle.nin_blob != 0 ||
		    lifecycle.mem_wired_bytes != 0) {
			if (error == 0) {
				lifecycle.flags = LKL_LC_UNSEAL;
				(void)blob_ctl(curthread, LKL_CTL_LIFECYCLE, &lifecycle, LKL_CALL_KERNEL);
			}
			sx_xunlock(&loader_lock);
			return (EBUSY);
		}
		unloading = true;
		sx_xunlock(&loader_lock);
		/* Drain outside loader_lock: a syscall may be waiting to take it. */
		error = syscall_helper_unregister(bootstrap_syscalls);
		if (error != 0) {
			sx_xlock(&loader_lock);
			unloading = false;
			lifecycle.flags = LKL_LC_UNSEAL;
			(void)blob_ctl(curthread, LKL_CTL_LIFECYCLE, &lifecycle, LKL_CALL_KERNEL);
			sx_xunlock(&loader_lock);
			return (error);
		}
#if __FreeBSD_version < 1200000
		EVENTHANDLER_DEREGISTER(process_exit, endpoint_exit_tag);
		endpoint_exit_tag = NULL;
#endif
		free(allocation, M_LKL);
		allocation = image = NULL;
		image_size = 0;
		blob_ctl = NULL;
		loaded = false;
		bootstrap_number = NO_SYSCALL;
		sx_destroy(&loader_lock);
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t loader_module = { "lkl_loader", loader_event, NULL };
DECLARE_MODULE(lkl_loader, loader_module, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
MODULE_VERSION(lkl_loader, 1);
