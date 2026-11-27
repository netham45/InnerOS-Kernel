/* Native scalar types and callback declarations use their actual compiler
 * and loader contracts. False lexical joins are reconciled in inventory
 * evidence, never retained as invented runtime symbol cases. */
#include "iface_internal.h"
#include <sys/capsicum.h>
#include <sys/kernel.h>
#include <sys/time.h>
#include <sys/module.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/pmap.h>
#include "../lkl_loader/lkl_compat110.h"

struct declaration_callback {
    unsigned int calls;
    unsigned int value;
};

static void
declaration_ninit(void *arg)
{
    struct declaration_callback *state = arg;
    state->calls++;
    state->value ^= 0x15;
}

struct declaration_const_callback {
    const unsigned int *input;
    unsigned int *output;
};

static void
declaration_cinit(const void *arg)
{
    const struct declaration_const_callback *state = arg;
    *state->output = *state->input;
}

static struct declaration_callback native_ninit_state;
static const unsigned int native_constant = 0x5a;
static unsigned int native_const_observed;
static const struct declaration_const_callback native_cinit_state = {
    &native_constant, &native_const_observed
};
static module_t native_module;
static unsigned int native_module_loads;

SYSINIT(iface_decl_ninit, SI_SUB_DRIVERS, SI_ORDER_FIRST,
    declaration_ninit, &native_ninit_state);
C_SYSINIT(iface_decl_cinit, SI_SUB_DRIVERS, SI_ORDER_FIRST,
    declaration_cinit, &native_cinit_state);

void
iface_declarations_note_module(void *module, int event)
{
    if (event == MOD_LOAD) {
        native_module = (module_t)module;
        native_module_loads++;
    }
}

static int
declaration_modevent(module_t module, int event, void *arg)
{
    struct declaration_callback *state = arg;
    if (module != NULL)
        return (EINVAL);
    state->calls++;
    state->value = event;
    return (event == MOD_LOAD ? 0 : EOPNOTSUPP);
}

/* The stock-11.0 compatibility shim uses __inline and sbintime_t to
 * transform live kernel time, not a compile-only synthetic scalar. */
static __inline sbintime_t
declaration_inline_uptime(const struct timespec *ts)
{
    return ((sbintime_t)ts->tv_sec * SBT_1S + nstosbt(ts->tv_nsec));
}

int
iface_run_declaration(const char *id, struct iface_context *ctx)
{
    cap_rights_t rights;
    struct declaration_callback state;
    sysinit_nfunc_t ninit;
    sysinit_cfunc_t cinit;
    moduledata_t data;
    const unsigned int constant = 0x5a;
    unsigned int observed = 0;
    const struct declaration_const_callback arguments = { &constant, &observed };
    if (strncmp(id, "loader.", 7) != 0)
        return (ENOENT);
    id += 7;
    if (strcmp(id, "cap_rights_t") == 0) {
        bzero(&rights, sizeof(rights));
        (void)ctx->imports->cap_rights_init_(0, &rights, 0ULL);
        iface_check(ctx, sizeof(rights) == sizeof(uint64_t) * 2 &&
            cap_rights_is_valid(&rights),
            "native capability type/init representation mismatch");
        return (0);
    }
    if (strcmp(id, "module_t") == 0 || strcmp(id, "moduledata_t") == 0) {
        bzero(&state, sizeof(state));
        data.name = "iface declaration";
        data.evhand = declaration_modevent;
        data.priv = &state;
        iface_check(ctx, native_module != NULL && native_module_loads == 1 &&
            module_getid(native_module) > 0 &&
            strcmp(module_getname(native_module), "lkl_ifacetest") == 0,
            "native loader did not dispatch this module's real moduledata event");
        iface_check(ctx, sizeof(module_t) == sizeof(void *) &&
            data.evhand(NULL, MOD_LOAD, data.priv) == 0 &&
            state.calls == 1 && state.value == MOD_LOAD,
            "native module event callback/opaque-handle ABI mismatch");
        iface_check(ctx, data.evhand(NULL, MOD_UNLOAD, data.priv) == EOPNOTSUPP &&
            state.calls == 2 && state.value == MOD_UNLOAD,
            "native module callback error return ABI mismatch");
        return (0);
    }
    if (strcmp(id, "sysinit_cfunc_t") == 0 ||
        strcmp(id, "sysinit_nfunc_t") == 0) {
        bzero(&state, sizeof(state));
        ninit = declaration_ninit;
        cinit = declaration_cinit;
        ninit(&state);
        cinit(&arguments);
        iface_check(ctx, state.calls == 1 && state.value == 0x15 &&
            constant == 0x5a && observed == constant,
            "native init callback/const/void ABI mismatch");
        iface_check(ctx, native_ninit_state.calls == 1 &&
            native_ninit_state.value == 0x15 && native_const_observed == 0x5a,
            "native SYSINIT/C_SYSINIT callbacks did not execute their typed payloads");
        return (0);
    }
    if (strcmp(id, "__inline") == 0 ||
        strcmp(id, "int64_t") == 0 ||
        strcmp(id, "uint64_t") == 0 ||
        strcmp(id, "sbintime_t") == 0) {
        struct timespec before, after;
        int64_t first_ns, last_ns;
        sbintime_t first_sbt, last_sbt;

        ctx->imports->nanouptime(&before);
        ctx->imports->nanouptime(&after);
        first_ns = (int64_t)before.tv_sec * 1000000000LL + before.tv_nsec;
        last_ns = (int64_t)after.tv_sec * 1000000000LL + after.tv_nsec;
        first_sbt = declaration_inline_uptime(&before);
        last_sbt = declaration_inline_uptime(&after);
        if (!iface_check(ctx, before.tv_nsec >= 0 &&
            before.tv_nsec < 1000000000L && after.tv_nsec >= 0 &&
            after.tv_nsec < 1000000000L && first_ns > 0 &&
            first_ns <= last_ns && first_sbt > 0 &&
            first_sbt <= last_sbt,
            "live nanouptime did not yield ordered native scalar witnesses"))
            return (0);
        if (strcmp(id, "__inline") == 0)
            iface_check(ctx, sizeof(first_sbt) == 8 &&
                first_sbt / SBT_1S == before.tv_sec &&
                last_sbt / SBT_1S == after.tv_sec,
                "native __inline time adapter changed the live seconds");
        else if (strcmp(id, "int64_t") == 0)
            iface_check(ctx, sizeof(int64_t) == 8 &&
                (int64_t)-1 < 0 && first_ns / 1000000000LL ==
                before.tv_sec && last_ns >= first_ns,
                "native signed 64-bit time lost seconds or signedness");
        else if (strcmp(id, "uint64_t") == 0)
            iface_check(ctx, sizeof(uint64_t) == 8 &&
                (uint64_t)first_ns / 1000000000ULL ==
                (uint64_t)before.tv_sec &&
                (uint64_t)last_ns >= (uint64_t)first_ns &&
                (uint64_t)-1 > (uint64_t)last_ns,
                "native unsigned 64-bit time lost seconds or width");
        else
            iface_check(ctx, sizeof(sbintime_t) == 8 &&
                first_sbt >= (sbintime_t)before.tv_sec * SBT_1S &&
                first_sbt - (sbintime_t)before.tv_sec * SBT_1S < SBT_1S &&
                sbttons(nstosbt(before.tv_nsec)) <= before.tv_nsec &&
                before.tv_nsec - sbttons(nstosbt(before.tv_nsec)) <= 1,
                "native sbintime_t conversion lost live fractional time");
        return (0);
    }
#define SCALAR(NAME, TYPE, WIDTH, SIGNED) \
    if (strcmp(id, NAME) == 0) { \
        volatile TYPE value = (TYPE)(ctx->td->td_tid & 0x7f); \
        volatile TYPE negative = (TYPE)-1; \
        iface_check(ctx, sizeof(TYPE) == (WIDTH) && \
            (uintmax_t)value == (uintmax_t)(ctx->td->td_tid & 0x7f), \
            "native scalar width/value round trip mismatch"); \
        iface_check(ctx, ((negative / (TYPE)2) == 0) == (SIGNED), \
            "native scalar signedness mismatch"); \
        return (0); \
    }
    SCALAR("off_t", off_t, 8, 1)
    SCALAR("register_t", register_t, sizeof(void *), 1)
    SCALAR("size_t", size_t, sizeof(void *), 0)
    SCALAR("ssize_t", ssize_t, sizeof(void *), 1)
    SCALAR("u_char", u_char, 1, 0)
    SCALAR("u_int", u_int, 4, 0)
    SCALAR("u_long", u_long, sizeof(void *), 0)
    SCALAR("vm_memattr_t", vm_memattr_t, 1, 1)
    SCALAR("vm_paddr_t", vm_paddr_t, 8, 0)
#undef SCALAR
    if (strcmp(id, "vm_page_t") == 0) {
        vm_page_t page = (ctx->imports->PHYS_TO_VM_PAGE)(
            pmap_kextract((vm_offset_t)ctx->td));
        iface_check(ctx, sizeof(page) == sizeof(void *) && page != NULL,
            "native vm_page_t does not represent the current thread's managed page");
        return (0);
    }
    return (ENOENT);
}
