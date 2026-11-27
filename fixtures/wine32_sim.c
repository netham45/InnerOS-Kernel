/* Stock Wine 11.0 selector/transition proof, no Wine modifications required.
 * gcc -static -O2 -fno-stack-protector -fcf-protection=none -Wall -Wextra -o /tmp/wine32_sim fixtures/wine32_sim.c -pthread
 * The .code32 and return blobs are copied below 4 GiB. No LDT replacement
 * or selector translation is used. Exit 77 means an unavailable capability.
 * Signals run on an alternate stack; raw arch_prctl restores libc TLS before
 * any libc use. Busy threads inherit a blocked SIGALRM mask so the interval
 * timer targets the compat runner. Each worker uses a distinct low TEB/stack.
 * all also runs the two-second competition storm; compat SECONDS selects it.
 * Negative tests use siglongjmp, never instruction decoding or RIP adjustment.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

struct state {
    uint32_t marker, pad;
    uint32_t entry; uint16_t cs, pad2;
    uint32_t ret; uint16_t cs64, pad3;
    uint64_t rsp, tls;
    volatile uint32_t loops, bad, stop;
    uint32_t iterations;
    unsigned char reserved[88];
    uint16_t fs;
};
_Static_assert(offsetof(struct state, fs) == 144, "assembly layout");
static uint16_t fs_sel, cs64, ss64;
static uint64_t main_tls;
static int failed, skipped;
static volatile sig_atomic_t armed, caught;
static sigjmp_buf escape;
static volatile unsigned long signals_seen, compat_signals, frame_bad;
static unsigned signal_cs;
static uint64_t deadline;
static unsigned char *code;
extern char w32[], w32_end[], back64[], back64_end[], enter_begin[], enter_end[];
extern int alloc_fs(int, void *);
extern unsigned transition(struct state *, int, int);

__asm__(
".text\n.globl alloc_fs\nalloc_fs:\n"
" push %rbx\n push %r12\n mov %rsp,%r12\n movl 4(%rsi),%esp\n"
" subl $0x20,%esp\n movl %edi,(%rsp)\n movl %esi,4(%rsp)\n"
" movl $-1,8(%rsp)\n movl $0x41,12(%rsp)\n movl %esp,%ebx\n movl $0xf3,%eax\n int $0x80\n"
" test %eax,%eax\n js 1f\n movl (%rsp),%eax\n leal 3(,%eax,8),%eax\n"
"1: mov %r12,%rsp\n pop %r12\n pop %rbx\n ret\n"
".globl transition\ntransition:\n push %rbp\n push %rbx\n push %r12\n push %r13\n push %r14\n push %r15\n"
" mov %rdi,%r12\n mov %rdi,%r13\n mov %rdi,%rbp\n mov %rsp,24(%r12)\n"
".globl enter_begin\nenter_begin:\n"
" movw %ss,%ax\n mov %ax,%ds\n mov %ax,%es\n"
" cmpl $1,%edx\n je 2f\n cmpl $2,%edx\n je 3f\n"
" movw 144(%r13),%ax\n testw %ax,%ax\n jz 4f\n movw %ax,%fs\n jmp 4f\n"
"2: movw 144(%r13),%dx\n testw %dx,%dx\n jz 4f\n movw %dx,%fs\n jmp 4f\n"
"3: .byte 0x41,0x8e,0xa5,0x90,0,0,0\n"
"4: cmpl $2,%esi\n je 7f\n cmpl $1,%esi\n je 5f\n"
" movq 8(%r12),%rax\n push %rax\n leaq 65520(%r12),%r14\n xchgq %r14,%rsp\n .byte 0x41,0xff,0x2e\n"
"5: xor %eax,%eax\n movw %ss,%ax\n push %rax\n leaq 65520(%r12),%rax\n push %rax\n pushfq\n"
" movzwq 12(%r12),%rax\n push %rax\n movl 8(%r12),%eax\n push %rax\n iretq\n"
"7: movl %fs:0,%ebx\n jmp 8f\n"
".globl transition_return\ntransition_return:\n movl 40(%r12),%ebx\n"
"8: movl $158,%eax\n movl $0x1002,%edi\n movq 32(%r12),%rsi\n syscall\n mov %ebx,%eax\n"
".globl enter_end\nenter_end:\n pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbx\n pop %rbp\n ret\n"
".code32\n.globl w32\nw32:\n xor %ecx,%ecx\n"
"1: movl %fs:0,%eax\n cmpl 0(%ebp),%eax\n je 2f\n incl 44(%ebp)\n"
"2: add $7,%eax\n sub $7,%eax\n inc %ecx\n cmpl $0,48(%ebp)\n jne 3f\n cmpl $0,52(%ebp)\n je 1b\n cmpl 52(%ebp),%ecx\n jne 1b\n"
"3: movl %ecx,40(%ebp)\n ljmp *16(%ebp)\n.globl w32_end\nw32_end:\n"
".code64\n.globl back64\nback64:\n movq 24(%r12),%rsp\n movabs $transition_return,%rax\n jmp *%rax\n"
".globl back64_end\nback64_end:\n");

static long raw(long n, long a, long b)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "0"(n), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return r;
}
static void result(const char *label, int ok, uint64_t loops, uint64_t bad)
{
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"scenario\",\"label\":\"%s\",\"ok\":%s,\"loops\":%"PRIu64",\"signals_in_compat\":%lu,\"signals\":%lu,\"signal_cs\":%u,\"frame_mismatches\":%lu,\"mismatches\":%"PRIu64",\"signal\":%d,\"fs_sel\":%u,\"cs_sel\":35}\n", label, ok ? "true" : "false", loops, compat_signals, signals_seen, signal_cs, frame_bad, bad, caught, fs_sel);
    if (!ok) failed = 1;
    signals_seen=compat_signals=frame_bad=signal_cs=0;
}
static uint64_t now(void)
{
    struct timespec ts;
    raw(SYS_clock_gettime, CLOCK_MONOTONIC, (long)&ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static void handler(int sig, siginfo_t *info, void *v)
{
    ucontext_t *u = v;
    uintptr_t ip = u->uc_mcontext.gregs[REG_RIP];
    uint16_t oldfs;
    __asm__ volatile("movw %%fs,%0" : "=r"(oldfs));
    int special = (ip >= (uintptr_t)enter_begin && ip < (uintptr_t)enter_end) ||
                  (ip >= (uintptr_t)code && ip < (uintptr_t)code + 8192);
    struct state *s = special ? (void *)(uintptr_t)u->uc_mcontext.gregs[REG_R12] : NULL;
    raw(SYS_arch_prctl, 0x1002, s ? s->tls : main_tls);
    (void)info;
    if (sig != SIGALRM) {
        if (armed) { caught = sig; siglongjmp(escape, 1); }
        _exit(128 + sig);
    }
    signals_seen++;
    if ((u->uc_mcontext.gregs[REG_CSGSFS] & 0xffff) == 0x23) {
        compat_signals++;
        signal_cs = u->uc_mcontext.gregs[REG_CSGSFS] & 0xffff;
        oldfs = fs_sel;
        if (!s || ip < (uintptr_t)code || ip >= (uintptr_t)code + (w32_end-w32)) frame_bad++;
        if (s && now() >= deadline) s->stop = 1;
    } else if (ip >= (uintptr_t)code && ip < (uintptr_t)code + (w32_end-w32)) frame_bad++;
    if (special && oldfs) __asm__ volatile("movw %0,%%fs" :: "r"(oldfs));
}
static struct state *new_state(unsigned marker)
{
    struct state *s = mmap(NULL, 65536, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT, -1, 0);
    if (s == MAP_FAILED) { perror("mmap state"); exit(1); }
    s->marker = marker;
    s->pad = (uintptr_t)s + 65520; /* Wine TEB StackBase at +4 */
    s->entry = (uintptr_t)code; s->cs = 0x23;
    s->ret = (uintptr_t)code + 4096; s->cs64 = cs64;
    raw(SYS_arch_prctl, 0x1003, (long)&s->tls);
    s->iterations = 1000000; s->fs = fs_sel;
    return s;
}
static int allocate(struct state *s, int entry)
{
    return alloc_fs(entry, s);
}
static int guarded(struct state *s, int mode, int form)
{
    caught = 0;
    if (!sigsetjmp(escape, 1)) { armed = 1; transition(s, mode, form); }
    armed = 0;
    return caught;
}
static void *busy(void *unused)
{
    (void)unused;
    for (;;) { pthread_testcancel(); for (unsigned i=0;i<10000;i++) __asm__ volatile(""); }
    return NULL;
}
static pthread_t *competition(unsigned *n)
{
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    *n = cpus > 0 ? (unsigned)cpus * 2 : 2;
    pthread_t *t = calloc(*n, sizeof(*t));
    if (!t) { perror("calloc"); exit(1); }
    unsigned made = 0;
    sigset_t blocked, previous;
    sigemptyset(&blocked); sigaddset(&blocked, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    for (; made < *n; made++) if (pthread_create(t+made,NULL,busy,NULL)) break;
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (made != *n) failed = 1;
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"competition\",\"requested\":%u,\"started\":%u}\n", *n, made);
    *n = made;
    return t;
}
static void stop_competition(pthread_t *t, unsigned n)
{
    for (unsigned i=0;i<n;i++) pthread_cancel(t[i]);
    for (unsigned i=0;i<n;i++) pthread_join(t[i],NULL);
    free(t);
}
struct thread_result { uint64_t loops, bad; int alloc; };
static void *worker(void *arg)
{
    struct thread_result *r = arg;
    struct state *s = new_state(0x57490000u ^ (uint32_t)(uintptr_t)r);
    r->alloc = allocate(s, fs_sel >> 3);
    if (r->alloc == fs_sel) for (unsigned i=0;i<100;i++) {
        s->loops = s->bad = 0; s->iterations = 20000;
        transition(s, i & 1, i % 3);
        r->loops += s->loops; r->bad += s->bad;
        sched_yield();
    }
    munmap(s,65536);
    return NULL;
}
static void threads(void)
{
    pthread_t t[4]; struct thread_result r[4] = {{0}};
    unsigned n; pthread_t *load = competition(&n);
    unsigned made = 0;
    for (;made<4;made++) if (pthread_create(t+made,NULL,worker,r+made)) break;
    uint64_t loops=0,bad=0; int ok=made==4;
    for (unsigned i=0;i<made;i++) { pthread_join(t[i],NULL); loops+=r[i].loops; bad+=r[i].bad; if(r[i].alloc!=fs_sel)ok=0; }
    stop_competition(load,n);
    result("threads",ok && !bad && loops==8000000,loops,bad);
}
static void storm(struct state *s, unsigned seconds, int compete)
{
    unsigned n=0; pthread_t *load = compete ? competition(&n) : NULL;
    struct itimerval on={{0,1000},{0,1000}}, off={{0,0},{0,0}};
    s->stop=s->loops=s->bad=0; s->iterations=0;
    signals_seen=compat_signals=frame_bad=0;
    deadline=now()+(uint64_t)seconds*1000000000;
    setitimer(ITIMER_REAL,&on,NULL);
    int fault=guarded(s,0,2);
    setitimer(ITIMER_REAL,&off,NULL);
    if(load)stop_competition(load,n);
    result(compete ? "compat" : "signals",!fault && s->loops && !s->bad && compat_signals && !frame_bad,s->loops,s->bad);
}
int main(int argc,char **argv)
{
    const char *mode=argc>1?argv[1]:"all";
    int all=!strcmp(mode,"all");
    if (!all && strcmp(mode,"alloc") && strcmp(mode,"ljmp") && strcmp(mode,"iretq") && strcmp(mode,"fsload") && strcmp(mode,"signals") && strcmp(mode,"threads") && strcmp(mode,"negative") && strcmp(mode,"compat") && strcmp(mode,"bench")) return 2;
    setvbuf(stdout,NULL,_IOLBF,0);
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"ready\",\"pid\":%d}\n",getpid());
    raw(SYS_arch_prctl,0x1003,(long)&main_tls);
    __asm__ volatile("movw %%cs,%0; movw %%ss,%1":"=m"(cs64),"=m"(ss64));
    code=mmap(NULL,8192,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    if(code==MAP_FAILED) { perror("mmap code"); return 1; }
    memcpy(code,w32,w32_end-w32); memcpy(code+4096,back64,back64_end-back64);
    stack_t alt={.ss_sp=mmap(NULL,65536,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0),.ss_size=65536};
    if(alt.ss_sp==MAP_FAILED || sigaltstack(&alt,NULL)) { perror("sigaltstack"); return 1; }
    struct sigaction sa={.sa_sigaction=handler,.sa_flags=SA_SIGINFO|SA_ONSTACK};
    sigemptyset(&sa.sa_mask); sigaction(SIGSEGV,&sa,NULL); sigaction(SIGBUS,&sa,NULL); sigaction(SIGILL,&sa,NULL); sigaction(SIGALRM,&sa,NULL);
    struct state *s=new_state(0x57494e45);
    int sel=allocate(s,-1);
    if(sel<0) {
        printf("{\"fixture\":\"wine32_sim\",\"event\":\"scenario\",\"label\":\"alloc\",\"ok\":false,\"skipped\":true,\"reason\":\"int80 set_thread_area unavailable\",\"errno\":%d}\n",-sel);
        skipped=1; goto done;
    }
    fs_sel=sel; s->fs=sel;
    if(all || !strcmp(mode,"alloc")) {
        int again=allocate(s,fs_sel>>3);
        result("alloc",sel==0x63 && again==sel,0,0);
    }
    if(all || !strcmp(mode,"fsload")) for(int f=0;f<3;f++) {
        static const char *labels[]={"fsload-ax","fsload-dx","fsload-memory"};
        caught=0; unsigned marker=0;
        if(!sigsetjmp(escape,1)) { armed=1; marker=transition(s,2,f); }
        armed=0; result(labels[f],!caught && marker==s->marker,1,marker!=s->marker);
    }
    if(all || !strcmp(mode,"ljmp") || !strcmp(mode,"iretq") || !strcmp(mode,"signals") || !strcmp(mode,"threads") || !strcmp(mode,"compat") || !strcmp(mode,"bench")) {
        int fault=guarded(s,0,0);
        if(fault) {
            printf("{\"fixture\":\"wine32_sim\",\"event\":\"scenario\",\"label\":\"compat-capability\",\"ok\":false,\"skipped\":true,\"reason\":\"0x23 transition fault\",\"signal\":%d}\n",fault);
            skipped=1; goto negative;
        }
        if(all || !strcmp(mode,"ljmp")) result("ljmp",s->loops==s->iterations && !s->bad,s->loops,s->bad);
        if(all || !strcmp(mode,"iretq")) { s->loops=s->bad=0; fault=guarded(s,1,2); result("iretq",!fault && s->loops==s->iterations && !s->bad,s->loops,s->bad); }
        if(all || !strcmp(mode,"signals")) storm(s,1,0);
        if(all || !strcmp(mode,"threads")) threads();
        if(all || !strcmp(mode,"compat")) storm(s,argc>2?(unsigned)strtoul(argv[2],NULL,10):2,1);
        if(!strcmp(mode,"bench")) {
            /* cost of one round trip: 64-bit mode -> compat mode (ljmp, iretq, or only the %fs load) -> back by ljmp to the run-time cs64 + raw arch_prctl.  Under LKL each
             * of the first two contains TWO emulated #GP (the %fs load and the far transfer), the third one. */
            static const char *names[]={"ljmp","iretq","fsload"};
            unsigned n=argc>2?(unsigned)strtoul(argv[2],NULL,10):20000;
            for(int m=0;m<3;m++) {
                uint64_t t0,t1; s->iterations=1;
                for(unsigned w=0;w<200;w++) transition(s,m,m==2?0:(m==1?2:0));        /* warm up */
                t0=now();
                for(unsigned k=0;k<n;k++) transition(s,m,m==2?0:(m==1?2:0));
                t1=now();
                printf("{\"fixture\":\"wine32_sim\",\"event\":\"bench\",\"form\":\"%s\",\"calls\":%u,\"ns_per_call\":%llu}\n",names[m],n,(unsigned long long)((t1-t0)/n));
            }
        }
    }
negative:
    if(all || !strcmp(mode,"negative")) {
        s->fs=0x1f8; int f=guarded(s,2,0); result("negative-fs",f==SIGSEGV,0,0); s->fs=fs_sel;
        s->cs=0x1b; f=guarded(s,0,0); result("negative-ljmp",f==SIGSEGV,0,0);
        f=guarded(s,1,2); result("negative-iretq",f==SIGSEGV,0,0); s->cs=0x23;
    }
done:
    printf("{\"fixture\":\"wine32_sim\",\"event\":\"done\",\"ok\":%s,\"skipped\":%s}\n",failed||skipped?"false":"true",skipped?"true":"false");
    return failed?1:skipped?77:0;
}
