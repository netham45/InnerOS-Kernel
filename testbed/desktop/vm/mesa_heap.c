/* Mesa's C allocations are the compositor's process heap, as on the console (ps5_wayland's deps/mesa/ps5_alloc_dso_wrap.c): pieces.sh links this into Mesa's libraries with
 * --wrap. C++'s `new` stays FreeBSD's: LLVM frees what Mesa made with it. In a program without that heap everything is FreeBSD's. */
#include <malloc_np.h>
#include <stdlib.h>

#define HEAP(type, name, declared, passed) \
    extern type ps5wl_##name declared __attribute__((weak)); extern type __real_##name declared; \
    type __wrap_##name declared; type __wrap_##name declared { return ps5wl_##name ? ps5wl_##name passed : __real_##name passed; }
HEAP(void *, malloc, (size_t size), (size))
HEAP(void *, calloc, (size_t count, size_t size), (count, size))
HEAP(void *, realloc, (void *old, size_t size), (old, size))
HEAP(int, posix_memalign, (void **out, size_t alignment, size_t size), (out, alignment, size))
HEAP(void *, aligned_alloc, (size_t alignment, size_t size), (alignment, size))
HEAP(size_t, malloc_usable_size, (void *block), (block))
/* llvmpipe's: FreeBSD's would hand a block of that heap to its own realloc */
void *__wrap_reallocarray(void *, size_t, size_t);
void *__wrap_reallocarray(void *old, size_t count, size_t size)
{
    size_t bytes;
    return __builtin_mul_overflow(count, size, &bytes) ? NULL : __wrap_realloc(old, bytes);
}
extern void ps5wl_free(void *) __attribute__((weak));
void __real_free(void *);
void __wrap_free(void *);
void __wrap_free(void *block) { if (ps5wl_free) ps5wl_free(block); else __real_free(block); }
