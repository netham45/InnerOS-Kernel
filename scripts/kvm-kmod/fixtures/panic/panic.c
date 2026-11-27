#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/errno.h>

#ifndef LKL_CORE_TEST
#define LKL_CORE_TEST 0
#endif
#if !LKL_CORE_TEST
#error "Panic fixture requires explicit LKL_CORE_TEST=1; disposable VM only"
#endif

static int
panic_event(module_t module, int event, void *argument)
{
    (void)module;
    (void)argument;
    if (event == MOD_LOAD)
        panic("klkl harness deliberate panic fixture");
    return (EOPNOTSUPP);
}

static moduledata_t panic_module = {
    "klkl_panic", panic_event, NULL
};
DECLARE_MODULE(klkl_panic, panic_module, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
MODULE_VERSION(klkl_panic, 1);
