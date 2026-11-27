/*
 * clone_try.c - what the guest sees when the core refuses native thread / process creation (LKL_CTL_TEST_PROCFAIL, test blobs).
 *
 *   ./clone_try <rounds>     each round: pthread_create + join one thread, then fork + waitpid one child (exit 0).
 *   prints {"rounds":N,"thread_fail":a,"thread_errno":e,"fork_fail":b,"fork_errno":e,"thread_ok":c,"fork_ok":d,"alive":1}
 * Failures are EXPECTED while a step is armed (EAGAIN or ENOMEM); the program must keep running, never hang, and every success must be a working task.
 * Exit 0 when it finishes; the HOST side checks that the core is still RUNNING afterwards.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static void *worker(void *arg)
{
	(void)arg;
	return NULL;
}

int main(int argc, char **argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 20, tf = 0, ff = 0, to = 0, fo = 0, te = 0, fe = 0;

	for (int i = 0; i < rounds; i++) {
		pthread_t t;
		int e = pthread_create(&t, NULL, worker, NULL);

		if (e) {
			tf++;
			te = e;
		} else {
			pthread_join(t, NULL);
			to++;
		}
		pid_t p = fork();

		if (p < 0) {
			ff++;
			fe = errno;
		} else if (p == 0) {
			_exit(0);
		} else {
			int st = 0;

			if (waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0)
				fo++;
			else
				ff++;
		}
	}
	printf("{\"rounds\":%d,\"thread_fail\":%d,\"thread_errno\":%d,\"fork_fail\":%d,\"fork_errno\":%d,\"thread_ok\":%d,\"fork_ok\":%d,\"alive\":1}\n", rounds, tf, te, ff, fe, to, fo);
	return 0;
}
