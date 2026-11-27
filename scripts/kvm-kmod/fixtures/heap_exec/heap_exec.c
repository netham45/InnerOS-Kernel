#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/malloc.h>
#include <sys/errno.h>

#ifndef LKL_CORE_TEST
#define LKL_CORE_TEST 0
#endif
#if !LKL_CORE_TEST
#error "Kernel heap execution probe requires explicit LKL_CORE_TEST=1; VM only"
#endif
#ifndef HEAP_EXEC_SIZE
#define HEAP_EXEC_SIZE 16
#endif
#ifndef HEAP_USE_EXEC_API
#define HEAP_USE_EXEC_API 0
#endif

static int
heap_exec_event(module_t module, int event, void *argument)
{
    unsigned char *stub;

    (void)module;
    (void)argument;
    if (event == MOD_UNLOAD)
        return (0);
    if (event != MOD_LOAD)
        return (EOPNOTSUPP);
#if __FreeBSD_version >= 1400000
#if HEAP_USE_EXEC_API
    stub = malloc_exec(HEAP_EXEC_SIZE, M_TEMP, M_WAITOK | M_ZERO);
#else
    stub = malloc(HEAP_EXEC_SIZE, M_TEMP, M_WAITOK | M_ZERO | M_EXEC);
#endif
#else
    stub = malloc(HEAP_EXEC_SIZE, M_TEMP, M_WAITOK | M_ZERO);
#endif
    printf("klkl_heap_exec: bytes=%zu exec_api=%d address=%p calling ret\n",
        (size_t)HEAP_EXEC_SIZE, HEAP_USE_EXEC_API, stub);
    stub[0] = 0xc3; /* amd64 ret: no state changes other than returning. */
    ((void (*)(void))(uintptr_t)stub)();
    printf("klkl_heap_exec: bytes=%zu exec_api=%d ret returned normally\n",
        (size_t)HEAP_EXEC_SIZE, HEAP_USE_EXEC_API);
    free(stub, M_TEMP);
    return (0);
}

static moduledata_t heap_exec_module = {
    "klkl_heap_exec", heap_exec_event, NULL
};
DECLARE_MODULE(klkl_heap_exec, heap_exec_module, SI_SUB_DRIVERS, SI_ORDER_MIDDLE);
MODULE_VERSION(klkl_heap_exec, 1);
