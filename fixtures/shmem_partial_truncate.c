/* A tiny tmpfs pidfile uses a cache quartet even though it is only four
 * bytes long. Same-size truncation must free the extra base pages and
 * partial truncation must preserve the remaining data without looping. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void)
{
    static const char pid[] = "613\n";
    struct stat st;
    char got[sizeof(pid)];
    int fd = (int)syscall(SYS_memfd_create, "shmem-pidfile-truncate", 0);

    setbuf(stdout, NULL);
    alarm(8);
    if (fd < 0 || pwrite(fd, pid, sizeof(pid) - 1, 0) != (ssize_t)(sizeof(pid) - 1) ||
        fstat(fd, &st)) {
        perror("create pidfile");
        return 1;
    }
    printf("shmem_partial_truncate: before size=%lld blocks=%lld\n",
           (long long)st.st_size, (long long)st.st_blocks);
    if (ftruncate(fd, sizeof(pid) - 1)) {
        perror("same-size truncate");
        return 1;
    }
    if (fstat(fd, &st) || st.st_blocks != sysconf(_SC_PAGESIZE) / 512) {
        fprintf(stderr, "same-size truncate retained cache pages: blocks=%lld\n",
                (long long)st.st_blocks);
        return 1;
    }
    if (pread(fd, got, sizeof(pid) - 1, 0) != (ssize_t)(sizeof(pid) - 1) ||
        memcmp(got, pid, sizeof(pid) - 1)) {
        fputs("same-size truncate changed file contents\n", stderr);
        return 1;
    }
    puts("shmem_partial_truncate: same-size complete");
    if (ftruncate(fd, 1) || pread(fd, got, 1, 0) != 1 || got[0] != pid[0]) {
        fputs("partial truncate changed retained byte\n", stderr);
        return 1;
    }
    if (ftruncate(fd, 0) || fstat(fd, &st) || st.st_size != 0) {
        fputs("truncate-to-zero failed\n", stderr);
        return 1;
    }
    puts("shmem_partial_truncate: PASS");
    close(fd);
    return 0;
}
