#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* Touches a fresh anonymous page forever (one native page fault each) for SECONDS (default 60) so a test can pull its native projection away
 * (lklctl test-unproject) and check that the next fault ENDS the process (SIGKILL) instead of looping.  Exit 0 = it ran to the deadline. */
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 60;
    time_t end = time(NULL) + secs;
    unsigned long n = 0;
    (void)n;

    while (time(NULL) < end) {
        volatile char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return 2;
        p[0] = 1;
        munmap((void *)p, 4096);                /* every iteration: a fresh page, a fresh native fault, no memory growth */
        n++;
    }
    return 0;
}
