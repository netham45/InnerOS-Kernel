/* Native loader regression: malformed images must never enter the blob. */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/linker.h>
#include <sys/module.h>
#include <sys/sysctl.h>
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "lkl_core_abi.h"

static void
require(int ok, const char *what)
{
    if (!ok)
        errx(1, "%s (errno %d)", what, errno);
}

static void
absent(void)
{
    int number;
    size_t n = sizeof(number);

    errno = 0;
    require(modfind("lkl_loader") == -1 && errno == ENOENT,
        "module remains absent");
    errno = 0;
    require(kldfind("lkl_loader.ko") == -1 && errno == ENOENT,
        "linker file remains absent");
    errno = 0;
    require(sysctlbyname("kern.lkl_loader.bootstrap", &number, &n, NULL, 0) == -1 &&
        errno == ENOENT, "bootstrap remains absent");
}

static void
write_image(FILE *source, const struct lkl_blob_header *header, size_t length)
{
    unsigned char buffer[16384];
    FILE *out;
    size_t n = length < sizeof(*header) ? length : sizeof(*header);

    out = fopen("/boot/modules/lkl-core.bin", "wb");
    if (out == NULL)
        err(1, "open test image");
    require(fwrite(header, 1, n, out) == n, "write test header");
    length -= n;
    require(fseeko(source, sizeof(*header), SEEK_SET) == 0, "seek source image");
    while (length != 0) {
        n = length < sizeof(buffer) ? length : sizeof(buffer);
        require(fread(buffer, 1, n, source) == n, "read source image");
        require(fwrite(buffer, 1, n, out) == n, "write test image");
        length -= n;
    }
    require(fclose(out) == 0, "close test image");
}

int
main(int argc, char **argv)
{
    struct lkl_blob_header original, bad;
    FILE *source;
    off_t file_size;
    size_t length, n;
    int id, load_errno, number;

    require(argc == 4, "usage: reject-load SOURCE MODULE CASE");
    source = fopen(argv[1], "rb");
    if (source == NULL)
        err(1, "open source image");
    require(fread(&original, 1, sizeof(original), source) == sizeof(original),
        "read source header");
    require(fseeko(source, 0, SEEK_END) == 0, "seek source end");
    file_size = ftello(source);
    require(file_size > (off_t)sizeof(original), "source image length");
    require(original.image_size == (lkl_u64)file_size, "source header length");
    bad = original;
    length = file_size;
    if (strcmp(argv[3], "old-protocol") == 0) {
        require(bad.kabi_version != 0, "source ABI version");
        bad.kabi_version--;
    } else if (strcmp(argv[3], "empty") == 0) {
        length = 0;
    } else if (strcmp(argv[3], "short-header") == 0) {
        length = sizeof(bad) - 1;
    } else if (strcmp(argv[3], "truncated") == 0) {
        length--;
    } else if (strcmp(argv[3], "bad-entry") == 0) {
        bad.kctl_entry_off = original.image_size;
    } else {
        errx(1, "unknown rejection case: %s", argv[3]);
    }
    absent();
    write_image(source, &bad, length);
    errno = 0;
    id = kldload(argv[2]);
    load_errno = errno;
    if (id >= 0) {
        (void)kldunload(id);
        errx(1, "malformed image was accepted: %s", argv[3]);
    }
    /* FreeBSD translates a failing MOD_LOAD into ENOEXEC for kldload(2). */
    require(load_errno == ENOEXEC, "kldload rejects malformed image");
    absent();
    write_image(source, &original, file_size);
    id = kldload(argv[2]);
    require(id >= 0, "load restored valid image");
    n = sizeof(number);
    require(sysctlbyname("kern.lkl_loader.bootstrap", &number, &n, NULL, 0) == 0,
        "discover restored bootstrap");
    require(syscall(number, 3) == LKL_STATE_NONE, "restored image state is NONE");
    require(kldunload(id) == 0, "unload restored image");
    absent();
    printf("{\"case\":\"%s\",\"kldload_errno\":%d,"
        "\"expected_module_load_errno\":%d,\"module_absent\":true,"
        "\"state_unchanged\":true,\"restored_state\":%u}\n",
        argv[3], load_errno, EINVAL, (unsigned)LKL_STATE_NONE);
    require(fclose(source) == 0, "close source image");
    return 0;
}
