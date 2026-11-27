/* Capture mock for the P3 attached-app SPAWN/WAIT/CONSOLE recipe. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "../ps5/app/ps5wl_boot_spawn.c"

static unsigned ops[128], nops, stdout_pos, stderr_pos, wait_calls;
static int ctl_error, linux_error, wait_error, wait_linux_error, wait_status = 7 << 8;
static unsigned ready_after;
static const char *stdout_text = "P3S: hello argc=2 argv1=proof uid=0\n";
static const char *stderr_text = "P3S: hello argc=2 argv1=proof uid=0\n";

static void reset(void)
{
    nops = stdout_pos = stderr_pos = wait_calls = 0;
    ctl_error = linux_error = wait_error = wait_linux_error = 0;
    wait_status = 7 << 8;
    ready_after = 0;
}

int ps5wl_core_ctl(unsigned op, void *args)
{
    assert(nops < sizeof(ops) / sizeof(ops[0]));
    ops[nops++] = op;
    if (op == LKL_CTL_SPAWN) {
        struct lkl_ctl_spawn_args *a = args;
        assert(a->size == sizeof(*a) && a->flags == LKL_SPAWN_F_CONSOLE);
        assert(!strcmp(a->path, "/sbin/p3_hello"));
        assert(a->argc == 2 && a->argv_len == strlen("/sbin/p3_hello") + 1 + strlen("proof") + 1);
        assert(memcmp(a->argv_buf, "/sbin/p3_hello\0proof\0", a->argv_len) == 0);
        assert(a->envp_buf == NULL && a->envp_len == 0 && a->envc == 0);
        assert(a->out_pid == 0 && a->out_linux_errno == 0 && a->reserved[0] == 0 && a->reserved[1] == 0);
        a->out_pid = linux_error ? 0 : 42;
        a->out_linux_errno = linux_error;
        return ctl_error;
    }
    if (op == LKL_CTL_WAIT) {
        struct lkl_ctl_wait_args *a = args;
        assert(a->size == sizeof(*a) && a->flags == 0 && a->pid == 42 && a->options == 1);
        assert(a->out_pid == 0 && a->out_status == 0 && a->out_linux_errno == 0);
        assert(a->reserved0 == 0 && a->reserved[0] == 0 && a->reserved[1] == 0);
        wait_calls++;
        a->out_linux_errno = wait_linux_error;
        a->out_pid = wait_calls > ready_after ? 42 : 0;
        a->out_status = wait_status;
        return wait_error;
    }
    assert(op == LKL_CTL_CONSOLE);
    {
        struct lkl_ctl_console_args *a = args;
        const char *text;
        unsigned *pos, remain, n;
        assert(a->size == sizeof(*a) && (a->flags == LKL_CONSOLE_READ_OUT || a->flags == LKL_CONSOLE_READ_ERR));
        assert(a->timeout_ms == 0 && a->buf_len > 0 && a->buf != NULL && a->out_len == 0);
        assert(a->reserved0 == 0 && a->reserved == 0 && a->ws_rows == 0 && a->ws_cols == 0);
        text = a->flags == LKL_CONSOLE_READ_OUT ? stdout_text : stderr_text;
        pos = a->flags == LKL_CONSOLE_READ_OUT ? &stdout_pos : &stderr_pos;
        remain = (unsigned)strlen(text) - *pos;
        n = remain < a->buf_len ? remain : a->buf_len;
        if (n > 5)
            n = 5;                          /* force the caller to loop */
        memcpy(a->buf, text + *pos, n);
        *pos += n;
        a->out_len = n;
        return 0;
    }
}

int main(void)
{
    unsigned pid;
    int err, status;
    char out[256];

    reset();
    assert(ps5wl_probe_spawn_sequence("/sbin/p3_hello", "proof", &pid, &err, &status,
                                      out, sizeof(out), 1000) == 0);
    assert(pid == 42 && err == 0 && status == (7 << 8));
    assert(strlen(out) == strlen(stdout_text) + strlen(stderr_text));
    assert(memcmp(out, stdout_text, strlen(stdout_text)) == 0 && !strcmp(out + strlen(stdout_text), stderr_text));
    assert(ops[0] == LKL_CTL_SPAWN && ops[1] == LKL_CTL_WAIT);
    assert(wait_calls == 1 && ops[nops - 1] == LKL_CTL_CONSOLE && stdout_pos == strlen(stdout_text) && stderr_pos == strlen(stderr_text));
    reset();
    ctl_error = -ENXIO;
    assert(ps5wl_probe_spawn("/sbin/p3_hello", "proof", &pid, &err) == -ENXIO && err == 0 && pid == 0);
    reset();
    linux_error = ENOENT;
    assert(ps5wl_probe_spawn("/sbin/p3_hello", "proof", &pid, &err) == -ENOENT && err == ENOENT && pid == 0);
    reset();
    assert(ps5wl_probe_wait(42, &status, 0) == 0 && status == (7 << 8) && wait_calls == 1);
    reset();
    ready_after = 100;
    assert(ps5wl_probe_wait(42, &status, 0) == -ETIMEDOUT && wait_calls == 1);
    reset();
    ready_after = 1;
    assert(ps5wl_probe_wait(42, &status, 1000) == 0 && wait_calls == 2);
    reset();
    wait_linux_error = ECHILD;
    assert(ps5wl_probe_wait(42, &status, 1000) == -ECHILD);
    reset();
    wait_error = -EINTR;
    assert(ps5wl_probe_wait(42, &status, 1000) == -EINTR);
    reset();
    wait_status = 9;
    assert(ps5wl_probe_spawn_sequence("/sbin/p3_hello", "proof", &pid, &err, &status,
                                      out, sizeof(out), 1000) == -EIO && status == 9);
    reset();
    stdout_text = "missing greeting\n";
    stderr_text = "still missing\n";
    assert(ps5wl_probe_spawn_sequence("/sbin/p3_hello", "proof", &pid, &err, &status,
                                      out, sizeof(out), 1000) == -EIO);
    reset();
    assert(ps5wl_probe_console(out, 3) == -ENOSPC);
    assert(ps5wl_probe_console(NULL, 0) == -EINVAL);
    assert(ps5wl_probe_spawn(NULL, "proof", &pid, &err) == -EINVAL && nops > 0); /* prior console op only */
    puts("ps5_boot_spawn_host: ok");
    return 0;
}
