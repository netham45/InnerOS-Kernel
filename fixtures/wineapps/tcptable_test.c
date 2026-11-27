/* GetExtendedTcpTable owner-pid attribution of a loopback connection (what Steam's WebUITransport peer check needs; Wine's nsiproxy reads /proc/net/tcp).
 * build: x86_64-w64-mingw32-gcc / i686-w64-mingw32-gcc tcptable_test.c -o X.exe -liphlpapi -lws2_32 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void)
{
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    SOCKET l = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(l, (void *)&a, sizeof a) || listen(l, 1)) { printf("TCPTABLE_RESULT FAIL bind/listen %d\n", WSAGetLastError()); return 1; }
    int len = sizeof a; getsockname(l, (void *)&a, &len); unsigned short lport = ntohs(a.sin_port);
    SOCKET c = socket(AF_INET, SOCK_STREAM, 0); if (connect(c, (void *)&a, sizeof a)) { printf("TCPTABLE_RESULT FAIL connect %d\n", WSAGetLastError()); return 1; }
    SOCKET s = accept(l, NULL, NULL); struct sockaddr_in ca; len = sizeof ca; getsockname(c, (void *)&ca, &len); unsigned short cport = ntohs(ca.sin_port);
    { FILE *f = fopen("Z:\\proc\\net\\tcp", "r"); char ln[512], pat1[16], pat2[16]; sprintf(pat1, ":%04X", lport); sprintf(pat2, ":%04X", cport);
      printf("-- /proc/net/tcp rows for our ports (kernel view):\n"); while (f && fgets(ln, sizeof ln, f)) if (strstr(ln, pat1) || strstr(ln, pat2)) printf("   %.100s\n", ln); if (f) fclose(f); }
    DWORD sz = 0; GetExtendedTcpTable(NULL, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    MIB_TCPTABLE_OWNER_PID *t = malloc(sz + 4096); sz += 4096;
    DWORD rc = GetExtendedTcpTable(t, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    int rows = rc == NO_ERROR ? (int)t->dwNumEntries : -1, found_l = 0, found_c = 0, pid_ok = 0; DWORD me = GetCurrentProcessId();
    for (int i = 0; i < rows; i++) {
        MIB_TCPROW_OWNER_PID *r = &t->table[i];
        printf("row %d: local %08lx:%u remote %08lx:%u state %lu pid %lu\n", i, r->dwLocalAddr, ntohs((unsigned short)r->dwLocalPort), r->dwRemoteAddr, ntohs((unsigned short)r->dwRemotePort), r->dwState, r->dwOwningPid);
        if (ntohs((unsigned short)r->dwLocalPort) == lport && r->dwState == MIB_TCP_STATE_LISTEN) found_l = 1;
        if (ntohs((unsigned short)r->dwLocalPort) == cport) { found_c = 1; if (r->dwOwningPid == me) pid_ok = 1; }
    }
    printf("rc=%lu rows=%d listen_port=%u client_port=%u found_listen=%d found_client=%d owner_pid_ok=%d (pid %lu)\n", rc, rows, lport, cport, found_l, found_c, pid_ok, me);
    int ok = rc == NO_ERROR && found_l && found_c && pid_ok;
    printf("TCPTABLE_RESULT %s\n", ok ? "PASS" : "FAIL"); closesocket(s); closesocket(c); closesocket(l); return ok ? 0 : 1;
}
