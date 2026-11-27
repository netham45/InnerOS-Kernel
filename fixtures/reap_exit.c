#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FIXTURE "reap_exit"
#define CYCLES 200

static void
timeout_handler(int number)
{
    static const char message[] = "{\"fixture\":\"" FIXTURE "\",\"check\":\"deadline\",\"ok\":false,\"exit_status\":124,\"timed_out\":true}\n";
    (void)number;
    (void)write(STDOUT_FILENO, message, sizeof(message) - 1);
    _exit(124);
}

static int64_t
now_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void
pause_ms(unsigned milliseconds)
{
    struct timespec delay = { milliseconds / 1000, (milliseconds % 1000) * 1000000L };
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR)
        ;
}

int
main(int argc, char **argv)
{
    (void)argv;
    if (argc != 1)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction action = { .sa_handler = timeout_handler };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL) != 0)
        return 1;
    alarm(60);
    unsigned completed = 0;
    bool ok = true;
    for (unsigned iteration = 0; iteration < CYCLES; ++iteration) {
        /* Deliberately do nothing between fork and exit: this is the
         * immediate-exit endpoint publication/reaper race, not a delay test. */
        int expected = (int)((iteration * 37U + 11U) & 255U);
        pid_t child = fork();
        if (child == 0)
            _exit(expected);
        if (child < 0) {
            printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"fork_wait\",\"ok\":false,\"iteration\":%u,\"errno\":%d,\"exit_status\":-1,\"expected_exit_status\":%d,\"timed_out\":false}\n",
                iteration, errno, expected);
            ok = false;
            break;
        }
        int status = 0;
        pid_t result;
        bool timed_out = false;
        int64_t deadline = now_ms() + 2000;
        for (;;) {
            result = waitpid(child, &status, WNOHANG);
            if (result == child || (result < 0 && errno != EINTR))
                break;
            if (now_ms() >= deadline) {
                timed_out = true;
                (void)kill(child, SIGKILL);
                do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
                break;
            }
            pause_ms(1);
        }
        int actual = result == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        bool cycle_ok = !timed_out && result == child && WIFEXITED(status) && actual == expected;
        printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"fork_wait\",\"ok\":%s,\"iteration\":%u,\"linux_pid\":%ld,\"child_linux_pid\":%ld,\"exit_status\":%d,\"expected_exit_status\":%d,\"term_signal\":%d,\"timed_out\":%s}\n",
            cycle_ok ? "true" : "false", iteration, (long)getpid(), (long)child,
            actual, expected, result == child && WIFSIGNALED(status) ? WTERMSIG(status) : 0,
            timed_out ? "true" : "false");
        if (!cycle_ok) {
            ok = false;
            break;
        }
        ++completed;
    }
    int status = 0;
    errno = 0;
    pid_t remaining = waitpid(-1, &status, WNOHANG);
    int wait_error = errno;
    bool no_children = remaining == -1 && wait_error == ECHILD;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"no_children\",\"ok\":%s,\"completed\":%u,\"waitpid_result\":%ld,\"errno\":%d}\n",
        no_children ? "true" : "false", completed, (long)remaining, wait_error);
    ok = ok && completed == CYCLES && no_children;
    printf("{\"fixture\":\"" FIXTURE "\",\"check\":\"result\",\"ok\":%s,\"linux_pid\":%ld,\"cycles\":%u,\"exit_status\":%d,\"timed_out\":false}\n",
        ok ? "true" : "false", (long)getpid(), completed, ok ? 0 : 1);
    return ok ? 0 : 1;
}
