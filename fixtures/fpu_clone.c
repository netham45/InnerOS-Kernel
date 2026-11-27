/* fpu_clone.c: a thread's xmm/ymm registers must survive its own clone() (the kernel pulls the parent's FPU state to give the child its image) and the child must start with
 * exactly the parent's vector state (Linux semantics).  Workers load unique per-iteration patterns into xmm0-15 (ymm0-15 with AVX; xmm6/7/11 zero inside a live state),
 * issue a raw clone(CLONE_VM|CLONE_THREAD|...) with the registers live, and compare: the parent's registers right after the syscall, and the child's registers captured by its
 * first instructions.  usage: fpu_clone [threads=4] [seconds=15]; exit 0 = no mismatch.  gcc -O2 -static -pthread */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile int stop, have_avx; static unsigned long long iters, bad_parent, bad_child;
struct slot { uint8_t in[16][32]; uint8_t par[16][32]; uint8_t chi[16][32]; volatile int child_done; };
static uint64_t mix(uint64_t x) { x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33; return x; }
long fc_clone(struct slot *s, void *stack_top, int avx);
#define FLAGS "0x50f00"   /* CLONE_VM(0x100)|FS(0x200)|FILES(0x400)|SIGHAND(0x800)|THREAD(0x10000)|SYSVSEM(0x40000) */
#define LOAD_STORE(op, reg, off) op " " #off "(%r12), %" reg "\n\t"
__asm__(
	".text\n.globl fc_clone\n.type fc_clone,@function\nfc_clone:\n"
	"	push %r12\n	push %r13\n	push %rbx\n"
	"	mov %rdi, %r12\n	mov %rsi, %r13\n	mov %edx, %ebx\n"
	"	test %ebx, %ebx\n	jz 1f\n"
#define V(i) "	vmovups " #i "*32(%r12), %ymm" #i "\n"
	V(0) V(1) V(2) V(3) V(4) V(5) V(6) V(7) V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15)
#undef V
	"	jmp 2f\n1:\n"
#define V(i) "	movups " #i "*32(%r12), %xmm" #i "\n"
	V(0) V(1) V(2) V(3) V(4) V(5) V(6) V(7) V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15)
#undef V
	"2:	mov $56, %eax\n	mov $0x50f00, %edi\n	mov %r13, %rsi\n	xor %edx, %edx\n	xor %r10d, %r10d\n	xor %r8d, %r8d\n"
	"	syscall\n	test %rax, %rax\n	jz 5f\n"
	/* parent: capture */
	"	test %ebx, %ebx\n	jz 3f\n"
#define V(i) "	vmovups %ymm" #i ", (512+" #i "*32)(%r12)\n"
	V(0) V(1) V(2) V(3) V(4) V(5) V(6) V(7) V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15)
#undef V
	"	jmp 4f\n3:\n"
#define V(i) "	movups %xmm" #i ", (512+" #i "*32)(%r12)\n"
	V(0) V(1) V(2) V(3) V(4) V(5) V(6) V(7) V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15)
#undef V
	"4:	pop %rbx\n	pop %r13\n	pop %r12\n	ret\n"
	/* child: capture then exit */
	"5:	test %ebx, %ebx\n	jz 7f\n"
#define V(i) "	vmovups %ymm" #i ", (1024+" #i "*32)(%r12)\n"
	V(0) V(1) V(2) V(3) V(4) V(5) V(6) V(7) V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15)
#undef V
	"	jmp 6f\n7:\n"
#define V(i) "	movups %xmm" #i ", (1024+" #i "*32)(%r12)\n"
	V(0) V(1) V(2) V(3) V(4) V(5) V(6) V(7) V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15)
#undef V
	"6:	movl $1, 1536(%r12)\n	mov $60, %eax\n	xor %edi, %edi\n	syscall\n");

static void *worker(void *arg)
{
	uint64_t seed = mix((uintptr_t)arg + 1) ^ (uint64_t)time(NULL);
	struct slot *s = aligned_alloc(64, sizeof *s);
	uint8_t *stk = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	size_t w = have_avx ? 32 : 16;
	while (!stop) {
		memset(s, 0, sizeof *s);
		for (int i = 0; i < 16; i++) {
			uint64_t *q = (uint64_t *)s->in[i];
			for (int j = 0; j < 4; j++) q[j] = (i == 6 || i == 7 || i == 11) ? 0 : mix(seed + i * 7 + j);
			if (!have_avx) q[2] = q[3] = 0;
		}
		seed++;
		long r = fc_clone(s, stk + (1 << 16) - 64, have_avx);
		if (r < 0) { fprintf(stderr, "clone failed: %ld\n", r); break; }
		for (int spin = 0; spin < 2000000 && !s->child_done; spin++) __asm__ volatile("pause");
		for (int i = 0; i < 16; i++) {
			if (memcmp(s->in[i], s->par[i], w)) { if (__atomic_add_fetch(&bad_parent, 1, __ATOMIC_RELAXED) < 4) fprintf(stderr, "PARENT xmm%d changed across clone: %016llx%016llx -> %016llx%016llx\n", i, (unsigned long long)((uint64_t *)s->in[i])[1], (unsigned long long)((uint64_t *)s->in[i])[0], (unsigned long long)((uint64_t *)s->par[i])[1], (unsigned long long)((uint64_t *)s->par[i])[0]); }
			if (s->child_done && memcmp(s->in[i], s->chi[i], w)) { if (__atomic_add_fetch(&bad_child, 1, __ATOMIC_RELAXED) < 4) fprintf(stderr, "CHILD xmm%d differs from the parent's at clone: %016llx%016llx vs %016llx%016llx\n", i, (unsigned long long)((uint64_t *)s->chi[i])[1], (unsigned long long)((uint64_t *)s->chi[i])[0], (unsigned long long)((uint64_t *)s->in[i])[1], (unsigned long long)((uint64_t *)s->in[i])[0]); }
		}
		iters++;
		usleep(200);   /* let the child exit before its stack is reused */
	}
	return 0;
}

int main(int argc, char **argv)
{
	int n = argc > 1 ? atoi(argv[1]) : 4, secs = argc > 2 ? atoi(argv[2]) : 15; pthread_t t[32];
	unsigned a, b, c, d;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
	if ((c & (1u << 28)) && (c & (1u << 27))) { unsigned lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); have_avx = (lo & 6) == 6; }
	for (int i = 0; i < n; i++) pthread_create(&t[i], 0, worker, (void *)(intptr_t)i);
	sleep(secs); stop = 1;
	for (int i = 0; i < n; i++) pthread_join(t[i], 0);
	printf("avx=%d clones %llu parent-register mismatches %llu child-register mismatches %llu\n%s\n", have_avx, iters, bad_parent, bad_child, (bad_parent || bad_child) ? "fpu_clone FAIL" : "fpu_clone ok");
	return (bad_parent || bad_child) ? 1 : 0;
}
