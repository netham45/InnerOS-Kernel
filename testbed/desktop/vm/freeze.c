/* Preloaded into the compositor by relaunch.py: gpud stops proving and answering on command, as in the session that froze on the console (pf296).
 *   $TB_FREEZE.pages exists: a freed resource's pages stay "still in use" (RESOURCE_RETIRE, kinds GUEST_BLOB and PAGES): the core asks for ever
 *   $TB_FREEZE.queue exists: the next resource on guest pages gets no answer, so the guest's GPU queue stops
 * gpud and the core are the real ones; only what gpud says is changed. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static ssize_t (*next_send)(int, const void *, size_t, int);
static char pages[256], queue[256];
static __thread uint32_t command;                    /* a reply's head and its words are two sends of one thread */

__attribute__((constructor)) static void setup(void)
{
    next_send = (ssize_t (*)(int, const void *, size_t, int))dlsym(RTLD_NEXT, "send");
    const char *base = getenv("TB_FREEZE");
    if (!base) abort();
    snprintf(pages, sizeof(pages), "%s.pages", base);
    snprintf(queue, sizeof(queue), "%s.queue", base);
}

ssize_t send(int fd, const void *data, size_t bytes, int flags)
{
    const uint32_t *word = data;
    if (bytes == 8 && word[0] < 64) {
        command = word[1];
        if ((command == 0x102 || command == 0x122) && access(queue, F_OK) == 0)
            for (;;) pause();
    } else if (bytes == 20 && command == 0x110) {
        command = 0;
        if (word[0] == 0 && (word[1] == 6 || word[1] == 7) && access(pages, F_OK) == 0) {
            uint32_t pending[5];
            memcpy(pending, data, sizeof(pending));
            pending[0] = 1;                         /* VR_PROOF_PENDING */
            return next_send(fd, pending, sizeof(pending), flags);
        }
    }
    return next_send(fd, data, bytes, flags);
}
