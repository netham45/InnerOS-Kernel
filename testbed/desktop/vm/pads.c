/* pads SOCKET: attached to the core as lklctl is, it passes the compositor's controller requests on (bed/session.c) and ends with it. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>
#include "bridge.h"

int main(int argc, char **argv)
{
    int number, server = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    size_t size = sizeof(number);
    struct sockaddr_un at = {.sun_family = AF_UNIX};
    if (argc != 2) return 2;
    strlcpy(at.sun_path, argv[1], sizeof(at.sun_path));
    if (sysctlbyname("kern.lkl_loader.bootstrap", &number, &size, NULL, 0) || syscall(number, 0) != number) { perror("attach"); return 1; }
    if (bind(server, (struct sockaddr *)&at, sizeof(at)) || listen(server, 1)) { perror(argv[1]); return 1; }
    const int fd = accept(server, NULL, NULL);
    struct bed_bridge call;
    while (recv(fd, &call, sizeof(call), 0) == sizeof(call)) {
        call.rc = syscall(number, LKL_CTL_BRIDGE, &call.args) == -1 ? -errno : 0;
        if (send(fd, &call, sizeof(call), MSG_NOSIGNAL) != sizeof(call)) break;
    }
    return 0;
}
