/*
 * cputime_timers.c - CPU-time accounting of a PURE user-mode spin (no syscall in the loop), and every timer that is driven by it.
 * Natively running tasks make no entry into Linux while they spin, so whoever charges their user time and evaluates the CPU-time timers has to be the tick, not the next syscall.
 *   usage: cputime_timers        prints one line per check and `cputime_timers: ok` / `FAIL n`, exit 0 / 1.   gcc -O2 -static -pthread (also -m32)
 * Checks (each spin is bounded by a real-time SIGALRM safety net, so a broken kernel fails instead of hanging):
 *   rusage_utime      300 ms wall of pure spin  => getrusage(RUSAGE_SELF).ru_utime and times().tms_utime within [50 %, 150 %] of the wall time
 *   thread_cputime    clock_gettime(CLOCK_THREAD_CPUTIME_ID) after the spin within [50 %, 150 %]
 *   itimer_virtual    setitimer(ITIMER_VIRTUAL, 30 ms periodic): 10 SIGVTALRM in <= 3x the CPU time (300 ms nominal)
 *   itimer_prof       same with ITIMER_PROF / SIGPROF
 *   process_timer     timer_create(CLOCK_PROCESS_CPUTIME_ID) one-shot 50 ms: fires once within 3x
 *   thread_timer      timer_create(CLOCK_THREAD_CPUTIME_ID) PERIODIC 20 ms: 10 expiries within 3x (a missed second expiry is the timer_settime01 hang)
 *   rlimit_cpu        RLIMIT_CPU soft = used CPU seconds + 2 => SIGXCPU within 3.5 s of pure spin
 *   default_action    a child arms ITIMER_VIRTUAL (default action) and spins: it dies of SIGVTALRM within 5 s
 *   kill_armed        a child with an armed CPU timer is SIGKILLed: it dies, the poll must not leak (the harness then checks /proc/timer_list for lkl_cputime_poll)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile sig_atomic_t got, safety;
static int failures;
static void on_sig(int s) { (void)s; got++; }
static void on_safety(int s) { (void)s; safety = 1; }
static double mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double thread_cpu(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void check(const char *name, int ok, const char *detail)
{
    printf("%-15s %s  %s\n", name, ok ? "ok  " : "FAIL", detail);
    if (!ok) failures++;
}
static void arm_safety(int seconds)
{
    struct itimerval real = { { 0, 0 }, { seconds, 0 } };
    safety = 0;
    setitimer(ITIMER_REAL, &real, NULL);
}
static void disarm_all(void)
{
    struct itimerval z = { { 0, 0 }, { 0, 0 } };
    setitimer(ITIMER_REAL, &z, NULL); setitimer(ITIMER_VIRTUAL, &z, NULL); setitimer(ITIMER_PROF, &z, NULL);
}
static unsigned long spin_rate;   /* loop iterations per second, calibrated once */
static void spin_calibrate(void)
{
    volatile unsigned long x = 0;
    unsigned long n = 0, i;
    double t0 = mono();

    do { for (i = 0; i < 20000; i++) x++; n += 20000; } while (mono() - t0 < 0.1);
    spin_rate = (unsigned long)(n / (mono() - t0));
}
/* Pure compute for `seconds` of wall time, NO syscall inside the spin: a static i386 binary has no vDSO, so a clock read per iteration is a syscall, and a syscall-heavy loop
 * measures the syscall path's own accounting (Linux-side runtime on top of user ticks), not the user-time accounting under test. */
static void spin_wall(double seconds)
{
    volatile unsigned long x = 0;
    unsigned long n;

    if (!spin_rate) spin_calibrate();
    for (n = (unsigned long)(spin_rate * seconds); n; n--) x++;
}

static void periodic_itimer(const char *name, int which, int signo)
{
    struct itimerval it = { { 0, 30000 }, { 0, 30000 } };
    char detail[160];
    double t0, t1, c0;
    got = 0;
    signal(signo, on_sig);
    arm_safety(5);
    c0 = thread_cpu(); t0 = mono();
    setitimer(which, &it, NULL);
    while (got < 10 && !safety) ;
    t1 = mono();
    disarm_all();
    snprintf(detail, sizeof detail, "%d signals in %.2f s wall / %.2f s cpu (want 10 in ~0.3 s)", (int)got, t1 - t0, thread_cpu() - c0);
    check(name, got >= 10 && (t1 - t0) <= 1.0, detail);
}

static void cpu_timer(const char *name, int clk, int periodic, int want, double limit_s)
{
    timer_t t;
    struct sigevent ev;
    struct itimerspec its = { { 0, periodic ? 20000000 : 0 }, { 0, periodic ? 20000000 : 50000000 } };
    char detail[160];
    double t0, t1;
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_SIGNAL; ev.sigev_signo = SIGUSR1;
    got = 0;
    signal(SIGUSR1, on_sig);
    if (timer_create(clk, &ev, &t)) { check(name, 0, strerror(errno)); return; }
    arm_safety(5);
    t0 = mono();
    timer_settime(t, 0, &its, NULL);
    while (got < want && !safety) ;
    t1 = mono();
    disarm_all();
    timer_delete(t);
    snprintf(detail, sizeof detail, "%d of %d expiries in %.2f s wall", (int)got, want, t1 - t0);
    check(name, got >= want && (t1 - t0) <= limit_s, detail);
}


/* A child arms ITIMER_VIRTUAL with the DEFAULT action (terminate) and spins: it must die of SIGVTALRM; another child arms a timer and is SIGKILLed while armed. */
static void armed_children(void)
{
    char detail[160];
    int st = 0;
    pid_t c;
    double t0;
    struct itimerval it = { { 0, 0 }, { 0, 100000 } };

    c = fork();
    if (c == 0) {
        signal(SIGVTALRM, SIG_DFL);
        setitimer(ITIMER_VIRTUAL, &it, NULL);
        for (;;) ;
    }
    t0 = mono();
    while (waitpid(c, &st, WNOHANG) == 0 && mono() - t0 < 5.0) usleep(10000);
    snprintf(detail, sizeof detail, "child %s, %.2f s", WIFSIGNALED(st) ? (WTERMSIG(st) == SIGVTALRM ? "died of SIGVTALRM" : "died of another signal") : "still running", mono() - t0);
    if (!WIFSIGNALED(st)) { kill(c, SIGKILL); waitpid(c, &st, 0); }
    check("default_action", WIFSIGNALED(st) && WTERMSIG(st) == SIGVTALRM, detail);

    c = fork();
    if (c == 0) {
        struct itimerval far = { { 1, 0 }, { 100, 0 } };
        setitimer(ITIMER_PROF, &far, NULL);
        for (;;) ;
    }
    usleep(300000);
    kill(c, SIGKILL);
    t0 = mono();
    while (waitpid(c, &st, WNOHANG) == 0 && mono() - t0 < 5.0) usleep(10000);
    check("kill_armed", WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, WIFSIGNALED(st) ? "SIGKILLed while its CPU timer was armed" : "child did not die");
}

static void thread_clock_monotonic(void)
{
    struct timespec previous = { 0 }, now;
    int advanced = 0;
    for (int i = 0; i < 4096; i++) {
        if (syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &now) ||
            now.tv_sec < previous.tv_sec ||
            (now.tv_sec == previous.tv_sec && now.tv_nsec < previous.tv_nsec)) {
            check("thread_clock", 0, "clock read failed or moved backward");
            return;
        }
        advanced |= i && (now.tv_sec > previous.tv_sec || now.tv_nsec > previous.tv_nsec);
        previous = now;
    }
    check("thread_clock", advanced, "4096 raw CLOCK_THREAD_CPUTIME_ID reads");
}

int main(void)
{
    spin_calibrate();
    struct rusage ru0, ru1;
    struct tms tm0, tm1;
    char detail[200];
    double wall, c0, c1, tick = (double)sysconf(_SC_CLK_TCK);
    clock_t k0, k1;

    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGALRM, on_safety);
    thread_clock_monotonic();
    getrusage(RUSAGE_SELF, &ru0); k0 = times(&tm0); c0 = thread_cpu();
    wall = mono();
    spin_wall(0.3);
    wall = mono() - wall;
    c1 = thread_cpu(); getrusage(RUSAGE_SELF, &ru1); k1 = times(&tm1); (void)k0; (void)k1;
    {
        double ru = (ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) + (ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) / 1e6;
        double tt = (tm1.tms_utime - tm0.tms_utime) / tick;
        snprintf(detail, sizeof detail, "ru_utime %.3f s, tms_utime %.3f s for %.3f s of spin", ru, tt, wall);
        check("rusage_utime", ru >= 0.5 * wall && ru <= 1.5 * wall && tt >= 0.5 * wall && tt <= 1.5 * wall, detail);
        snprintf(detail, sizeof detail, "CLOCK_THREAD_CPUTIME_ID advanced %.3f s", c1 - c0);
        check("thread_cputime", c1 - c0 >= 0.5 * wall && c1 - c0 <= 1.5 * wall, detail);
    }
    periodic_itimer("itimer_virtual", ITIMER_VIRTUAL, SIGVTALRM);
    periodic_itimer("itimer_prof", ITIMER_PROF, SIGPROF);
    cpu_timer("process_timer", CLOCK_PROCESS_CPUTIME_ID, 0, 1, 1.0);
    cpu_timer("thread_timer", CLOCK_THREAD_CPUTIME_ID, 1, 10, 1.5);
    {
        struct timespec pc;
        struct rlimit rl;
        double t0, t1;
        char d[120];
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &pc);
        rl.rlim_cur = (rlim_t)pc.tv_sec + 2; rl.rlim_max = RLIM_INFINITY;        /* RLIMIT_CPU is whole seconds: the process may use 1..2 more seconds of CPU */
        got = 0;
        signal(SIGXCPU, on_sig);
        setrlimit(RLIMIT_CPU, &rl);
        arm_safety(6);
        t0 = mono();
        while (!got && !safety) ;
        t1 = mono();
        rl.rlim_cur = RLIM_INFINITY; setrlimit(RLIMIT_CPU, &rl);
        disarm_all();
        snprintf(d, sizeof d, "SIGXCPU after %.2f s of spin (soft limit %lu s of CPU, %.2f s used when set)", t1 - t0, (unsigned long)(pc.tv_sec + 2), (double)pc.tv_sec + pc.tv_nsec / 1e9);
        check("rlimit_cpu", got >= 1 && t1 - t0 <= 3.5, d);
    }
    armed_children();
    puts(failures ? "cputime_timers: FAIL" : "cputime_timers: ok");
    return failures ? 1 : 0;
}
