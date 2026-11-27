/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <asm/ldt.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#if !defined(__i386__)
#error Build as an i386 Linux ELF
#endif
#define THREADS 24
static pthread_barrier_t barrier;
static _Thread_local unsigned tls;
static unsigned seconds = 20;

static void *worker(void *arg)
{
	unsigned id = (uintptr_t)arg, marker = 0x12340000 + id, read_fs;
	uintptr_t self = (uintptr_t)__builtin_thread_pointer(), read_gs;
	unsigned short saved_fs, fs = ((16 + id) << 3) | 7;
	struct user_desc desc = { .entry_number = 16 + id,
		.base_addr = (uintptr_t)&marker, .limit = 0xfffff,
		.seg_32bit = 1, .limit_in_pages = 1, .useable = 1 };
	struct timespec start, now;
	unsigned iterations = 0, failures = 0;
	__asm__ volatile("movw %%fs,%0" : "=rm"(saved_fs));
	if (syscall(SYS_modify_ldt, 0x11, &desc, sizeof(desc))) {
		perror("modify_ldt");
		/* Do not strand the other participants at the barrier on failure. */
		exit(1);
	}
	__asm__ volatile("movw %0,%%fs" :: "rm"(fs) : "memory");
	tls = marker;
	printf("ia32 migrate thread=%u tid=%ld gs_base=%#lx fs_base=%#lx\n",
		id, syscall(SYS_gettid), (unsigned long)self,
		(unsigned long)(uintptr_t)&marker);
	fflush(stdout);
	pthread_barrier_wait(&barrier);
	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		int pid;
		__asm__ volatile("int $0x80" : "=a"(pid) : "0"(20) : "memory");
		__asm__ volatile("movl %%gs:0,%0; movl %%fs:0,%1"
			: "=r"(read_gs), "=r"(read_fs));
		if (pid <= 0 || read_gs != self || read_fs != marker || tls != marker)
			failures++;
		if ((++iterations & 31) == 0)
			usleep(1000);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (now.tv_sec - start.tv_sec < (long)seconds);
	__asm__ volatile("movw %0,%%fs" :: "rm"(saved_fs) : "memory");
	printf("ia32 migrate result thread=%u iterations=%u failures=%u\n",
		id, iterations, failures);
	return (void *)(uintptr_t)(failures != 0 || iterations < 100);
}

int main(int argc, char **argv)
{
	pthread_t threads[THREADS];
	int failed = 0;
	if (argc == 2) {
		unsigned long n = strtoul(argv[1], NULL, 10);
		if (!n || n > 300)
			return 2;
		seconds = n;
	}
	if (pthread_barrier_init(&barrier, NULL, THREADS))
		return 1;
	for (uintptr_t i = 0; i < THREADS; i++)
		if (pthread_create(&threads[i], NULL, worker, (void *)i))
			exit(1);
	for (unsigned i = 0; i < THREADS; i++) {
		void *result;
		if (pthread_join(threads[i], &result) || result)
			failed = 1;
	}
	pthread_barrier_destroy(&barrier);
	puts(failed ? "ia32 TLS migration FAIL" : "ia32 TLS migration PASS");
	return failed;
}
