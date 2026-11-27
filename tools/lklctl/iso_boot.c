/* Read the boot entry and initramfs from an unmodified ISO9660/Joliet image.
 * El Torito boots a different kernel in firmware; here its config selects only
 * the command line and initramfs. Linux itself runs inside the resident core. */
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "iso_boot.h"

#define SECTOR 2048u
#define TARGET_SIZE (8ULL << 30)
#define CFG_LIMIT (128u << 10)
#define INITRD_LIMIT (512u << 20)

struct iso_file { uint64_t offset; uint32_t size; unsigned directory; };
struct iso_reader { int fd; uint64_t size; struct iso_file root; int joliet; };
struct boot_entry { char kernel[256], initrd[256], args[768]; int installer; };

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int read_at(const struct iso_reader *iso, void *dst, size_t count, uint64_t offset)
{
    size_t n = 0;
    if (offset > iso->size || count > iso->size - offset) return -1;
    while (n < count) {
        ssize_t r = pread(iso->fd, (char *)dst + n, count - n, (off_t)(offset + n));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        n += (size_t)r;
    }
    return 0;
}

static int record(const struct iso_reader *iso, const unsigned char *r, unsigned avail, struct iso_file *f)
{
    uint32_t extent, size;
    if (avail < 34 || r[0] < 34 || r[0] > avail || 33u + r[32] > r[0]) return -1;
    extent = le32(r + 2); size = le32(r + 10);
    if ((uint64_t)extent * SECTOR > iso->size || size > iso->size - (uint64_t)extent * SECTOR) return -1;
    *f = (struct iso_file){ .offset = (uint64_t)extent * SECTOR, .size = size,
                             .directory = (r[25] & 2u) != 0 };
    return 0;
}

static int iso_open(struct iso_reader *iso, int fd, uint64_t size)
{
    unsigned char sector[SECTOR];
    struct iso_file primary = { .offset = 0, .size = 0, .directory = 0 };
    struct iso_file supplementary = { .offset = 0, .size = 0, .directory = 0 };
    iso->fd = fd; iso->size = size; iso->joliet = 0;
    for (unsigned i = 16; i < 80 && (uint64_t)(i + 1) * SECTOR <= size; i++) {
        if (read_at(iso, sector, SECTOR, (uint64_t)i * SECTOR) || memcmp(sector + 1, "CD001", 5)) return -1;
        if (sector[0] == 1 && record(iso, sector + 156, SECTOR - 156, &primary)) return -1;
        if (sector[0] == 2 && sector[88] == '%' && sector[89] == '/' &&
            (sector[90] == '@' || sector[90] == 'C' || sector[90] == 'E') &&
            record(iso, sector + 156, SECTOR - 156, &supplementary)) return -1;
        if (sector[0] == 255) break;
    }
    if (!primary.directory) return -1;
    iso->root = supplementary.directory ? supplementary : primary;
    iso->joliet = supplementary.directory;
    return 0;
}

static int name_matches(const unsigned char *raw, size_t length, const char *wanted, int joliet)
{
    char name[256];
    size_t n = 0;
    if (joliet && (length & 1)) return 0;
    for (size_t i = 0; i < length && n + 1 < sizeof(name); i += joliet ? 2 : 1) {
        unsigned c = joliet ? raw[i + 1] : raw[i];
        if (joliet && raw[i]) return 0;
        name[n++] = (char)c;
    }
    name[n] = 0;
    if (n >= 2 && name[n - 2] == ';' && name[n - 1] == '1') name[n -= 2] = 0;
    if (n && name[n - 1] == '.') name[--n] = 0;
    return strcasecmp(name, wanted) == 0;
}

static int iso_child(const struct iso_reader *iso, const struct iso_file *dir,
                     const char *name, struct iso_file *found)
{
    unsigned char block[SECTOR];
    if (!dir->directory) return -1;
    for (uint64_t pos = 0; pos < dir->size; pos += SECTOR) {
        size_t length = dir->size - pos < SECTOR ? dir->size - pos : SECTOR;
        if (read_at(iso, block, length, dir->offset + pos)) return -1;
        for (size_t at = 0; at < length && block[at]; at += block[at]) {
            const unsigned char *r = block + at;
            if (r[0] < 34 || r[0] > length - at || 33u + r[32] > r[0]) return -1;
            if (r[32] == 1 && r[33] <= 1) continue;
            if (name_matches(r + 33, r[32], name, iso->joliet))
                return record(iso, r, (unsigned)(length - at), found);
        }
    }
    return -1;
}

static int iso_lookup(const struct iso_reader *iso, const char *path, struct iso_file *f)
{
    const char *p = path;
    *f = iso->root;
    while (*p == '/') p++;
    while (*p) {
        const char *end = strchr(p, '/');
        char component[256];
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (!n || n >= sizeof(component)) return -1;
        memcpy(component, p, n); component[n] = 0;
        if (iso_child(iso, f, component, f)) return -1;
        if (!end) break;
        p = end + 1;
    }
    return 0;
}

static int read_file(const struct iso_reader *iso, const char *path, void *buffer, size_t limit, size_t *size)
{
    struct iso_file f;
    if (iso_lookup(iso, path, &f) || f.directory || f.size >= limit) return -1;
    if (read_at(iso, buffer, f.size, f.offset)) return -1;
    *size = f.size;
    return 0;
}

static char *word(char **line)
{
    char *p = *line, *begin;
    while (*p == ' ' || *p == '\t') p++;
    begin = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    if (*p) *p++ = 0;
    *line = p;
    return begin;
}

static int choose_config(const struct iso_reader *iso, const char *path,
                         struct boot_entry *first, struct boot_entry *install, unsigned depth)
{
    char *cfg, *save, *line;
    size_t length;
    struct boot_entry entry = { .kernel = "", .initrd = "", .args = "", .installer = 0 };
    int inside = 0;
    if (depth > 6 || !(cfg = malloc(CFG_LIMIT))) return -1;
    if (read_file(iso, path, cfg, CFG_LIMIT, &length)) { free(cfg); return -1; }
    cfg[length] = 0;
    for (line = strtok_r(cfg, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *p = line, *cmd = word(&p);
        if (*cmd == '#') continue;
        if (!strcmp(cmd, "source") || !strcmp(cmd, "configfile")) {
            char *source = word(&p);
            if (*source == '/') (void)choose_config(iso, source, first, install, depth + 1);
        } else if (!strcmp(cmd, "menuentry") || !strcmp(cmd, "label")) {
            if (entry.kernel[0] && entry.initrd[0]) {
                if (!first->kernel[0]) *first = entry;
                if (entry.installer && !install->kernel[0]) *install = entry;
            }
            memset(&entry, 0, sizeof(entry));
            entry.installer = strcasestr(p, "install") != NULL;
            inside = 1;
        } else if (inside && (!strcmp(cmd, "linux") || !strcmp(cmd, "linuxefi") || !strcmp(cmd, "kernel"))) {
            char *kernel = word(&p);
            if (*kernel != '/' || strlen(kernel) >= sizeof(entry.kernel)) continue;
            strcpy(entry.kernel, kernel);
            while (*p == ' ' || *p == '\t') p++;
            if (strlen(p) < sizeof(entry.args)) strcpy(entry.args, p);
        } else if (inside && (!strcmp(cmd, "initrd") || !strcmp(cmd, "initrdefi"))) {
            char *initrd = word(&p);
            if (*initrd == '/' && strlen(initrd) < sizeof(entry.initrd)) strcpy(entry.initrd, initrd);
        } else if (!strcmp(cmd, "append") && inside) {
            char *initrd = strstr(p, "initrd=");
            if (initrd) {
                initrd += 7;
                size_t n = strcspn(initrd, " \t\r");
                if (n < sizeof(entry.initrd)) { memcpy(entry.initrd, initrd, n); entry.initrd[n] = 0; }
            }
            if (strlen(p) < sizeof(entry.args)) strcpy(entry.args, p);
        }
    }
    if (entry.kernel[0] && entry.initrd[0]) {
        if (!first->kernel[0]) *first = entry;
        if (entry.installer && !install->kernel[0]) *install = entry;
    }
    free(cfg);
    return 0;
}

int iso_boot_prepare(const char *path, struct lkl_ctl_boot_args *a,
                     void **initrd, char *cmdline, size_t cmdline_size)
{
    static const char *configs[] = { "/boot/grub/grub.cfg", "/EFI/BOOT/grub.cfg",
                                      "/isolinux/isolinux.cfg", "/isolinux/live.cfg" };
    struct boot_entry first = { .kernel = "", .initrd = "", .args = "", .installer = 0 };
    struct boot_entry installer = { .kernel = "", .initrd = "", .args = "", .installer = 0 };
    struct boot_entry *chosen;
    struct iso_reader iso;
    struct iso_file file;
    struct stat st;
    char *target = NULL;
    int iso_fd = -1, disk_fd = -1, rc = -1;
    size_t length = strlen(path);
    *initrd = NULL;
    if (a->ndisks || a->cmdline || a->init_path || a->argc || a->envc ||
        a->nmounts || a->nxmounts ||
        (a->flags & (LKL_BOOT_F_MOUNT_ROOT | LKL_BOOT_F_EARLY_MOUNTS)) ||
        length > SIZE_MAX - sizeof(".target.img")) {
        fprintf(stderr, "--iso cannot be combined with --disk, root mounts, --cmdline, --init or init arguments/environment\n");
        return -1;
    }
    iso_fd = open(path, O_RDONLY);
    if (iso_fd < 0 || fstat(iso_fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || (st.st_size & 511) ||
        iso_open(&iso, iso_fd, (uint64_t)st.st_size)) {
        fprintf(stderr, "invalid ISO9660 image: %s\n", path);
        goto fail;
    }
    for (size_t i = 0; i < sizeof(configs) / sizeof(configs[0]); i++)
        (void)choose_config(&iso, configs[i], &first, &installer, 0);
    chosen = installer.kernel[0] ? &installer : &first;
    if (!chosen->kernel[0] || !chosen->initrd[0] || iso_lookup(&iso, chosen->kernel, &file) ||
        iso_lookup(&iso, chosen->initrd, &file) || file.directory || !file.size || file.size > INITRD_LIMIT) {
        fprintf(stderr, "no usable installer/live kernel and initramfs boot entry in %s\n", path);
        goto fail;
    }
    if (strchr(chosen->args, '$') || strlen(chosen->args) >= cmdline_size) {
        fprintf(stderr, "unresolved bootloader variable or overlong ISO kernel command line\n");
        goto fail;
    }
    *initrd = malloc(file.size);
    if (!*initrd || read_at(&iso, *initrd, file.size, file.offset)) goto fail;
    target = malloc(length + sizeof(".target.img"));
    if (!target) goto fail;
    sprintf(target, "%s.target.img", path);
    disk_fd = open(target, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (disk_fd >= 0) {
        if (ftruncate(disk_fd, (off_t)TARGET_SIZE)) {
            perror("ftruncate target disk");
            unlink(target);
            goto fail;
        }
    } else if (errno == EEXIST) {
        disk_fd = open(target, O_RDWR);
        if (disk_fd < 0 || fstat(disk_fd, &st) || !S_ISREG(st.st_mode) ||
            (uint64_t)st.st_size != TARGET_SIZE) {
            fprintf(stderr, "existing target disk is not a regular 8 GiB image: %s\n", target);
            goto fail;
        }
    } else {
        perror(target);
        goto fail;
    }
    a->disks[0] = (struct lkl_boot_disk){ .fd = disk_fd, .size = TARGET_SIZE };
    a->disks[1] = (struct lkl_boot_disk){ .fd = iso_fd, .size = iso.size, .flags = LKL_BOOT_F_DISK_RO };
    a->ndisks = 2;
    a->flags |= LKL_BOOT_F_INITRD;
    a->init_path = "/init";
    a->initrd_data = *initrd;
    a->initrd_size = file.size;
    strcpy(cmdline, chosen->args);
    a->cmdline = cmdline;
    fprintf(stderr, "ISO boot: %s; kernel %s (core kernel substituted), initrd %s (%u bytes), target %s (8 GiB), media /dev/vdb read-only\n",
            path, chosen->kernel, chosen->initrd, file.size, target);
    rc = 0;
fail:
    if (rc) {
        free(*initrd); *initrd = NULL;
        if (disk_fd >= 0) close(disk_fd);
        if (iso_fd >= 0) close(iso_fd);
    }
    free(target);
    return rc;
}
