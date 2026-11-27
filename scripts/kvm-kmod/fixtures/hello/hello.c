#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/errno.h>

static int
hello_event(module_t module, int event, void *argument)
{
    (void)module;
    (void)argument;
    switch (event) {
    case MOD_LOAD:
    case MOD_UNLOAD:
        return (0);
    default:
        return (EOPNOTSUPP);
    }
}

static moduledata_t hello_module = {
    "klkl_hello", hello_event, NULL
};
DECLARE_MODULE(klkl_hello, hello_module, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
MODULE_VERSION(klkl_hello, 1);
