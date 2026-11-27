/* Native objects, not blob layout mirrors. See iface_native_coverage.h for
 * ownership and VFS delegation. No fixture mutates shared process lists or
 * credentials. Native WAITOK interiors retain isolation's owned job lifetime.
 */
#include "iface_internal.h"
#include "iface_shared_cases.h"
#include "iface_native_coverage.h"
#include "iface_isolation.h"
#include "iface_control.h"
#include "../lkl_loader/lkl_loader.h"
#include <sys/capsicum.h>
#include <machine/sysarch.h>
#include <machine/proc.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/kernel.h>
#include <sys/sched.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sx.h>
#include <sys/syscall.h>
#include <sys/sysent.h>
#include <sys/sysproto.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>
#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>

#define NC_GUARD 0x63c12b90d4a758efULL
#define NC_GUARDED(TYPE, NAME) struct { \
    uint64_t before; TYPE value; uint64_t after; \
} NAME
#define NC_INTACT(G) ((G).before == NC_GUARD && (G).after == ~NC_GUARD)
#define NC_INIT(G) do { \
    bzero(&(G), sizeof(G)); (G).before = NC_GUARD; (G).after = ~NC_GUARD; \
} while (0)

static void
nc_detail(struct iface_context *ctx, const char *text)
{
    if (ctx->result->detail[0] == '\0')
        strlcpy(ctx->result->detail, text, sizeof(ctx->result->detail));
}

/* Actual module_register_init/SYSINIT dispatch, not manually registering an
 * already-live module. The private metadata belongs to this translation unit.
 */
struct nc_module_state {
    module_t module;
    unsigned int loads;
    unsigned int callbacks;
    unsigned int token;
};
static struct nc_module_state nc_loaded;
static unsigned int nc_init_calls;
static unsigned int nc_init_token;

static int
nc_modevent(module_t module, int event, void *arg)
{
    struct nc_module_state *state = arg;

    if (event == MOD_LOAD) {
        state->module = module;
        state->loads++;
        state->token = 0x19e7;
        return (0);
    }
    /* This KLD also owns the real test module. Veto before either metadata
     * module can be unregistered while another case retains callbacks. */
    if (event == MOD_UNLOAD || event == MOD_QUIESCE)
        return (iface_control_quiesce());
    if (event == MOD_SHUTDOWN)
        return (0);
    state->callbacks++;
    state->token ^= 0x57;
    return (EOPNOTSUPP);
}

static moduledata_t nc_moduledata = {
    "iface_native_coverage", nc_modevent, &nc_loaded
};
DECLARE_MODULE(iface_native_coverage, nc_moduledata, SI_SUB_DRIVERS,
    SI_ORDER_MIDDLE);

static void
nc_sysinit(void *arg)
{
    unsigned int *token = arg;

    nc_init_calls++;
    *token = 0x31a9;
}
SYSINIT(iface_native_coverage_observe, SI_SUB_DRIVERS, SI_ORDER_FIRST,
    nc_sysinit, &nc_init_token);

static int
nc_module(struct iface_context *ctx)
{
    NC_GUARDED(moduledata_t, g);
    struct nc_module_state state;
    int error;

    NC_INIT(g);
    bzero(&state, sizeof(state));
    /* Exercise every native moduledata member within its guarded extent. */
    g.value.name = "iface native guarded metadata";
    g.value.evhand = nc_modevent;
    g.value.priv = &state;
    error = g.value.evhand(NULL, MOD_LOAD, g.value.priv);
    iface_check(ctx, error == 0 && state.loads == 1 && state.token == 0x19e7 &&
        strcmp(g.value.name, "iface native guarded metadata") == 0,
        "guarded native moduledata callback/payload did not round trip");
    error = g.value.evhand(NULL, -1, g.value.priv);
    iface_check(ctx, error == EOPNOTSUPP && state.callbacks == 1 &&
        state.token == (0x19e7 ^ 0x57) && NC_INTACT(g),
        "native moduledata extent/callback error ABI changed");
    iface_check(ctx, nc_loaded.module != NULL && nc_loaded.loads == 1 &&
        nc_loaded.token == 0x19e7 && module_getid(nc_loaded.module) > 0 &&
        strcmp(module_getname(nc_loaded.module), nc_moduledata.name) == 0,
        "native module_register_init did not dispatch private module metadata");
    return (0);
}

static int
nc_sysinit_observe(struct iface_context *ctx)
{
    iface_check(ctx, nc_init_calls == 1 && nc_init_token == 0x31a9,
        "real loader SYSINIT did not run its typed native payload exactly once");
#if __FreeBSD_version >= 1400000 && defined(TSLOG)
    nc_detail(ctx, "native14 TSLOG SYSINIT dispatch executed sysinit_tslog_shim");
#elif __FreeBSD_version >= 1400000
    nc_detail(ctx, "native14 active non-TSLOG SYSINIT dispatch; no shim call claimed");
#else
    nc_detail(ctx, "native11 direct SYSINIT dispatch; sysinit_tslog_shim absent");
#endif
    return (0);
}

static int
nc_rights(struct iface_context *ctx)
{
    NC_GUARDED(cap_rights_t, g);
    cap_rights_t read_right;
    cap_rights_t *result;

    NC_INIT(g);
    result = ctx->imports->cap_rights_init_(CAP_RIGHTS_VERSION, &g.value,
        CAP_READ, CAP_WRITE, 0ULL);
    cap_rights_init(&read_right, CAP_READ);
    IFACE_SHARED_RIGHTS_INIT(ctx, result == &g.value &&
        cap_rights_is_valid(&g.value) &&
        cap_rights_is_set(&g.value, CAP_READ, CAP_WRITE) &&
        cap_rights_contains(&g.value, &read_right) && NC_INTACT(g));
    cap_rights_clear(&g.value, CAP_WRITE);
    IFACE_SHARED_RIGHTS_MUTATE(ctx,
        cap_rights_is_set(&g.value, CAP_READ) &&
        !cap_rights_is_set(&g.value, CAP_WRITE) && NC_INTACT(g));
    return (0);
}

/* sys_getpid writes the real auxiliary return union of this owned child. */
static int
nc_process_child(struct iface_context *ctx)
{
    struct proc *p, *parent, *walk;
    struct ucred *cred, *held;
    struct thread *td;
    register_t saved[2];
    u_int nesting;
    bool found, linked;
    int error;

    td = curthread;
    p = td->td_proc;
    if (!iface_check(ctx, td == ctx->td && p != &proc0,
        "native process fixture is not an owned isolation child"))
        return (EINVAL);
    /* proctree_lock protects parent, children and sibling links. No writes. */
    sx_slock(&proctree_lock);
    parent = p->p_pptr;
    found = false;
    if (parent != NULL) {
        LIST_FOREACH(walk, &parent->p_children, p_sibling) {
            if (walk == p) {
                found = true;
                break;
            }
        }
    }
    linked = p->p_sibling.le_prev != NULL && *p->p_sibling.le_prev == p;
    if (LIST_NEXT(p, p_sibling) != NULL)
        linked = linked && LIST_NEXT(p, p_sibling)->p_sibling.le_prev ==
            &p->p_sibling.le_next;
    iface_check(ctx, parent != NULL && parent != p && found && linked,
        "native fork parent/children/sibling linkage does not contain owned child");
    iface_check(ctx, LIST_EMPTY(&p->p_children),
        "new owned native child unexpectedly has descendants");
    sx_sunlock(&proctree_lock);

    found = false;
    sx_slock(&allproc_lock);
    LIST_FOREACH(walk, &allproc, p_list) {
        if (walk == p) {
            found = true;
            break;
        }
    }
    linked = p->p_list.le_prev != NULL && *p->p_list.le_prev == p;
    if (LIST_NEXT(p, p_list) != NULL)
        linked = linked && LIST_NEXT(p, p_list)->p_list.le_prev ==
            &p->p_list.le_next;
    iface_check(ctx, found && linked,
        "native allproc p_list linkage does not contain owned child");
    sx_sunlock(&allproc_lock);

#if __FreeBSD_version >= 1400000
    cred = td->td_realucred;
    iface_check(ctx, cred != NULL && cred == td->td_ucred,
        "owned child's real and active native credentials disagree");
#else
    cred = td->td_ucred;
    nc_detail(ctx, "native11 td_ucred reference contract; td_realucred absent");
#endif
    if (iface_check(ctx, cred != NULL, "owned child has no native credential")) {
        held = ctx->imports->crhold(cred);
        iface_check(ctx, held == cred && held->cr_uid == cred->cr_uid,
            "native hold did not retain the child's actual credential");
        if (held != NULL)
            ctx->imports->crfree(held);
    }

    memcpy(saved, td->td_retval, sizeof(saved));
    td->td_uretoff.tdu_off = (off_t)0x123456789abcdefLL;
    iface_check(ctx, td->td_uretoff.tdu_off == (off_t)0x123456789abcdefLL &&
        (void *)&td->td_uretoff == (void *)&td->td_retval[0],
        "native auxiliary offset/return union write or alias changed");
    error = sys_getpid(td, NULL);
    iface_check(ctx, error == 0 && td->td_retval[0] == p->p_pid,
        "native getpid did not write the owned thread's auxiliary return field");
    memcpy(td->td_retval, saved, sizeof(saved));
    nesting = td->td_critnest;
    (ctx->imports->critical_enter)();
    iface_check(ctx, td->td_critnest == nesting + 1,
        "native owned thread critical nesting did not increase");
    (ctx->imports->critical_exit)();
    iface_check(ctx, td->td_critnest == nesting,
        "native owned thread critical nesting was not restored");
    return (0);
}

static int
nc_scalar(struct iface_context *ctx)
{
    unsigned char *bytes;
    __size_t length;
    __uintptr_t base, end;
    uintptr_t middle;

    length = 257;
    bytes = (ctx->imports->malloc)(length, ctx->imports->m_lkl,
        M_NOWAIT | M_ZERO);
    if (!iface_check(ctx, bytes != NULL, "native scalar allocation failed"))
        return (ENOMEM);
    base = (__uintptr_t)bytes;
    end = (__uintptr_t)(bytes + length);
    middle = (uintptr_t)(bytes + length / 2);
    bytes[length - 1] = 0xa7;
    iface_check(ctx, end > base && end - base == length &&
        (unsigned char *)base == bytes &&
        *(unsigned char *)(uintptr_t)(end - 1) == 0xa7 &&
        (unsigned char *)middle == bytes + length / 2 &&
        middle - (uintptr_t)base == length / 2,
        "native size/address types truncated a real allocation extent or pointer");
    ctx->imports->free(bytes, ctx->imports->m_lkl);
    return (0);
}

static int
nc_exec(struct iface_context *ctx)
{
    /* mov $0x3149434e,%eax; ret. Execute only owned native heap memory. */
    static const unsigned char code[] = { 0xb8, 0x4e, 0x43, 0x49, 0x31, 0xc3 };
    unsigned char *memory;
    int (*entry)(void);
    int value, error;

    memory = (ctx->imports->malloc)(PAGE_SIZE, ctx->imports->m_lkl,
        M_NOWAIT | M_ZERO | M_EXEC);
    if (!iface_check(ctx, memory != NULL,
        "production executable allocation adapter returned NULL"))
        return (ENOMEM);
    iface_check(ctx, memory[0] == 0 && memory[PAGE_SIZE - 1] == 0,
        "native executable allocation did not honor M_ZERO");
    error = iface_case_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (error == 0)
        error = iface_case_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (error != 0)
        goto out;
    memcpy(memory, code, sizeof(code));
    entry = (int (*)(void))(uintptr_t)memory;
    value = entry();
    iface_check(ctx, value == 0x3149434e && memory[PAGE_SIZE - 1] == 0,
        "native allocated code execution or allocation boundary changed");
out:
    ctx->imports->free(memory, ctx->imports->m_lkl);
#if __FreeBSD_version >= 1400000
    nc_detail(ctx, "native14 production malloc(M_EXEC) adapter executed malloc_exec memory");
#else
    nc_detail(ctx, "native11 production executable malloc heap; malloc_exec absent, M_EXEC=0");
#endif
    return (error);
}

/* This fixture registers ONLY its new, private malloc_type. Never initialize
 * or uninitialize M_IFACETEST/M_TEMP, which are already live shared types.
 */
static int
nc_malloc_lifetime(struct iface_context *ctx)
{
    struct malloc_type *type;
    unsigned char *memory;
    size_t n;
    int error;

    type = malloc(sizeof(*type), M_TEMP, M_NOWAIT | M_ZERO);
    if (!iface_check(ctx, type != NULL, "private malloc metadata allocation failed"))
        return (ENOMEM);
#if __FreeBSD_version >= 1400000
    type->ks_version = M_VERSION;
#else
    type->ks_magic = M_MAGIC;
#endif
    type->ks_shortdesc = "iface_native_private";
    malloc_init(type); /* Native WAITOK interior: supervisor owns this job. */
    iface_check(ctx, malloc_desc2type(type->ks_shortdesc) == type,
        "native malloc_init did not publish private metadata");
    error = 0;
    memory = malloc(257, type, M_NOWAIT | M_ZERO);
    if (!iface_check(ctx, memory != NULL,
        "private initialized malloc type could not allocate")) {
        error = ENOMEM;
    } else {
        for (n = 0; n < 257 && memory[n] == 0; n++)
            ;
        iface_check(ctx, n == 257,
            "private native malloc allocation did not zero its whole extent");
        memory[0] = 0x19;
        memory[256] = 0x71;
        iface_check(ctx, memory[0] == 0x19 && memory[256] == 0x71,
            "private native malloc allocation boundary write failed");
        error = iface_case_checkpoint(ctx, IFACE_CASE_FIXTURE);
        if (error == 0)
            error = iface_case_checkpoint(ctx, IFACE_CASE_RUNNING);
        free(memory, type);
    }
    malloc_uninit(type);
    iface_check(ctx, malloc_desc2type("iface_native_private") == NULL,
        "native malloc_uninit retained private metadata in the allocator registry");
    free(type, M_TEMP);
    return (error);
}

static int
nc_fdrop(struct iface_context *ctx)
{
    struct file *fp;
    int error;

    fp = NULL;
    error = falloc_noinstall(curthread, &fp);
    if (!iface_check(ctx, error == 0 && fp != NULL,
        "native uninstalled file allocation failed"))
        return (error != 0 ? error : ENOMEM);
#if __FreeBSD_version >= 1400000
    if (!iface_check(ctx, fhold(fp), "native fhold did not acquire a live reference")) {
        error = fdrop(fp, curthread);
        iface_check(ctx, error == 0, "failed-hold fixture release failed");
        return (EINVAL);
    }
#else
    fhold(fp);
#endif
    iface_check(ctx, fp->f_count == 2,
        "private uninstalled file did not gain its second reference");
    error = fdrop(fp, curthread);
    iface_check(ctx, error == 0 && fp->f_count == 1,
        "native nonfinal fdrop did not return zero and retain the file");
    error = fdrop(fp, curthread);
    iface_check(ctx, error == 0, "native final uninstalled file release failed");
#if __FreeBSD_version >= 1400000
    nc_detail(ctx, "native14 nonfinal fdrop inline zero-result branch; _fnoop absent");
#else
    nc_detail(ctx, "native11 nonfinal fdrop executes its native _fnoop inline");
#endif
    return (0);
}

/* Native sysctl_handle_int is the subject. These copy callbacks implement its
 * real kernel-space request transport; no user pointers or registered OIDs.
 */
static int
nc_sysctl_out(struct sysctl_req *req, const void *data, size_t size)
{
    if (req->oldidx > req->oldlen || size > req->oldlen - req->oldidx)
        return (ENOMEM);
    memcpy((char *)req->oldptr + req->oldidx, data, size);
    req->oldidx += size;
    return (0);
}

static int
nc_sysctl_in(struct sysctl_req *req, void *data, size_t size)
{
    if (req->newidx > req->newlen || size > req->newlen - req->newidx)
        return (EINVAL);
    memcpy(data, (const char *)req->newptr + req->newidx, size);
    req->newidx += size;
    return (0);
}

static int
nc_sysctl(struct iface_context *ctx)
{
    NC_GUARDED(int, g);
    struct sysctl_req req;
    int output, input, error;

    NC_INIT(g);
    g.value = 17;
    output = 0;
    input = -931;
    bzero(&req, sizeof(req));
    req.td = curthread;
    req.oldptr = &output;
    req.oldlen = sizeof(output);
    req.oldfunc = nc_sysctl_out;
    req.newptr = &input;
    req.newlen = sizeof(input);
    req.newfunc = nc_sysctl_in;
    error = sysctl_handle_int(NULL, &g.value, 0, &req);
    iface_check(ctx, error == 0 && output == 17 && g.value == input &&
        req.oldidx == sizeof(int) && req.newidx == sizeof(int) && NC_INTACT(g),
        "native sysctl int read/write transport or boundary differs");
    req.oldidx = req.newidx = 0;
    error = sysctl_handle_int(NULL, NULL, 63, &req);
    iface_check(ctx, error == EPERM && output == 63 && req.newidx == 0,
        "native sysctl constant write was not denied after reading its value");
    req.oldidx = req.newidx = 0;
    req.oldlen = sizeof(output) - 1;
    error = sysctl_handle_int(NULL, &g.value, 0, &req);
    iface_check(ctx, error == ENOMEM && req.newidx == 0 &&
        g.value == input && NC_INTACT(g),
        "native sysctl output error still wrote input or hit a canary");
    return (0);
}

static int
nc_dynamic_syscall(struct thread *td, void *args)
{
    (void)args;
    td->td_retval[0] = 0x5e19;
    return (0);
}

static int
nc_syscall_helper(struct iface_context *ctx)
{
    typedef struct syscall_helper_data nc_helpers[2];
    NC_GUARDED(nc_helpers, g);
    register_t saved[2];
    int number, error, call_error;

    error = EEXIST;
    for (number = SYS_MAXSYSCALL - 1; number > 0 && error == EEXIST;
        number--) {
        NC_INIT(g);
        g.value[0].new_sysent.sy_call = nc_dynamic_syscall;
        g.value[0].syscall_no = number;
        g.value[1].syscall_no = NO_SYSCALL;
        error = syscall_helper_register(g.value, 0);
    }
    if (!iface_check(ctx, error == 0,
        "guarded native syscall helper could not acquire a dynamic slot"))
        return (error);
    number = g.value[0].syscall_no;
    iface_check(ctx, g.value[0].registered != 0 &&
        sysent[number].sy_call == nc_dynamic_syscall && NC_INTACT(g),
        "native syscall helper registration lost metadata or escaped its extent");
    call_error = iface_case_checkpoint(ctx, IFACE_CASE_FIXTURE);
    if (call_error == 0)
        call_error = iface_case_checkpoint(ctx, IFACE_CASE_RUNNING);
    if (call_error != 0)
        goto unregister;
    memcpy(saved, curthread->td_retval, sizeof(saved));
    call_error = sysent[number].sy_call(curthread, NULL);
    iface_check(ctx, call_error == 0 && curthread->td_retval[0] == 0x5e19,
        "native registered syscall entry did not execute its return ABI");
    memcpy(curthread->td_retval, saved, sizeof(saved));
unregister:
    error = syscall_helper_unregister(g.value);
    iface_check(ctx, error == 0 && g.value[0].registered == 0 &&
        sysent[number].sy_call != nc_dynamic_syscall && NC_INTACT(g),
        "native syscall helper unregister did not retire its slot within extent");
    return (call_error != 0 ? call_error : error);
}

/* Real managed page descriptors and a real mapping; never a synthetic vm_page.
 * Keep the initial wire until page_block_free owns the final native release.
 */
static int
nc_page(struct iface_context *ctx)
{
    vm_page_t m;
    lki_ptr pages[1];
    vm_offset_t kva;
    volatile unsigned char *bytes;
    unsigned int count;
    size_t n;

#if __FreeBSD_version >= 1400000
    m = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED | VM_ALLOC_NOWAIT, 1,
        0, ~(vm_paddr_t)0, PAGE_SIZE, 0, VM_MEMATTR_DEFAULT);
#else
    m = vm_page_alloc_contig(NULL, 0, VM_ALLOC_WIRED | VM_ALLOC_NOWAIT |
        VM_ALLOC_NOOBJ | VM_ALLOC_NOBUSY, 1, 0, ~(vm_paddr_t)0,
        PAGE_SIZE, 0, VM_MEMATTR_DEFAULT);
#endif
    if (!iface_check(ctx, m != NULL, "owned native NOWAIT page allocation failed"))
        return (ENOMEM);
    iface_check(ctx, m->object == NULL &&
        ctx->imports->PHYS_TO_VM_PAGE(VM_PAGE_TO_PHYS(m)) == m,
        "owned managed page descriptor failed its physical identity round trip");
#if __FreeBSD_version >= 1400000
    count = VPRC_WIRE_COUNT(m->ref_count);
    vm_page_wire(m);
    iface_check(ctx, count == 1 && vm_page_wired(m) &&
        VPRC_WIRE_COUNT(m->ref_count) == count + 1,
        "native14 page wire accessor did not observe an added owned wire");
    (void)vm_page_unwire_noq(m);
    iface_check(ctx, vm_page_wired(m) && VPRC_WIRE_COUNT(m->ref_count) == count,
        "native14 page unwire did not restore its owned wire count");
#else
    vm_page_lock(m);
    count = m->wire_count;
    vm_page_wire(m);
    iface_check(ctx, count == 1 && m->wire_count == count + 1,
        "native11 page wire_count did not observe an added owned wire");
    (void)vm_page_unwire(m, PQ_NONE);
    iface_check(ctx, m->wire_count == count,
        "native11 page unwire did not restore its owned wire_count");
    vm_page_unlock(m);
#endif
    /* PG_ZERO truth is maintained explicitly: never label nonzero data zero. */
    pmap_zero_page(m);
#if __FreeBSD_version < 1400000
    vm_page_lock(m);
#endif
    m->flags |= PG_ZERO;
    iface_check(ctx, (m->flags & PG_ZERO) != 0,
        "owned native page PG_ZERO field write did not read back");
#if __FreeBSD_version < 1400000
    vm_page_unlock(m);
#endif
    kva = ctx->imports->kva_alloc(PAGE_SIZE);
    if (iface_check(ctx, kva != 0, "owned page KVA reservation failed")) {
        pages[0] = m;
        ctx->imports->pmap_qenter(kva, pages, 1);
        bytes = (volatile unsigned char *)(uintptr_t)kva;
        for (n = 0; n < PAGE_SIZE && bytes[n] == 0; n++)
            ;
        iface_check(ctx, n == PAGE_SIZE,
            "owned native page PG_ZERO does not describe zero physical contents");
#if __FreeBSD_version < 1400000
        vm_page_lock(m);
#endif
        m->flags &= ~PG_ZERO;
#if __FreeBSD_version < 1400000
        vm_page_unlock(m);
#endif
        bytes[0] = 0x73;
        bytes[PAGE_SIZE - 1] = 0x29;
        iface_check(ctx, (m->flags & PG_ZERO) == 0 && bytes[0] == 0x73 &&
            bytes[PAGE_SIZE - 1] == 0x29,
            "owned native page nonzero contents/flags contract changed");
        ctx->imports->pmap_qremove(kva, 1);
        ctx->imports->kva_free(kva, PAGE_SIZE);
    }
    ctx->imports->page_block_free(m, 1);
#if __FreeBSD_version >= 1400000
    nc_detail(ctx, "native14 actual vm_page flags/ref_count accessor; wire_count member absent");
#endif
    return (kva == 0 ? ENOMEM : 0);
}

/* The native VM typedefs cross the actual map/object API together. A sparse
 * object offset above 4GiB detects narrowing without allocating its pages.
 */
static int
nc_vm_child(struct iface_context *ctx)
{
    struct vmspace *vm;
    vm_map_t map;
    vm_object_t object;
    vm_map_entry_t entry;
    vm_offset_t start, end;
    vm_ooffset_t offset;
    vm_prot_t protection;
    int error;
    bool found;

    vm = curproc->p_vmspace;
    if (!iface_check(ctx, ctx->td == curthread && vm != NULL &&
        vm != proc0.p_vmspace && vm->vm_refcnt == 1,
        "native VM type fixture does not own its child vmspace"))
        return (EINVAL);
    map = &vm->vm_map;
    start = round_page(vm_map_min(map)) + 0x200000;
    end = start + PAGE_SIZE;
    if (!iface_check(ctx, end > start && end < vm_map_max(map),
        "native VM type fixture address does not fit its private map"))
        return (EINVAL);
    offset = (vm_ooffset_t)0x100000000ULL + 3 * PAGE_SIZE;
    protection = VM_PROT_READ;
    object = vm_object_allocate(OBJT_DEFAULT, atop(offset) + 1);
    if (!iface_check(ctx, object != NULL, "native sparse VM object allocation failed"))
        return (ENOMEM);
    /* Successful insert consumes this reference; keep one to inspect after
     * removal, then release it explicitly. Failure consumes neither. */
    vm_object_reference(object);
    ctx->imports->vm_map_lock_(map, __FILE__, __LINE__);
    error = ctx->imports->vm_map_insert(map, object, offset, start, end,
        protection, VM_PROT_READ | VM_PROT_WRITE, 0);
    if (error == KERN_SUCCESS) {
        found = vm_map_lookup_entry(map, start, &entry);
        iface_check(ctx, found && entry->object.vm_object == object &&
            entry->offset == offset && entry->start == start &&
            entry->end == end && entry->protection == protection &&
            entry->max_protection == (VM_PROT_READ | VM_PROT_WRITE),
            "native VM type map/object/64-bit offset/protection round trip differs");
    }
    ctx->imports->vm_map_unlock_(map, __FILE__, __LINE__);
    iface_check(ctx, error == KERN_SUCCESS,
        "native object-backed typed map insertion failed");
    if (error == KERN_SUCCESS) {
#if __FreeBSD_version >= 1400000
        error = vm_map_protect(map, start, end, VM_PROT_READ | VM_PROT_WRITE,
            VM_PROT_READ | VM_PROT_WRITE, VM_MAP_PROTECT_SET_PROT);
#else
        error = vm_map_protect(map, start, end, VM_PROT_READ | VM_PROT_WRITE,
            FALSE);
#endif
        iface_check(ctx, error == KERN_SUCCESS,
            "native typed mapping protection transition failed");
        ctx->imports->vm_map_lock_(map, __FILE__, __LINE__);
        found = vm_map_lookup_entry(map, start, &entry);
        iface_check(ctx, found && entry->protection ==
            (VM_PROT_READ | VM_PROT_WRITE) &&
            entry->max_protection == (VM_PROT_READ | VM_PROT_WRITE) &&
            entry->offset == offset,
            "native typed protection transition lost protection or wide offset");
        ctx->imports->vm_map_unlock_(map, __FILE__, __LINE__);
        error = ctx->imports->vm_map_remove(map, start, end);
        iface_check(ctx, error == KERN_SUCCESS,
            "native typed mapping removal failed");
        ctx->imports->vm_map_lock_(map, __FILE__, __LINE__);
        found = vm_map_lookup_entry(map, start, &entry);
        iface_check(ctx, !found, "native typed mapping survived removal");
        ctx->imports->vm_map_unlock_(map, __FILE__, __LINE__);
    } else {
        vm_object_deallocate(object);
    }
    vm_object_deallocate(object);
    return (error == KERN_SUCCESS ? 0 : EINVAL);
}

/* The thread fields the loader's native_thread_unwind_safe() thunk reads (inline.struct.thread.td_critnest / td_pinned / td_intr_nesting_level / td_md):
 * each must move exactly as the thunk assumes, and the thunk must follow it. */
static int
nc_thread_state(struct iface_context *ctx)
{
    struct thread *td = curthread;
    u_int crit = td->td_critnest, spin = td->td_md.md_spinlock_count;
    int pinned = td->td_pinned;

    iface_check(ctx, td->td_intr_nesting_level == 0, "ioctl-context thread reports interrupt nesting");
    sched_pin();
    iface_check(ctx, td->td_pinned == pinned + 1, "sched_pin does not move td_pinned by one");
    sched_unpin();
    iface_check(ctx, td->td_pinned == pinned, "sched_unpin does not restore td_pinned");
    critical_enter();
    iface_check(ctx, td->td_critnest == crit + 1, "critical_enter does not move td_critnest by one");
    critical_exit();
    iface_check(ctx, td->td_critnest == crit, "critical_exit does not restore td_critnest");
    spinlock_enter();
    iface_check(ctx, td->td_md.md_spinlock_count == spin + 1 && td->td_critnest > crit,
        "spinlock_enter does not move md_spinlock_count by one inside a critical section");
    spinlock_exit();
    iface_check(ctx, td->td_md.md_spinlock_count == spin && td->td_critnest == crit,
        "spinlock_exit does not restore md_spinlock_count and td_critnest");
    if (crit == 0 && spin == 0 && pinned == 0)
        iface_check(ctx, ctx->imports->thread_unwind_safe != NULL && ctx->imports->thread_unwind_safe() == 1,
            "thread_unwind_safe reports an ordinary thread unsafe");
    return (0);
}

/* The FreeBSD side of the loader's ldt_set thunk (inline.struct.i386_ldt_args.*, loader.amd64_set_ldt, kimports.ldt_set): the thunk must write exactly the
 * descriptors it was given into the calling thread's process LDT (allocating it), leave neighbours alone, pass a null entry as null, and refuse what FreeBSD
 * refuses (DPL 0, an index beyond max_ldt_segment, an empty range).  Runs in an owned isolation child so the LDT dies with it. */
static int
nc_ldt(struct iface_context *ctx)
{
    struct thread *td = curthread;
    struct proc_ldt *pldt;
    volatile uint64_t *tab;
    lkl_u64 d[3] = { 0x00cff3000000ffffULL, 0, 0x00cffb000000ffffULL };
    lkl_u64 kernel_dpl0 = 0x00cf93000000ffffULL;

    if (!iface_check(ctx, td == ctx->td && td->td_proc != &proc0, "native LDT fixture is not an owned isolation child"))
        return (EINVAL);
    iface_check(ctx, offsetof(struct i386_ldt_args, start) == 0 && offsetof(struct i386_ldt_args, descs) == 4 &&
        offsetof(struct i386_ldt_args, num) == 12 && sizeof(struct i386_ldt_args) == 16,
        "struct i386_ldt_args layout is not the amd64 {u_int start; descs __packed; u_int num} the thunk fills");
    if (!iface_check(ctx, ctx->imports->ldt_set != NULL, "ldt_set import is unbound"))
        return (0);
    iface_check(ctx, td->td_proc->p_md.md_ldt == NULL, "the isolation child already has an LDT");
    iface_check(ctx, ctx->imports->ldt_set(td, 20, 3, d) == 0, "ldt_set refused three valid descriptors");
    pldt = td->td_proc->p_md.md_ldt;
    if (iface_check(ctx, pldt != NULL, "ldt_set did not allocate the process LDT")) {
        tab = (volatile uint64_t *)pldt->ldt_base;
        iface_check(ctx, tab[20] == d[0] && tab[21] == 0 && tab[22] == d[2], "ldt_set did not store exactly the given descriptors");
        iface_check(ctx, tab[19] == 0 && tab[23] == 0, "ldt_set wrote outside the requested range");
        d[0] = d[2];
        iface_check(ctx, ctx->imports->ldt_set(td, 20, 1, d) == 0 && tab[20] == d[2] && tab[22] == d[2], "a one-entry overwrite changed a neighbour or failed");
    }
    iface_check(ctx, ctx->imports->ldt_set(td, 5000, 1, d) == EINVAL, "an index beyond max_ldt_segment was not refused");
    iface_check(ctx, ctx->imports->ldt_set(td, 0, 0, d) == EINVAL, "an empty range was not refused");
    iface_check(ctx, ctx->imports->ldt_set(td, 30, 1, &kernel_dpl0) == EACCES, "a DPL 0 descriptor was not refused by FreeBSD");
    return (0);
}

int
iface_run_native_coverage(const char *id, struct iface_context *ctx)
{
    iface_isolation_child_fn fn;
    bool child;

    child = false;
    if (strcmp(id, "inline.sizeof.cap_rights") == 0)
        fn = nc_rights;
    else if (strcmp(id, "inline.sizeof.moduledata") == 0 ||
        strcmp(id, "loader.module_register_init") == 0)
        fn = nc_module;
    else if (strcmp(id, "inline.sizeof.syscall_helper_data") == 0 ||
        strcmp(id, "loader.syscall_helper_register") == 0 ||
        strcmp(id, "loader.syscall_helper_unregister") == 0 ||
        strcmp(id, "loader.SYSCALL_INIT_LAST") == 0)
        fn = nc_syscall_helper;
    else if (strcmp(id, "inline.struct.proc.p_children") == 0 ||
        strcmp(id, "inline.struct.proc.p_list") == 0 ||
        strcmp(id, "inline.struct.proc.p_pptr") == 0 ||
        strcmp(id, "inline.struct.proc.p_sibling") == 0 ||
        strcmp(id, "inline.struct.thread.td_realucred") == 0 ||
        strcmp(id, "inline.struct.thread.td_uretoff") == 0) {
        fn = nc_process_child;
        child = true;
    } else if (strcmp(id, "inline.struct.vm_page.flags") == 0 ||
        strcmp(id, "inline.struct.vm_page.wire_count") == 0 ||
        strcmp(id, "loader.vm_page_wired") == 0)
        fn = nc_page;
    else if (strcmp(id, "inline.struct.thread.td_critnest") == 0 ||
        strcmp(id, "inline.struct.thread.td_pinned") == 0 ||
        strcmp(id, "inline.struct.thread.td_intr_nesting_level") == 0 ||
        strcmp(id, "inline.struct.thread.td_md") == 0)
        fn = nc_thread_state;
    else if (strcmp(id, "inline.sizeof.i386_ldt_args") == 0 ||
        strcmp(id, "inline.struct.i386_ldt_args.start") == 0 ||
        strcmp(id, "inline.struct.i386_ldt_args.descs") == 0 ||
        strcmp(id, "inline.struct.i386_ldt_args.num") == 0 ||
        strcmp(id, "loader.amd64_set_ldt") == 0) {
        fn = nc_ldt;
        child = true;
    } else if (strcmp(id, "loader.__size_t") == 0 ||
        strcmp(id, "loader.__uintptr_t") == 0 ||
        strcmp(id, "loader.uintptr_t") == 0)
        fn = nc_scalar;
    else if (strcmp(id, "loader._fnoop") == 0)
        fn = nc_fdrop;
    else if (strcmp(id, "loader.malloc_exec") == 0)
        fn = nc_exec;
    else if (strcmp(id, "loader.malloc_init") == 0 ||
        strcmp(id, "loader.malloc_uninit") == 0)
        fn = nc_malloc_lifetime;
    else if (strcmp(id, "loader.sysctl_handle_int") == 0)
        fn = nc_sysctl;
    else if (strcmp(id, "loader.sysinit_tslog_shim") == 0)
        fn = nc_sysinit_observe;
    else if (strcmp(id, "loader.vm_map_t") == 0 ||
        strcmp(id, "loader.vm_object_t") == 0 ||
        strcmp(id, "loader.vm_offset_t") == 0 ||
        strcmp(id, "loader.vm_ooffset_t") == 0 ||
        strcmp(id, "loader.vm_prot_t") == 0) {
        fn = nc_vm_child;
        child = true;
    } else
        return (ENOENT);
    if (child)
        return (iface_isolation_run_child(ctx, fn));
    return (iface_isolation_run_owned(ctx, fn));
}
