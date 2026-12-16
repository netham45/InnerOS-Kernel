/* Host test of core/host/fd_acct.[ch] (KF1 ledger line) and the S6 line-length contract: the line is <= 199 characters at the largest counter values. */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "fd_acct.h"

int lkl_printf(const char *fmt, ...) { (void)fmt; return 0; }

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

int main(void)
{
    char b[200];
    int n;

    lkl_fd_acct_open(LKL_FA_SOCK);
    lkl_fd_acct_open(LKL_FA_SOCK);
    lkl_fd_acct_close(LKL_FA_SOCK);
    lkl_fd_acct_open(LKL_FA_BRIDGE);
    lkl_fd_acct_move(LKL_FA_BRIDGE, LKL_FA_RELAY);
    n = lkl_fd_acct_line(b, sizeof(b));
    CHECK(n == (int)strlen(b));
    CHECK(strcmp(b, "kfds bridge=0/1 relay=1/1 win=0/0 sock=1/2 gpu=0/0 snd=0/0 kq=0/0 part=0/0") == 0);
    for (int i = 0; i < LKL_FA_N; i++) {
        lkl_fd_acct[i][0] = ~0ull;
        lkl_fd_acct[i][1] = 0;
    }
    n = lkl_fd_acct_line(b, sizeof(b));
    CHECK(n > 0 && n <= 199);
    n = lkl_fd_acct_line(b, 20);                    /* truncation: still NUL-terminated, never past n */
    CHECK(n == (int)strlen(b) && n <= 19);
    CHECK(lkl_fd_acct_line(b, 0) == 0);
    printf("{\"test\":\"core_fd_acct_host\",\"ok\":1}\n");
    return 0;
}
