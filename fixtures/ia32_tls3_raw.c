/* ia32_tls3_raw.c: the three Linux TLS entries with NO libc (so no entry is taken by glibc's own %gs): set_thread_area(-1) gives 12, 13, 14 in that order, a fourth fails ESRCH, a cleared
 * entry is taken again by the next -1, every selector 0x63 / 0x6b / 0x73 loads into %fs AND %gs and reads its own base, get_thread_area returns what was set, an entry that was never set
 * reads back empty, entries 11 / 15 are EINVAL.  Build: gcc -m32 -O1 -static -nostdlib -fno-stack-protector -fno-pic -no-pie -o ia32_tls3_raw ia32_tls3_raw.c ; exit 0 = all ok.
 * Passes on x86-64 Linux with IA32 emulation (the reference). */
typedef unsigned int u32;
struct user_desc { u32 entry_number, base_addr, limit, flags; };	/* flags: seg_32bit:1 contents:2 read_exec_only:1 limit_in_pages:1 seg_not_present:1 useable:1 */
#define F_32 1u
#define F_PAGES (1u << 4)
#define F_NP (1u << 5)
#define F_RO (1u << 3)
#define F_USE (1u << 6)

static long sc3(long n, long a, long b, long c)
{
	long r;
	__asm__ volatile("int $0x80" : "=a"(r) : "0"(n), "b"(a), "c"(b), "d"(c) : "memory");
	return r;
}
static void wr(const char *s) { u32 n = 0; while (s[n]) n++; sc3(4, 1, (long)s, n); }
static void wnum(unsigned long v) { char b[12]; int i = 11; b[11] = 0; do { b[--i] = '0' + v % 10; v /= 10; } while (v); wr(b + i); }
static int failures, checks;
static void check(int ok, const char *what) { checks++; if (!ok) failures++; wr(ok ? "ok   " : "FAIL "); wr(what); wr("\n"); }
static long sta(struct user_desc *d) { return sc3(243, (long)d, 0, 0); }
static long gta(struct user_desc *d) { return sc3(244, (long)d, 0, 0); }

static u32 marker[4] = { 0xA0A0A001, 0xB0B0B002, 0xC0C0C003, 0xD0D0D004 };
static u32 sel_of_entry(u32 e) { return e * 8 + 3; }
static void mk(struct user_desc *d, u32 entry, const void *base, u32 limit, u32 flags) { d->entry_number = entry; d->base_addr = (u32)(unsigned long)base; d->limit = limit; d->flags = flags; }
static void clr(u32 e) { struct user_desc d; mk(&d, e, 0, 0, F_NP | F_RO); sta(&d); }

static u32 via_fs(u32 sel) { u32 v; __asm__ volatile("movw %w1,%%fs\n\tmovl %%fs:0,%0\n\tmovw %w2,%%fs" : "=r"(v) : "r"(sel), "r"(0) : "memory"); return v; }
static u32 via_gs(u32 sel) { u32 v; __asm__ volatile("movw %w1,%%gs\n\tmovl %%gs:0,%0\n\tmovw %w2,%%gs" : "=r"(v) : "r"(sel), "r"(0) : "memory"); return v; }

void _start(void)
{
	struct user_desc d[4], e; u32 i;

	for (i = 0; i < 3; i++) {
		mk(&d[i], 0xffffffffu, &marker[i], 0xfffff, F_32 | F_PAGES | F_USE);
		check(sta(&d[i]) == 0 && d[i].entry_number == 12 + i, "set_thread_area(-1) returns the next free entry in order (12, 13, 14)");
	}
	mk(&d[3], 0xffffffffu, &marker[3], 0xfffff, F_32 | F_PAGES);
	check(sta(&d[3]) == -3, "a fourth -1 fails with ESRCH");
	for (i = 0; i < 3; i++) {
		check(via_fs(sel_of_entry(12 + i)) == marker[i], "%fs selector (entry*8+3) reads the entry's own base");
		check(via_gs(sel_of_entry(12 + i)) == marker[i], "%gs selector (entry*8+3) reads the entry's own base");
	}
	for (i = 0; i < 3; i++) {
		e.entry_number = 12 + i;
		check(gta(&e) == 0 && e.base_addr == (u32)(unsigned long)&marker[i] && e.limit == 0xfffff && (e.flags & (F_32 | F_PAGES)) == (F_32 | F_PAGES), "get_thread_area returns the descriptor");
	}
	clr(13);
	e.entry_number = 13; e.base_addr = 0xdead; e.limit = 0xdead; e.flags = 0xff;
	check(gta(&e) == 0 && e.base_addr == 0 && e.limit == 0 && (e.flags & F_32) == 0, "a cleared entry reads back empty");
	mk(&d[0], 0xffffffffu, &marker[3], 0xfffff, F_32 | F_PAGES);
	check(sta(&d[0]) == 0 && d[0].entry_number == 13, "the next -1 takes the cleared entry 13");
	check(via_fs(sel_of_entry(13)) == marker[3] && via_gs(sel_of_entry(13)) == marker[3], "and its selector reads the new base");
	e.entry_number = 11;
	check(gta(&e) == -22, "get_thread_area(11) EINVAL");
	e.entry_number = 15;
	check(gta(&e) == -22, "get_thread_area(15) EINVAL");
	mk(&d[0], 11, marker, 0xfffff, F_32 | F_PAGES);
	check(sta(&d[0]) == -22, "set_thread_area(11) EINVAL");
	mk(&d[0], 15, marker, 0xfffff, F_32 | F_PAGES);
	check(sta(&d[0]) == -22, "set_thread_area(15) EINVAL");
	wr("ia32_tls3_raw "); wr(failures ? "FAIL (" : "ok ("); wnum(checks); wr(" checks)\n");
	sc3(1, failures != 0, 0, 0);
	for (;;) ;
}
