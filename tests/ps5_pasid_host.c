/*
 * ps5_pasid_host.c - host test of core/target/ps5/ps5_pasid.c against a scripted model of Sony's PASID table (docs/ps5_p3/endpoint_readiness.md 5.1, core/target/ps5/ps5_pasid.h).
 * The model is three bitmap words behind the allocator-state global, a vmspace buffer with the pmap PASID field at its real offset, and an unbind that records every call.  The checks: the free
 * count is the table's (and -1 whenever the table cannot be read), a drop takes the field exactly once (also when four threads race for it) and unbinds exactly that PASID, a vmspace without a
 * PASID never reaches the unbind, and nothing is touched when the adapter is not bound.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps5_pasid.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void bind_golden_table(const char *path)
{
    unsigned char *data;
    long n;
    FILE *file = fopen(path, "rb");

    if (!file || fseek(file, 0, SEEK_END) != 0 || (n = ftell(file)) <= 0 || fseek(file, 0, SEEK_SET) != 0 ||
        (data = malloc((size_t)n)) == NULL || fread(data, 1, (size_t)n, file) != (size_t)n ||
        ps5_fw_bind(data, (ps5_u64)n) != 0) {
        fprintf(stderr, "failed to bind golden firmware table: %s\n", path);
        exit(2);
    }
    free(data);
    fclose(file);
}

/* ---- the model ---- */
#define STATE_BYTES 0x80000
static unsigned char *state;                                    /* the allocator state: bitmap words at +PS5_PASID_BITMAP_OFF */
static unsigned long long state_global;                         /* the global that holds the pointer to it */
static unsigned long long text_base;                            /* chosen so that text_base + PS5_PASID_STATE_GLOBAL == &state_global */
static unsigned unbind_log[64];
static int unbind_n;
static void model_unbind(unsigned pasid)
{
    if (unbind_n < 64)
        unbind_log[unbind_n] = pasid;
    unbind_n++;
}
static unsigned long long *bitmap(void) { return (unsigned long long *)(state + PS5_PASID_BITMAP_OFF); }

#define VM_BYTES 0x1000
static unsigned char *new_vm(unsigned pasid)
{
    unsigned char *vm = calloc(1, VM_BYTES);

    *(unsigned *)(vm + PS5_PASID_VM_PMAP + PS5_PASID_PMAP_FIELD) = pasid;
    return vm;
}
static unsigned field_of(unsigned char *vm) { return *(unsigned *)(vm + PS5_PASID_VM_PMAP + PS5_PASID_PMAP_FIELD); }

struct race { unsigned char *vm; unsigned got; };
static void *race_main(void *p)
{
    struct race *r = p;

    r->got = lkl_target_vmspace_pasid_drop(r->vm);
    return NULL;
}

int main(int argc, char **argv)
{
    unsigned char *vm;
    pthread_t th[4];
    struct race rc[4];
    unsigned long long words;
    int i, n;

    if (argc < 2) {
        fprintf(stderr, "usage: %s golden.bin\n", argv[0]);
        return 2;
    }
    bind_golden_table(argv[1]);
    words = PS5_PASID_WORDS;
    CHECK(PS5_PASID_PMAP_FIELD == 0x27c && PS5_PASID_VM_PMAP == 0x2e8 && words == 3);       /* 10.60: the field is vm + 0x564, the table three words */
    CHECK(PS5_PASID_BITMAP_OFF + words * 8 < STATE_BYTES);
    state = calloc(1, STATE_BYTES);
    state_global = (unsigned long long)(unsigned long)state;
    text_base = (unsigned long long)(unsigned long)&state_global - PS5_PASID_STATE_GLOBAL;

    /* not bound: nothing is read, nothing is called */
    CHECK(lkl_target_pasid_free() == -1);
    vm = new_vm(5);
    CHECK(lkl_target_vmspace_pasid_drop(vm) == 0 && field_of(vm) == 5 && unbind_n == 0);
    CHECK(lkl_target_vmspace_pasid_drop(NULL) == 0);

    /* ps5_pasid_bind(): the state is read at text + the registry's offset, the unbind entry is text + the registry's offset (0x5201f0 on 10.60) */
    CHECK(ps5_fw(PS5_FW_PS5_FUNC_PASID_UNBIND) == 0x5201f0);
    {
        struct ps5_bases b = { .text = text_base, .data = 0 };

        ps5_pasid_bind(&b);
        CHECK(lkl_target_pasid_free() == (int)(words * 64));
    }
    {
        struct ps5_bases b = { .text = (unsigned long long)(unsigned long)model_unbind - ps5_fw(PS5_FW_PS5_FUNC_PASID_UNBIND), .data = 0 };

        ps5_pasid_bind(&b);
    }
    CHECK(lkl_target_vmspace_pasid_drop(vm) == 5 && field_of(vm) == 0 && unbind_n == 1 && unbind_log[0] == 5);
    free(vm);
    unbind_n = 0;
    {
        struct ps5_pasid_raw raw = { .text = text_base, .unbind = model_unbind };

        ps5_pasid_bind_raw(&raw);
    }
    CHECK(lkl_target_vmspace_pasid_drop(NULL) == 0);                       /* bound: still no touch of a missing vmspace */
    /* the free count is the table's */
    CHECK(lkl_target_pasid_free() == (int)(words * 64));
    bitmap()[0] = 1;
    CHECK(lkl_target_pasid_free() == (int)(words * 64) - 1);
    bitmap()[0] = ~0ull; bitmap()[1] = 0x00ff00ff00ff00ffull;
    CHECK(lkl_target_pasid_free() == (int)(words * 64) - 64 - 32);
    bitmap()[2] = ~0ull;
    CHECK(lkl_target_pasid_free() == 32);
    bitmap()[1] = ~0ull;
    CHECK(lkl_target_pasid_free() == 0);
    bitmap()[3] = ~0ull;                                                    /* a word past the table is not the table's */
    CHECK(lkl_target_pasid_free() == 0);
    memset(state, 0, STATE_BYTES);
    state_global = 0;                                                       /* the state pointer is not there (yet): unknown, never a read through it */
    CHECK(lkl_target_pasid_free() == -1);
    state_global = (unsigned long long)(unsigned long)state + 4;            /* not aligned: not a kernel pointer */
    CHECK(lkl_target_pasid_free() == -1);
    state_global = (unsigned long long)(unsigned long)state;
    CHECK(lkl_target_pasid_free() == (int)(words * 64));

    /* a drop takes the field and unbinds exactly that PASID, once */
    vm = new_vm(0);
    CHECK(lkl_target_vmspace_pasid_drop(vm) == 0 && unbind_n == 0);        /* no PASID: Sony's "none": no unbind (it would free a bit another vmspace owns) */
    *(unsigned *)(vm + PS5_PASID_VM_PMAP + PS5_PASID_PMAP_FIELD) = 5;
    CHECK(lkl_target_vmspace_pasid_drop(vm) == 5);
    CHECK(field_of(vm) == 0 && unbind_n == 1 && unbind_log[0] == 5);
    CHECK(lkl_target_vmspace_pasid_drop(vm) == 0 && unbind_n == 1);        /* pmap_release now finds 0 too: never a second unbind */
    free(vm);
    vm = new_vm(0xffffffffu);
    CHECK(lkl_target_vmspace_pasid_drop(vm) == 0xffffffffu && unbind_n == 2 && unbind_log[1] == 0xffffffffu);
    free(vm);

    /* four threads race for one PASID: exactly one gets it */
    for (n = 0; n < 200; n++) {
        int winners = 0;

        unbind_n = 0;
        vm = new_vm(7);
        for (i = 0; i < 4; i++) {
            rc[i].vm = vm; rc[i].got = 99;
            pthread_create(&th[i], NULL, race_main, &rc[i]);
        }
        for (i = 0; i < 4; i++) {
            pthread_join(th[i], NULL);
            winners += rc[i].got == 7;
            CHECK(rc[i].got == 7 || rc[i].got == 0);
        }
        CHECK(winners == 1 && unbind_n == 1 && unbind_log[0] == 7 && field_of(vm) == 0);
        free(vm);
    }
    free(state);
    printf("ps5_pasid_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
