// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#define _DEFAULT_SOURCE /* glibc preadv/pwritev */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>
#include <signal.h>
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#include <stdint.h>
#include <sys/uio.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <poll.h>
#include <limits.h>
#ifdef __FreeBSD__
#include <pthread_np.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
#include <stdarg.h>
#include <lkl_host.h>
#include "iomem.h"
#include "jmp_buf.h"

/* Let's see if the host has semaphore.h */
#include <unistd.h>

#ifdef _POSIX_SEMAPHORES
#include <semaphore.h>
/* TODO(pscollins): We don't support fork() for now, but maybe one day
 * we will? */
#define SHARE_SEM 0
#endif /* _POSIX_SEMAPHORES */
struct lkl_switch_profile {
	int enabled;
	int reported;
	uintptr_t entry;
	uint64_t sem_up_calls;
	uint64_t sem_down_calls;
	uint64_t timer_waits;
	uint64_t timer_callbacks;
	struct rusage started;
};

static _Thread_local struct lkl_switch_profile switch_profile;

static struct lkl_sched_profile sched_profile;
static int sched_profile_enabled;

static void sched_profile_event(enum lkl_sched_profile_reason reason)
{
	unsigned long long *counter;

	if (!sched_profile_enabled)
		return;
	switch (reason) {
	case LKL_SCHED_PROFILE_NON_JUMP_SWITCH:
		counter = &sched_profile.non_jump_switches;
		break;
	case LKL_SCHED_PROFILE_JUMP_SWITCH:
		counter = &sched_profile.jump_switches;
		break;
	case LKL_SCHED_PROFILE_REMOTE_JUMP_SWITCH:
		counter = &sched_profile.remote_jump_switches;
		break;
	case LKL_SCHED_PROFILE_CPU_SEM_WAIT:
		counter = &sched_profile.cpu_sem_waits;
		break;
	case LKL_SCHED_PROFILE_CPU_SEM_POST:
		counter = &sched_profile.cpu_sem_posts;
		break;
	case LKL_SCHED_PROFILE_FAIRNESS_PASS:
		counter = &sched_profile.fairness_passes;
		break;
	case LKL_SCHED_PROFILE_EXIT_RESCHEDULE:
		counter = &sched_profile.exit_reschedules;
		break;
	case LKL_SCHED_PROFILE_IDLE_ENTRY:
		counter = &sched_profile.idle_entries;
		break;
	case LKL_SCHED_PROFILE_TIMER_REPROGRAM:
		counter = &sched_profile.timer_reprograms;
		break;
	case LKL_SCHED_PROFILE_TIMER_WAKE:
		counter = &sched_profile.timer_wakes;
		break;
	case LKL_SCHED_PROFILE_TIMER_CALLBACK:
		counter = &sched_profile.timer_callbacks;
		break;
	case LKL_SCHED_PROFILE_JMP_BUF_SET:
		counter = &sched_profile.jmp_buf_sets;
		break;
	case LKL_SCHED_PROFILE_JMP_BUF_LONGJMP:
		counter = &sched_profile.jmp_buf_longjmps;
		break;
	default:
		return;
	}
	__atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
}

static int sched_profile_snapshot(struct lkl_sched_profile *profile)
{
#define SNAPSHOT(field) \
	profile->field = __atomic_load_n(&sched_profile.field, __ATOMIC_RELAXED)
	if (!profile || !sched_profile_enabled)
		return -1;
	SNAPSHOT(non_jump_switches);
	SNAPSHOT(jump_switches);
	SNAPSHOT(remote_jump_switches);
	SNAPSHOT(cpu_sem_waits);
	SNAPSHOT(cpu_sem_posts);
	SNAPSHOT(fairness_passes);
	SNAPSHOT(exit_reschedules);
	SNAPSHOT(idle_entries);
	SNAPSHOT(timer_reprograms);
	SNAPSHOT(timer_wakes);
	SNAPSHOT(timer_callbacks);
	SNAPSHOT(jmp_buf_sets);
	SNAPSHOT(jmp_buf_longjmps);
#undef SNAPSHOT
	return 0;
}

static void profiled_jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void))
{
	sched_profile_event(LKL_SCHED_PROFILE_JMP_BUF_SET);
	jmp_buf_set(jmpb, f);
}

static void profiled_jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
	sched_profile_event(LKL_SCHED_PROFILE_JMP_BUF_LONGJMP);
	jmp_buf_longjmp(jmpb, val);
}

static void switch_profile_start(uintptr_t entry)
{
	const char *enabled = getenv("LKL_SWITCH_PROFILE");

	memset(&switch_profile, 0, sizeof(switch_profile));
	switch_profile.enabled = enabled && strcmp(enabled, "1") == 0;
	switch_profile.entry = entry;
	if (switch_profile.enabled)
		(void)getrusage(RUSAGE_THREAD, &switch_profile.started);
}

static void switch_profile_report(const char *kind)
{
	struct rusage finished;
	uint64_t voluntary = 0, involuntary = 0;

	if (!switch_profile.enabled || switch_profile.reported ||
	    getrusage(RUSAGE_THREAD, &finished) != 0)
		return;
	switch_profile.reported = 1;
	if (finished.ru_nvcsw >= switch_profile.started.ru_nvcsw)
		voluntary = (uint64_t)(finished.ru_nvcsw -
		    switch_profile.started.ru_nvcsw);
	if (finished.ru_nivcsw >= switch_profile.started.ru_nivcsw)
		involuntary = (uint64_t)(finished.ru_nivcsw -
		    switch_profile.started.ru_nivcsw);
	lkl_printf("{\"event\":\"lkl_host_thread_switch_profile\","
	    "\"kind\":\"%s\",\"entry\":%" PRIuPTR ","
	    "\"sem_up_calls\":%" PRIu64 ",\"sem_down_calls\":%" PRIu64 ","
	    "\"timer_waits\":%" PRIu64 ",\"timer_callbacks\":%" PRIu64 ","
	    "\"voluntary_switches\":%" PRIu64 ","
	    "\"involuntary_switches\":%" PRIu64 "}\n",
	    kind, switch_profile.entry, switch_profile.sem_up_calls,
	    switch_profile.sem_down_calls, switch_profile.timer_waits,
	    switch_profile.timer_callbacks, voluntary, involuntary);
}

static void print(const char *str, int len)
{
	int ret __attribute__((unused));

	ret = write(STDOUT_FILENO, str, len);
}

struct lkl_mutex {
	pthread_mutex_t mutex;
};

struct lkl_sem {
#ifdef _POSIX_SEMAPHORES
	sem_t sem;
#else
	pthread_mutex_t lock;
	int count;
	pthread_cond_t cond;
#endif /* _POSIX_SEMAPHORES */
};

struct lkl_tls_key {
	pthread_key_t key;
};

#define WARN_UNLESS(exp) do {						\
		if (exp < 0)						\
			lkl_printf("%s: %s\n", #exp, strerror(errno));	\
	} while (0)

static int _warn_pthread(int ret, char *str_exp)
{
	if (ret > 0)
		lkl_printf("%s: %s\n", str_exp, strerror(ret));

	return ret;
}


/* pthread_* functions use the reverse convention */
#define WARN_PTHREAD(exp) _warn_pthread(exp, #exp)

static struct lkl_sem *sem_alloc(int count)
{
	struct lkl_sem *sem;

	sem = malloc(sizeof(*sem));
	if (!sem)
		return NULL;

#ifdef _POSIX_SEMAPHORES
	if (sem_init(&sem->sem, SHARE_SEM, count) < 0) {
		lkl_printf("sem_init: %s\n", strerror(errno));
		free(sem);
		return NULL;
	}
#else
	pthread_mutex_init(&sem->lock, NULL);
	sem->count = count;
	WARN_PTHREAD(pthread_cond_init(&sem->cond, NULL));
#endif /* _POSIX_SEMAPHORES */

	return sem;
}

static void sem_free(struct lkl_sem *sem)
{
#ifdef _POSIX_SEMAPHORES
	WARN_UNLESS(sem_destroy(&sem->sem));
#else
	WARN_PTHREAD(pthread_cond_destroy(&sem->cond));
	WARN_PTHREAD(pthread_mutex_destroy(&sem->lock));
#endif /* _POSIX_SEMAPHORES */
	free(sem);
}

static void sem_up(struct lkl_sem *sem)
{
	if (switch_profile.enabled)
		switch_profile.sem_up_calls++;
#ifdef _POSIX_SEMAPHORES
	WARN_UNLESS(sem_post(&sem->sem));
#else
	WARN_PTHREAD(pthread_mutex_lock(&sem->lock));
	sem->count++;
	if (sem->count > 0)
		WARN_PTHREAD(pthread_cond_signal(&sem->cond));
	WARN_PTHREAD(pthread_mutex_unlock(&sem->lock));
#endif /* _POSIX_SEMAPHORES */

}

static void sem_down(struct lkl_sem *sem)
{
	if (switch_profile.enabled)
		switch_profile.sem_down_calls++;
#ifdef _POSIX_SEMAPHORES
	int err;

	do {
		err = sem_wait(&sem->sem);
	} while (err < 0 && errno == EINTR);
	if (err < 0 && errno != EINTR)
		lkl_printf("sem_wait: %s\n", strerror(errno));
#else
	WARN_PTHREAD(pthread_mutex_lock(&sem->lock));
	while (sem->count <= 0)
		WARN_PTHREAD(pthread_cond_wait(&sem->cond, &sem->lock));
	sem->count--;
	WARN_PTHREAD(pthread_mutex_unlock(&sem->lock));
#endif /* _POSIX_SEMAPHORES */
}

static struct lkl_mutex *mutex_alloc(int recursive)
{
	struct lkl_mutex *_mutex = malloc(sizeof(struct lkl_mutex));
	pthread_mutex_t *mutex = NULL;
	pthread_mutexattr_t attr;

	if (!_mutex)
		return NULL;

	mutex = &_mutex->mutex;
	WARN_PTHREAD(pthread_mutexattr_init(&attr));

	/* PTHREAD_MUTEX_ERRORCHECK is *very* useful for debugging,
	 * but has some overhead, so we provide an option to turn it
	 * off. */
#ifdef DEBUG
	if (!recursive)
		WARN_PTHREAD(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK));
#endif /* DEBUG */

	if (recursive)
		WARN_PTHREAD(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE));

	WARN_PTHREAD(pthread_mutex_init(mutex, &attr));

	return _mutex;
}

static void mutex_lock(struct lkl_mutex *mutex)
{
	WARN_PTHREAD(pthread_mutex_lock(&mutex->mutex));
}

static void mutex_unlock(struct lkl_mutex *_mutex)
{
	pthread_mutex_t *mutex = &_mutex->mutex;
	WARN_PTHREAD(pthread_mutex_unlock(mutex));
}

static void mutex_free(struct lkl_mutex *_mutex)
{
	pthread_mutex_t *mutex = &_mutex->mutex;
	WARN_PTHREAD(pthread_mutex_destroy(mutex));
	free(_mutex);
}

struct lkl_thread_wrapper_arg {
	void (*fn)(void *arg);
	void *arg;
};

void *lkl_thread_wrapper(void *arg)
{
	struct lkl_thread_wrapper_arg *lt = arg;
	void (*fn)(void *) = lt->fn;
	void *fn_arg = lt->arg;

	free(lt);
	switch_profile_start((uintptr_t)fn);

	fn(fn_arg);
	switch_profile_report("lkl");
	return NULL;
}

static lkl_thread_t thread_create(void (*fn)(void *), void *arg)
{
	pthread_t thread;
	struct lkl_thread_wrapper_arg *wrapper_arg;

	wrapper_arg = malloc(sizeof(*wrapper_arg));
	if (!wrapper_arg)
		return 0;
	wrapper_arg->fn = fn;
	wrapper_arg->arg = arg;

	if (WARN_PTHREAD(pthread_create(&thread, NULL, lkl_thread_wrapper,
					wrapper_arg)))
		return 0;
	else
		return (lkl_thread_t) thread;
}

static void thread_detach(void)
{
	WARN_PTHREAD(pthread_detach(pthread_self()));
}

static void thread_exit(void)
{
	switch_profile_report("lkl");
	pthread_exit(NULL);
}

static int thread_join(lkl_thread_t tid)
{
	if (WARN_PTHREAD(pthread_join((pthread_t)tid, NULL)))
		return -1;
	else
		return 0;
}

static lkl_thread_t thread_self(void)
{
	return (lkl_thread_t)pthread_self();
}

static int thread_equal(lkl_thread_t a, lkl_thread_t b)
{
	return pthread_equal((pthread_t)a, (pthread_t)b);
}

#ifdef	__FreeBSD__
#define pthread_getattr_np pthread_attr_get_np
#endif

void *thread_stack(unsigned long *size)
{
	pthread_attr_t thread_attr;
	size_t stack_size;
	void *stack;

	if (pthread_getattr_np(pthread_self(), &thread_attr))
		return NULL;

	if (pthread_attr_getstack(&thread_attr, &stack, &stack_size))
		stack = NULL;

	pthread_attr_destroy(&thread_attr);

	if (size && stack)
		*size = stack_size;

	return stack;
}

static struct lkl_tls_key *tsd_alloc(void (*destructor)(void *))
{
	struct lkl_tls_key *ret = malloc(sizeof(struct lkl_tls_key));

	if (WARN_PTHREAD(pthread_key_create(&ret->key, destructor))) {
		free(ret);
		return NULL;
	}
	return ret;
}

static void tsd_free(struct lkl_tls_key *key)
{
	WARN_PTHREAD(pthread_key_delete(key->key));
	free(key);
}

static int tsd_set(struct lkl_tls_key *key, void *data)
{
	if (WARN_PTHREAD(pthread_setspecific(key->key, data)))
		return -1;
	return 0;
}

static void *tsd_get(struct lkl_tls_key *key)
{
	return pthread_getspecific(key->key);
}

/**
 * when LKL is loaded via dl*m*open(3), the pthread_getspecific()
 * doesn't work correctly, as a global symbol, __pthread_keys, is
 * duplicated across multiple namespaces and conflicts the same keys
 * in multiple users of TSD in a single process, which makes our case
 * impossible to work (e.g., host_task from each thread).
 *
 * To work around this issue, we use TLS, using __thread which doesn't
 * require any conflict global symbols.  but the default __thread uses
 * __tls_get_addr() of glibc function, calling futex, and making a
 * dead-lock in our thread.  So explicitly initialize with
 * initial-exec is needed.
 *
 * We'll still use the previous *TSD* (thread specific data)
 * implementation based on pthread_key_create, as the most of the
 * cases, don't hit this situation, as dlmopen is not a common
 * practice and a few implementation (i.e., like glibc) has this
 * function.
 *
 */
#define LKL_MAX_TLS_KEYS           (PTHREAD_KEYS_MAX/8) /* 1024/8 = 128 */
struct __lkl_tls_keys {
	int used;
	void *data;
};
static __thread struct __lkl_tls_keys __tls_keys[LKL_MAX_TLS_KEYS];

static struct lkl_tls_key *tls_alloc(void (*destructor)(void *))
{
	int idx;
	struct lkl_tls_key *ret = malloc(sizeof(struct lkl_tls_key));

	for (idx = 0; idx < LKL_MAX_TLS_KEYS; idx++) {
		/* data = NULL means the key unused */
		if (__tls_keys[idx].used == 0) {
			ret->key = (pthread_key_t)idx;
			__tls_keys[idx].used = 1;
			return ret;
		}
	}

	/* if there are no unused keys, return NULL */
	free(ret);
	return NULL;
}

static void tls_free(struct lkl_tls_key *key)
{
	int idx = (int)key->key;

	if (idx < 0 || idx >= LKL_MAX_TLS_KEYS) {
		lkl_printf("%s; key not found\n", __func__);
		return;
	}
	__tls_keys[idx].used = 0;
	free(key);
}

static int tls_set(struct lkl_tls_key *key, void *data)
{
	int idx = (int)key->key;

	if (idx < 0 || idx >= LKL_MAX_TLS_KEYS) {
		lkl_printf("%s; key not found\n", __func__);
		return -1;
	}
	__tls_keys[idx].data = data;
	return 0;
}

static void *tls_get(struct lkl_tls_key *key)
{
	int idx = (int)key->key;

	if (idx < 0 || idx >= LKL_MAX_TLS_KEYS) {
		lkl_printf("%s; key not found\n", __func__);
		return NULL;
	}

	return __tls_keys[idx].data;
}

static unsigned long long time_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return 1e9*ts.tv_sec + ts.tv_nsec;
}

static unsigned long long thread_cputime_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts))
		return 0;
	return 1e9*ts.tv_sec + ts.tv_nsec;
}

#if defined(__FreeBSD__) && defined(RUSAGE_THREAD)
/* Scheduling counters of the calling thread and the CPU it is on. */
static int thread_rusage_sample(struct lkl_thread_rusage *out)
{
	struct rusage ru;

	if (getrusage(RUSAGE_THREAD, &ru))
		return -1;
	out->nvcsw = ru.ru_nvcsw;
	out->nivcsw = ru.ru_nivcsw;
	out->minflt = ru.ru_minflt;
	out->majflt = ru.ru_majflt;
	out->blocks = ru.ru_inblock + ru.ru_oublock;
#if defined(__x86_64__)
	{
		unsigned int lo, hi, aux;

		/* IA32_TSC_AUX holds the CPU id on FreeBSD. */
		__asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux));
		out->cpu = aux & 0xfff;
	}
#else
	out->cpu = 0;
#endif
	out->valid = 1;
	return 0;
}
#define THREAD_RUSAGE_OP .thread_rusage = thread_rusage_sample,
#else
#define THREAD_RUSAGE_OP
#endif

#ifdef __FreeBSD__
/*
 * FreeBSD implements SIGEV_THREAD with a new detached pthread for every
 * expiration.  Keep one waiter for the lifetime of the LKL clock event.
 */
struct lkl_timer {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	struct timespec deadline;
	void (*fn)(void);
	unsigned long generation;
	int armed;
	int stop;
	int callback_running;
	int deferred_free;
};

static void freebsd_timer_destroy(struct lkl_timer *timer)
{
	WARN_PTHREAD(pthread_cond_destroy(&timer->cond));
	WARN_PTHREAD(pthread_mutex_destroy(&timer->lock));
	free(timer);
}

static void *freebsd_timer_thread(void *arg)
{
	struct lkl_timer *timer = arg;
	struct timespec deadline;
	unsigned long generation;
	int err;
	int deferred_free;
	switch_profile_start((uintptr_t)timer->fn);

	WARN_PTHREAD(pthread_mutex_lock(&timer->lock));
	for (;;) {
		while (!timer->stop && !timer->armed) {
			if (switch_profile.enabled)
				switch_profile.timer_waits++;
			WARN_PTHREAD(pthread_cond_wait(&timer->cond,
						      &timer->lock));
			sched_profile_event(LKL_SCHED_PROFILE_TIMER_WAKE);
		}
		if (timer->stop)
			break;

		deadline = timer->deadline;
		generation = timer->generation;
		if (switch_profile.enabled)
			switch_profile.timer_waits++;
		err = pthread_cond_timedwait(&timer->cond, &timer->lock,
					     &deadline);
		sched_profile_event(LKL_SCHED_PROFILE_TIMER_WAKE);
		if (timer->stop)
			continue;
		if (err != ETIMEDOUT || !timer->armed ||
		    generation != timer->generation)
			continue;

		timer->armed = 0;
		timer->callback_running = 1;
		WARN_PTHREAD(pthread_mutex_unlock(&timer->lock));
		timer->fn();
		sched_profile_event(LKL_SCHED_PROFILE_TIMER_CALLBACK);
		if (switch_profile.enabled)
			switch_profile.timer_callbacks++;
		WARN_PTHREAD(pthread_mutex_lock(&timer->lock));
		timer->callback_running = 0;
	}
	deferred_free = timer->deferred_free;
	WARN_PTHREAD(pthread_mutex_unlock(&timer->lock));
	switch_profile_report("timer");

	if (deferred_free)
		freebsd_timer_destroy(timer);
	return NULL;
}

static void *timer_alloc(void (*fn)(void))
{
	struct lkl_timer *timer;
	pthread_condattr_t attr;
	sigset_t mask;
	sigset_t oldmask;
	int err;
	int restore_err;

	timer = calloc(1, sizeof(*timer));
	if (!timer)
		return NULL;
	timer->fn = fn;

	err = pthread_mutex_init(&timer->lock, NULL);
	if (err)
		goto out_free;
	err = pthread_condattr_init(&attr);
	if (err)
		goto out_mutex;
	err = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	if (err)
		goto out_attr;
	err = pthread_cond_init(&timer->cond, &attr);
	if (err)
		goto out_attr;
	err = pthread_condattr_destroy(&attr);
	if (err)
		goto out_cond;

	/* Do not let this internal host thread consume asynchronous signals. */
	sigfillset(&mask);
	sigdelset(&mask, SIGBUS);
	sigdelset(&mask, SIGILL);
	sigdelset(&mask, SIGFPE);
	sigdelset(&mask, SIGSEGV);
	sigdelset(&mask, SIGTRAP);
	err = pthread_sigmask(SIG_SETMASK, &mask, &oldmask);
	if (err)
		goto out_cond;
	err = pthread_create(&timer->thread, NULL, freebsd_timer_thread, timer);
	restore_err = pthread_sigmask(SIG_SETMASK, &oldmask, NULL);
	if (err)
		goto out_cond;
	if (restore_err) {
		WARN_PTHREAD(pthread_mutex_lock(&timer->lock));
		timer->stop = 1;
		WARN_PTHREAD(pthread_cond_signal(&timer->cond));
		WARN_PTHREAD(pthread_mutex_unlock(&timer->lock));
		WARN_PTHREAD(pthread_join(timer->thread, NULL));
		err = restore_err;
		goto out_cond;
	}

	return timer;

out_attr:
	pthread_condattr_destroy(&attr);
out_mutex:
	pthread_mutex_destroy(&timer->lock);
out_free:
	free(timer);
	errno = err;
	return NULL;

out_cond:
	pthread_cond_destroy(&timer->cond);
	pthread_mutex_destroy(&timer->lock);
	free(timer);
	errno = err;
	return NULL;
}

static int timer_set_oneshot(void *_timer, unsigned long ns)
{
	struct lkl_timer *timer = _timer;
	struct timespec now;
	int err;
	int unlock_err;

	err = pthread_mutex_lock(&timer->lock);
	if (err)
		goto out_error;
	if (timer->stop) {
		err = EINVAL;
		goto out_unlock_error;
	}

	if (ns) {
		if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
			err = errno;
			goto out_unlock_error;
		}
		timer->deadline.tv_sec = now.tv_sec + ns / 1000000000UL;
		timer->deadline.tv_nsec = now.tv_nsec + ns % 1000000000UL;
		if (timer->deadline.tv_nsec >= 1000000000L) {
			timer->deadline.tv_sec++;
			timer->deadline.tv_nsec -= 1000000000L;
		}
		timer->armed = 1;
	} else {
		timer->armed = 0;
	}
	timer->generation++;
	err = pthread_cond_signal(&timer->cond);
	unlock_err = pthread_mutex_unlock(&timer->lock);
	if (!err)
		err = unlock_err;
	if (err)
		goto out_error;
	return 0;

out_unlock_error:
	unlock_err = pthread_mutex_unlock(&timer->lock);
	if (!err)
		err = unlock_err;
out_error:
	errno = err;
	return -1;
}

static void timer_free(void *_timer)
{
	struct lkl_timer *timer = _timer;
	int defer;

	WARN_PTHREAD(pthread_mutex_lock(&timer->lock));
	timer->stop = 1;
	timer->armed = 0;
	timer->generation++;
	/*
	 * A callback may be scheduled out while another host thread owns the
	 * LKL CPU.  Let the waiter free itself rather than joining under that
	 * ownership and deadlocking shutdown.
	 */
	defer = timer->callback_running;
	timer->deferred_free = defer;
	WARN_PTHREAD(pthread_cond_signal(&timer->cond));
	if (defer)
		WARN_PTHREAD(pthread_detach(timer->thread));
	WARN_PTHREAD(pthread_mutex_unlock(&timer->lock));

	if (defer)
		return;
	if (WARN_PTHREAD(pthread_join(timer->thread, NULL)))
		return;
	freebsd_timer_destroy(timer);
}
#else
static void lkl_timer_callback(union sigval sv)
{
	void (*fn)(void) = sv.sival_ptr;

	fn();
}

static void *timer_alloc(void (*fn)(void))
{
	int err;
	timer_t timer;
	struct sigevent se =  {
		.sigev_notify = SIGEV_THREAD,
		.sigev_value = {
			.sival_ptr = fn,
		},
		.sigev_notify_function = lkl_timer_callback,
	};

	err = timer_create(CLOCK_REALTIME, &se, &timer);
	if (err)
		return NULL;

	return (void *)(long)timer;
}

static int timer_set_oneshot(void *_timer, unsigned long ns)
{
	timer_t timer = (timer_t)(long)_timer;
	struct itimerspec ts = {
		.it_value = {
			.tv_sec = ns / 1000000000,
			.tv_nsec = ns % 1000000000,
		},
	};

	return timer_settime(timer, 0, &ts, NULL);
}

static void timer_free(void *_timer)
{
	timer_t timer = (timer_t)(long)_timer;

	timer_delete(timer);
}
#endif

static void panic(void)
{
	assert(0);
}

static void *page_alloc(unsigned long size)
{
	void *addr;

	addr = mmap(NULL, size, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (addr == MAP_FAILED)
		return NULL;

	return addr;
}

static void page_free(void *addr, unsigned long size)
{
	munmap((void *)addr, size);
}

static inline int get_prot(enum lkl_prot lkl_prot)
{
	int prot = PROT_NONE;

	if (lkl_prot & LKL_PROT_READ)
		prot |= PROT_READ;
	if (lkl_prot & LKL_PROT_WRITE)
		prot |= PROT_WRITE;
	if (lkl_prot & LKL_PROT_EXEC)
		prot |= PROT_EXEC;

	return prot;
}


#if defined(__FreeBSD__)
#define MAP_FIXED_NOREPLACE (MAP_FIXED | MAP_EXCL)
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#elif defined(__linux__)
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0
#endif
#endif

static void *lkl_mmap(void *addr, unsigned long size, enum lkl_prot prot)
{
	void *ret;
	int fl = MAP_ANON | MAP_PRIVATE | MAP_FIXED_NOREPLACE | MAP_NORESERVE;

	ret = mmap(addr, size, get_prot(prot), fl, -1, 0);
	if (ret != addr) {
		if (ret != NULL)
			munmap(addr, size);
		return NULL;
	}

	return ret;
}

static int lkl_munmap(void *addr, unsigned long size)
{
	return munmap(addr, size);
}


static int shared_mem_fd = -1;
static unsigned long shared_mem_size;
/* The supervisor's own read/write mapping of the whole physical-memory object (the kernel's RAM, mapped by bootmem_init): helpers that
 * only need to touch pages (the prefault thread) use it instead of a second mapping of the same object, whose page tables would cost
 * the console's CPU page-table pool again (PS5: ~2 KiB of page table per resident MiB, counted console-wide against 8192). */
static void *volatile shared_mem_ram_base;

static void shmem_init(unsigned long size)
{
	int rwx = 00700;
	char lkl_shmem_id[NAME_MAX];

	snprintf(lkl_shmem_id, sizeof(lkl_shmem_id), "/lkl_phys_mem_%d", getpid());
	shared_mem_fd = shm_open(lkl_shmem_id, O_RDWR | O_CREAT | O_EXCL, rwx);
	assert(shared_mem_fd >= 0);
	if (shm_unlink(lkl_shmem_id) != 0) {
		perror("unlink LKL physical memory backing");
		abort();
	}
	shared_mem_size = size;
	assert(ftruncate(shared_mem_fd, shared_mem_size) == 0);
}

/* The RAM mapping's base and size once the kernel has mapped it; NULL before. */
void *lkl_posix_shmem_ram_base(unsigned long *size)
{
	void *base = shared_mem_ram_base;

	if (base != NULL && size != NULL)
		*size = shared_mem_size;
	return base;
}

/* Native transport capability; never a guest or LKL filesystem descriptor. */
int lkl_posix_shmem_dup(unsigned long *size)
{
	int fd;

	if (!size) {
		errno = EINVAL;
		return -1;
	}
	if (shared_mem_fd < 0) {
		errno = EBADF;
		return -1;
	}
	fd = fcntl(shared_mem_fd, F_DUPFD_CLOEXEC, 5);
	if (fd >= 0)
		*size = shared_mem_size;
	return fd;
}

static void shmem_report(const char *format, ...)
{
	char line[256];
	va_list args;
	int len;

	va_start(args, format);
	len = vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (len <= 0 || !lkl_host_ops.print)
		return;
	if (len >= (int)sizeof(line))
		len = sizeof(line) - 1;
	lkl_host_ops.print(line, len);
}

/*
 * A hosted kernel alias that cannot be placed ends in BUG(). Say whether
 * the host ran out of mappings or something already occupies the range,
 * and what it is.
 */
static void shmem_report_failure(void *addr, unsigned long pg_off,
		unsigned long size, int prot, int error)
{
	shmem_report("lkl: shmem_mmap failed addr=%p offset=%#lx size=%#lx prot=%d errno=%d\n",
		     addr, pg_off, size, prot, error);
#ifdef __FreeBSD__
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, getpid() };
	unsigned long start = (unsigned long)addr, entries = 0, mapped = 0;
	unsigned char *buffer, *cursor, *end;
	size_t length = 0;

	if (sysctl(mib, 4, NULL, &length, NULL, 0) != 0 || length == 0)
		return;
	length += length / 8;
	buffer = malloc(length);
	if (!buffer)
		return;
	if (sysctl(mib, 4, buffer, &length, NULL, 0) != 0) {
		free(buffer);
		return;
	}
	end = buffer + length;
	for (cursor = buffer; cursor < end;) {
		const struct kinfo_vmentry *entry = (const void *)cursor;

		if ((size_t)(end - cursor) < sizeof(entry->kve_structsize) ||
		    entry->kve_structsize == 0 ||
		    (size_t)entry->kve_structsize > (size_t)(end - cursor))
			break;
		cursor += entry->kve_structsize;
		entries++;
		mapped += entry->kve_end - entry->kve_start;
		if (entry->kve_end <= start || entry->kve_start >= start + size)
			continue;
		shmem_report("lkl: shmem_mmap occupant start=%#lx end=%#lx type=%d protection=%d flags=%d offset=%#lx\n",
			     (unsigned long)entry->kve_start,
			     (unsigned long)entry->kve_end, entry->kve_type,
			     entry->kve_protection, entry->kve_flags,
			     (unsigned long)entry->kve_offset);
	}
	shmem_report("lkl: shmem_mmap native map entries=%lu mapped_bytes=%#lx\n",
		     entries, mapped);
	free(buffer);
#endif
}

static void *lkl_shmem_mmap(void *addr, unsigned long pg_off,
		unsigned long size, enum lkl_prot mem_prot_flags)
{
	int prot = get_prot(mem_prot_flags);
	int flags = MAP_SHARED | MAP_FIXED_NOREPLACE;
	void *ret = mmap(addr, size, prot, flags, shared_mem_fd, pg_off);

	if (ret == MAP_FAILED) {
		int error = errno;

		shmem_report_failure(addr, pg_off, size, prot, error);
		errno = error;
		return NULL;
	}
	if (shared_mem_ram_base == NULL && pg_off == 0 && size == shared_mem_size)
		shared_mem_ram_base = ret;
	return ret;
}

static void *posix_malloc(unsigned long size)
{
	return malloc((size_t)size);
}

static void *posix_memcpy(void *dest, const void *src, unsigned long n)
{
	return memcpy(dest, src, (size_t)n);
}

static void *posix_memset(void *s, int c, unsigned long n)
{
	return memset(s, c, (size_t)n);
}

static void *posix_memmove(void *dest, const void *src, unsigned long n)
{
	return memmove(dest, src, (size_t)n);
}

static unsigned long posix_host_page_size(void)
{
	long size = sysconf(_SC_PAGESIZE);

	return size > 0 ? (unsigned long)size : 4096UL;
}

struct lkl_host_operations lkl_host_ops = {
	.panic = panic,
	.thread_create = thread_create,
	.thread_detach = thread_detach,
	.thread_exit = thread_exit,
	.thread_join = thread_join,
	.thread_self = thread_self,
	.thread_equal = thread_equal,
	.thread_stack = thread_stack,
	.sem_alloc = sem_alloc,
	.sem_free = sem_free,
	.sem_up = sem_up,
	.sem_down = sem_down,
	.mutex_alloc = mutex_alloc,
	.mutex_free = mutex_free,
	.mutex_lock = mutex_lock,
	.mutex_unlock = mutex_unlock,
	.tls_alloc = tsd_alloc,
	.tls_free = tsd_free,
	.tls_set = tsd_set,
	.tls_get = tsd_get,
	.time = time_ns,
	.thread_cputime = thread_cputime_ns,
	THREAD_RUSAGE_OP
	.timer_alloc = timer_alloc,
	.timer_set_oneshot = timer_set_oneshot,
	.timer_free = timer_free,
	.print = print,
	.mem_alloc = posix_malloc,
	.mem_free = free,
	.page_alloc = page_alloc,
	.page_free = page_free,
	.ioremap = lkl_ioremap,
	.iomem_access = lkl_iomem_access,
	.virtio_devices = lkl_virtio_devs,
	.jmp_buf_set = jmp_buf_set,
	.jmp_buf_longjmp = jmp_buf_longjmp,
	.memcpy = posix_memcpy,
	.memset = posix_memset,
	.memmove = posix_memmove,
	.mmap = lkl_mmap,
	.munmap = lkl_munmap,
	.host_page_size = posix_host_page_size,
	.sched_profile_snapshot = sched_profile_snapshot,
	.shmem_init = shmem_init,
	.shmem_mmap = lkl_shmem_mmap,
};

static void __attribute__((constructor)) sched_profile_initialize(void)
{
	const char *enabled = getenv("LKL_SWITCH_PROFILE");

	sched_profile_enabled = enabled && strcmp(enabled, "1") == 0;
	if (sched_profile_enabled) {
		lkl_host_ops.sched_profile_event = sched_profile_event;
		lkl_host_ops.jmp_buf_set = profiled_jmp_buf_set;
		lkl_host_ops.jmp_buf_longjmp = profiled_jmp_buf_longjmp;
	}
}

void lkl_change_tls_mode(void)
{
	lkl_host_ops.tls_alloc = tls_alloc;
	lkl_host_ops.tls_free = tls_free;
	lkl_host_ops.tls_set = tls_set;
	lkl_host_ops.tls_get = tls_get;
}

static int fd_get_capacity(struct lkl_disk disk, unsigned long long *res)
{
	off_t off;

	off = lseek(disk.fd, 0, SEEK_END);
	if (off < 0)
		return -1;

	*res = off;
	return 0;
}

static int do_rw(ssize_t (*fn)(int, void *, size_t, off_t),
		 int fd, struct lkl_blk_req *req)
{
	off_t off = req->sector * 512;
	int i;

	for (i = 0; i < req->count; i++) {
		void *addr = req->buf[i].iov_base;
		size_t len = req->buf[i].iov_len;

		do {
			ssize_t got = fn(fd, addr, len, off);

			if (got <= 0)
				return -1;

			addr += got;
			len -= got;
			off += got;
		} while (len);
	}

	return 0;
}

static inline ssize_t pwrite_fn(int fd, void *buf, size_t len, off_t off)
{
	return pwrite(fd, (const void *)buf, len, off);
}

static ssize_t sum_iovlen(struct iovec iovs[], int count)
{
	int i;
	ssize_t sum = 0;

	for (i = 0; i < count; i++)
		sum += iovs[i].iov_len;

	return sum;
}

static int blk_request(struct lkl_disk disk, struct lkl_blk_req *req)
{
	int err = 0;
	ssize_t len;

	switch (req->type) {
	case LKL_DEV_BLK_TYPE_READ:
		len = preadv(disk.fd, req->buf, req->count, req->sector * 512);
		if (len < 0) {
			err = -1;
			break;
		}
		/* redo entire request on short I/O */
		if (len != sum_iovlen(req->buf, req->count))
			err = do_rw(pread, disk.fd, req);
		break;
	case LKL_DEV_BLK_TYPE_WRITE:
		len = pwritev(disk.fd, req->buf, req->count, req->sector * 512);
		if (len < 0) {
			err = -1;
			break;
		}
		if (len != sum_iovlen(req->buf, req->count))
			err = do_rw(pwrite_fn, disk.fd, req);
		break;
	case LKL_DEV_BLK_TYPE_FLUSH:
	case LKL_DEV_BLK_TYPE_FLUSH_OUT:
#ifdef __linux__
		err = fdatasync(disk.fd);
#else
		err = fsync(disk.fd);
#endif
		break;
	default:
		return LKL_DEV_BLK_STATUS_UNSUP;
	}

	if (err < 0)
		return LKL_DEV_BLK_STATUS_IOERR;

	return LKL_DEV_BLK_STATUS_OK;
}

struct lkl_dev_blk_ops lkl_dev_blk_ops = {
	.get_capacity = fd_get_capacity,
	.request = blk_request,
};

