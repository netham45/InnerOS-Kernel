// SPDX-License-Identifier: GPL-2.0
/*
 * vcpu_proc.c - the CPU topology the guest sees for its N virtual CPUs (asm/vcpu.h): /proc/cpuinfo and /sys/devices/system/cpu/cpuN/{online,topology,cache}.
 *
 * The topology and cache data comes from the CPUID instruction (it runs natively), read once at boot.
 * Logical Linux CPU devices reuse this reporting view; the remaining devices are synthetic. Every virtual CPU is one core of
 * one package (siblings == cpu cores == N, no SMT), core id / apicid = the CPU number.  The sysfs root files (online, possible, present, kernel_max) are
 * the overlay of drivers/base/cpu.c; the aggregate-split /proc/stat is the overlay of fs/proc/stat.c; Cpus_allowed is fs/proc/array.c.
 *
 * Layout follows the x86 Linux output byte for byte (arch/x86/kernel/cpu/proc.c, drivers/base/cacheinfo.c, arch/x86/kernel/cpu/topology_common.c).
 */
#include <linux/bitmap.h>
#include <linux/cpu.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <asm/vcpu.h>
#include <asm/vcpu_cache.h>

static void vp_cpuid(u32 leaf, u32 subleaf, u32 *a, u32 *b, u32 *c, u32 *d)
{
	asm volatile("cpuid" : "=a" (*a), "=b" (*b), "=c" (*c), "=d" (*d) :
		     "0" (leaf), "2" (subleaf));
}

static u64 vp_rdtsc(void)
{
	u32 low, high;

	asm volatile("rdtsc" : "=a" (low), "=d" (high));
	return ((u64)high << 32) | low;
}

/* Feature words in the order Linux prints them in /proc/cpuinfo "flags". */
enum {
	W_1EDX,		/* CPUID.1:EDX */
	W_81EDX,	/* CPUID.80000001:EDX */
	W_SYN,		/* Linux-synthesized, bits below */
	W_1ECX,		/* CPUID.1:ECX */
	W_81ECX,	/* CPUID.80000001:ECX */
	W_7EBX,		/* CPUID.7.0:EBX */
	W_7ECX,		/* CPUID.7.0:ECX */
	W_7EDX,		/* CPUID.7.0:EDX */
	W_71EAX,	/* CPUID.7.1:EAX */
	W_D1EAX,	/* CPUID.D.1:EAX */
	W_88EBX,	/* CPUID.80000008:EBX */
	W_NR
};

#define SYN_CONSTANT_TSC	0
#define SYN_REP_GOOD		1
#define SYN_NOPL		2
#define SYN_NONSTOP_TSC		3
#define SYN_CPUID		4

static const char *const names_1edx[32] = {
	[0] = "fpu", [1] = "vme", [2] = "de", [3] = "pse", [4] = "tsc", [5] = "msr", [6] = "pae", [7] = "mce",
	[8] = "cx8", [9] = "apic", [11] = "sep", [12] = "mtrr", [13] = "pge", [14] = "mca", [15] = "cmov",
	[16] = "pat", [17] = "pse36", [18] = "pn", [19] = "clflush", [21] = "dts", [22] = "acpi", [23] = "mmx",
	[24] = "fxsr", [25] = "sse", [26] = "sse2", [27] = "ss", [28] = "ht", [29] = "tm", [30] = "ia64", [31] = "pbe",
};

static const char *const names_81edx[32] = {
	[11] = "syscall", [19] = "mp", [20] = "nx", [22] = "mmxext", [25] = "fxsr_opt", [26] = "pdpe1gb",
	[27] = "rdtscp", [29] = "lm", [30] = "3dnowext", [31] = "3dnow",
};

static const char *const names_syn[32] = {
	[SYN_CONSTANT_TSC] = "constant_tsc", [SYN_REP_GOOD] = "rep_good", [SYN_NOPL] = "nopl",
	[SYN_NONSTOP_TSC] = "nonstop_tsc", [SYN_CPUID] = "cpuid",
};

static const char *const names_1ecx[32] = {
	[0] = "pni", [1] = "pclmulqdq", [2] = "dtes64", [3] = "monitor", [4] = "ds_cpl", [5] = "vmx", [6] = "smx",
	[7] = "est", [8] = "tm2", [9] = "ssse3", [10] = "cid", [11] = "sdbg", [12] = "fma", [13] = "cx16",
	[14] = "xtpr", [15] = "pdcm", [17] = "pcid", [18] = "dca", [19] = "sse4_1", [20] = "sse4_2", [21] = "x2apic",
	[22] = "movbe", [23] = "popcnt", [24] = "tsc_deadline_timer", [25] = "aes", [26] = "xsave", [28] = "avx",
	[29] = "f16c", [30] = "rdrand", [31] = "hypervisor",
};

static const char *const names_81ecx[32] = {
	[0] = "lahf_lm", [1] = "cmp_legacy", [2] = "svm", [3] = "extapic", [4] = "cr8_legacy", [5] = "abm",
	[6] = "sse4a", [7] = "misalignsse", [8] = "3dnowprefetch", [9] = "osvw", [10] = "ibs", [11] = "xop",
	[12] = "skinit", [13] = "wdt", [15] = "lwp", [16] = "fma4", [17] = "tce", [19] = "nodeid_msr", [21] = "tbm",
	[22] = "topoext", [23] = "perfctr_core", [24] = "perfctr_nb", [26] = "bpext", [27] = "ptsc",
	[28] = "perfctr_llc", [29] = "mwaitx",
};

static const char *const names_7ebx[32] = {
	[0] = "fsgsbase", [1] = "tsc_adjust", [2] = "sgx", [3] = "bmi1", [4] = "hle", [5] = "avx2", [7] = "smep",
	[8] = "bmi2", [9] = "erms", [10] = "invpcid", [11] = "rtm", [12] = "cqm", [14] = "mpx", [15] = "rdt_a",
	[16] = "avx512f", [17] = "avx512dq", [18] = "rdseed", [19] = "adx", [20] = "smap", [21] = "avx512ifma",
	[23] = "clflushopt", [24] = "clwb", [25] = "intel_pt", [26] = "avx512pf", [27] = "avx512er",
	[28] = "avx512cd", [29] = "sha_ni", [30] = "avx512bw", [31] = "avx512vl",
};

static const char *const names_7ecx[32] = {
	[1] = "avx512vbmi", [2] = "umip", [3] = "pku", [4] = "ospke", [5] = "waitpkg", [6] = "avx512_vbmi2",
	[8] = "gfni", [9] = "vaes", [10] = "vpclmulqdq", [11] = "avx512_vnni", [12] = "avx512_bitalg", [13] = "tme",
	[14] = "avx512_vpopcntdq", [16] = "la57", [22] = "rdpid", [24] = "bus_lock_detect", [25] = "cldemote",
	[27] = "movdiri", [28] = "movdir64b", [29] = "enqcmd", [30] = "sgx_lc",
};

static const char *const names_7edx[32] = {
	[2] = "avx512_4vnniw", [3] = "avx512_4fmaps", [4] = "fsrm", [8] = "avx512_vp2intersect", [10] = "md_clear",
	[14] = "serialize", [16] = "tsxldtrk", [18] = "pconfig", [19] = "arch_lbr", [20] = "ibt", [22] = "amx_bf16",
	[23] = "avx512_fp16", [24] = "amx_tile", [25] = "amx_int8", [26] = "ibrs", [27] = "stibp",
	[28] = "flush_l1d", [29] = "arch_capabilities", [31] = "ssbd",
};

static const char *const names_71eax[32] = {
	[4] = "avx_vnni", [5] = "avx512_bf16", [10] = "fzrm", [11] = "fsrs", [12] = "fsrcs",
};

static const char *const names_d1eax[32] = {
	[0] = "xsaveopt", [1] = "xsavec", [2] = "xgetbv1", [3] = "xsaves", [4] = "xfd",
};

static const char *const names_88ebx[32] = {
	[0] = "clzero", [1] = "irperf", [2] = "xsaveerptr", [4] = "rdpru", [9] = "wbnoinvd", [12] = "ibpb",
	[14] = "ibrs", [15] = "stibp", [24] = "ssbd", [25] = "virt_ssbd", [27] = "cppc",
};

static const char *const *const flag_names[W_NR] = {
	[W_1EDX] = names_1edx, [W_81EDX] = names_81edx, [W_SYN] = names_syn, [W_1ECX] = names_1ecx,
	[W_81ECX] = names_81ecx, [W_7EBX] = names_7ebx, [W_7ECX] = names_7ecx, [W_7EDX] = names_7edx,
	[W_71EAX] = names_71eax, [W_D1EAX] = names_d1eax, [W_88EBX] = names_88ebx,
};

#define VP_CACHES 8

struct vp_cache {
	u8 level;
	u8 type;		/* 1 data, 2 instruction, 3 unified (CPUID leaf 4 encoding) */
	u16 line;
	u16 parts;
	u32 ways;
	u32 sets;
	u32 size_kb;
	u16 sharing;		/* logical CPUs that share it (CPUID leaf 4 / 0x8000001d); 0: not said */
};

static struct {
	char vendor[13];
	char model_name[49];
	u32 family, model, stepping;
	u32 max_leaf;
	u32 flags[W_NR];
	u32 cache_size_kb;
	u32 clflush;
	u32 phys_bits, virt_bits;
	u32 ncache;
	struct vp_cache cache[VP_CACHES];
	u64 tsc_khz_cpuid;	/* 0 when CPUID does not give it */
	u64 tsc0, ns0;		/* boot-time TSC/clock pair for measuring it otherwise */
} vp __ro_after_init;

static void __init vp_cache_legacy_amd(u32 max_ext)
{
	/* CPUID 0x80000005 (L1d/L1i) and 0x80000006 (L2/L3) for AMD CPUs without TOPOEXT; associativity codes per the AMD manual. */
	static const u16 assoc[16] = { 0, 1, 2, 0, 4, 0, 8, 0, 16, 0, 32, 48, 64, 96, 128, 0xffff };
	u32 a, b, c, d;

	if (max_ext >= 0x80000005) {
		vp_cpuid(0x80000005, 0, &a, &b, &c, &d);
		for (int i = 0; i < 2; i++) {
			u32 r = i ? d : c;
			struct vp_cache *ca = &vp.cache[vp.ncache];

			if (!(r >> 24) || !((r >> 16) & 0xff) || !(r & 0xff))
				continue;
			ca->level = 1;
			ca->type = i ? 2 : 1;
			ca->line = r & 0xff;
			ca->parts = 1;
			ca->ways = (r >> 16) & 0xff;
			ca->size_kb = r >> 24;
			ca->sets = ca->size_kb * 1024 / (ca->ways * ca->line);
			vp.ncache++;
		}
	}
	if (max_ext >= 0x80000006) {
		vp_cpuid(0x80000006, 0, &a, &b, &c, &d);
		for (int i = 0; i < 2; i++) {
			u32 size_kb = i ? (d >> 18) * 512 : c >> 16;
			u32 r = i ? d : c;
			u32 ways = assoc[(r >> 12) & 0xf];
			struct vp_cache *ca = &vp.cache[vp.ncache];

			if (!size_kb || !ways || !(r & 0xff))
				continue;
			ca->level = 2 + i;
			ca->type = 3;
			ca->line = r & 0xff;
			ca->parts = 1;
			ca->size_kb = size_kb;
			ca->ways = ways == 0xffff ? size_kb * 1024 / ca->line : ways;
			ca->sets = size_kb * 1024 / (ca->ways * ca->line);
			vp.ncache++;
		}
	}
}

static void __init vp_cache_probe(bool amd, u32 max_ext, u32 ext1_ecx)
{
	u32 leaf, a, b, c, d;

	if (max_ext >= 0x8000001d && (ext1_ecx & (1U << 22)))
		leaf = 0x8000001d;
	else if (!amd && vp.max_leaf >= 4)
		leaf = 4;
	else {
		if (amd)
			vp_cache_legacy_amd(max_ext);
		return;
	}
	for (u32 i = 0; i < VP_CACHES; i++) {
		struct vp_cache *ca = &vp.cache[vp.ncache];
		u64 size;

		vp_cpuid(leaf, i, &a, &b, &c, &d);
		if (!(a & 31))
			break;
		if ((a & 31) > 3)
			continue;
		ca->type = a & 31;
		ca->level = (a >> 5) & 7;
		ca->line = (b & 0xfff) + 1;
		ca->parts = ((b >> 12) & 0x3ff) + 1;
		ca->ways = (b >> 22) + 1;
		ca->sets = c + 1;
		ca->sharing = ((a >> 14) & 0xfff) + 1;
		size = (u64)ca->ways * ca->parts * ca->line * ca->sets;
		ca->size_kb = size >> 10;
		vp.ncache++;
	}
}

static int __init vp_cpuid_collect(void)
{
	u32 a, b, c, d, max_ext, ext1_ecx = 0, xlo = 0, xhi;
	bool amd, invariant = false;
	char *p;

	vp_cpuid(0, 0, &vp.max_leaf, &b, &c, &d);
	memcpy(vp.vendor, &b, 4);
	memcpy(vp.vendor + 4, &d, 4);
	memcpy(vp.vendor + 8, &c, 4);
	vp.vendor[12] = 0;
	amd = b == 0x68747541 /* "Auth" */ || b == 0x6f677948 /* "Hygo" */;

	vp_cpuid(1, 0, &a, &b, &c, &d);
	vp.family = (a >> 8) & 0xf;
	vp.model = (a >> 4) & 0xf;
	vp.stepping = a & 0xf;
	if (vp.family == 0xf)
		vp.family += (a >> 20) & 0xff;
	if (vp.family >= 6)
		vp.model += ((a >> 16) & 0xf) << 4;
	vp.clflush = ((b >> 8) & 0xff) * 8;
	if (!vp.clflush)
		vp.clflush = 64;
	vp.flags[W_1EDX] = d;
	vp.flags[W_1ECX] = c;
	/* HTT: the package has more than one logical CPU; the siblings are cores here, not SMT threads. */
	if (lkl_vcpu_count() > 1)
		vp.flags[W_1EDX] |= 1U << 28;
	else
		vp.flags[W_1EDX] &= ~(1U << 28);

	vp_cpuid(0x80000000, 0, &max_ext, &b, &c, &d);
	if (max_ext < 0x80000000)
		max_ext = 0;
	if (max_ext >= 0x80000001) {
		vp_cpuid(0x80000001, 0, &a, &b, &c, &d);
		vp.flags[W_81EDX] = d;
		vp.flags[W_81ECX] = ext1_ecx = c;
	}
	if (max_ext >= 0x80000007) {
		vp_cpuid(0x80000007, 0, &a, &b, &c, &d);
		invariant = d & (1U << 8);
	}
	if (max_ext >= 0x80000008) {
		vp_cpuid(0x80000008, 0, &a, &b, &c, &d);
		vp.phys_bits = a & 0xff;
		vp.virt_bits = (a >> 8) & 0xff;
		vp.flags[W_88EBX] = b;
	}
	if (!vp.phys_bits)
		vp.phys_bits = 36;
	if (!vp.virt_bits)
		vp.virt_bits = 48;

	/* Model name: brand string with the leading blanks Intel right-justifies removed. */
	if (max_ext >= 0x80000004) {
		u32 *w = (u32 *)vp.model_name;

		for (u32 i = 0; i < 3; i++) {
			vp_cpuid(0x80000002 + i, 0, &w[i * 4], &w[i * 4 + 1], &w[i * 4 + 2], &w[i * 4 + 3]);
		}
		vp.model_name[48] = 0;
		p = skip_spaces(vp.model_name);
		if (p != vp.model_name)
			memmove(vp.model_name, p, strlen(p) + 1);
	}
	if (!vp.model_name[0])
		strscpy(vp.model_name, "unknown", sizeof(vp.model_name));

	if (vp.max_leaf >= 7) {
		u32 sub_max;

		vp_cpuid(7, 0, &sub_max, &b, &c, &d);
		vp.flags[W_7EBX] = b;
		vp.flags[W_7ECX] = c;
		vp.flags[W_7EDX] = d;
		if (sub_max >= 1) {
			vp_cpuid(7, 1, &a, &b, &c, &d);
			vp.flags[W_71EAX] = a;
		}
	}
	if (vp.max_leaf >= 0xd && (vp.flags[W_1ECX] & (1U << 26))) {
		vp_cpuid(0xd, 1, &a, &b, &c, &d);
		vp.flags[W_D1EAX] = a;
	}

	/* The OS must have enabled the vector state (XCR0) for the flags of the instruction sets that use it to be true. */
	if (vp.flags[W_1ECX] & (1U << 27))
		asm volatile("xgetbv" : "=a" (xlo), "=d" (xhi) : "c" (0));
	if ((xlo & 6) != 6) {
		vp.flags[W_1ECX] &= ~((1U << 12) | (1U << 28) | (1U << 29));
		vp.flags[W_7EBX] &= ~(1U << 5);
		vp.flags[W_7ECX] &= ~((1U << 9) | (1U << 10));
		vp.flags[W_71EAX] &= ~(1U << 4);
	}
	if ((xlo & 0xe6) != 0xe6) {
		vp.flags[W_7EBX] &= ~((1U << 16) | (1U << 17) | (1U << 21) | (1U << 26) | (1U << 27) | (1U << 28) | (1U << 30) | (1U << 31));
		vp.flags[W_7ECX] &= ~((1U << 1) | (1U << 6) | (1U << 11) | (1U << 12) | (1U << 14));
		vp.flags[W_7EDX] &= ~((1U << 2) | (1U << 3) | (1U << 8) | (1U << 23));
		vp.flags[W_71EAX] &= ~(1U << 5);
	}

	vp.flags[W_SYN] = (1U << SYN_REP_GOOD) | (1U << SYN_NOPL) | (1U << SYN_CPUID);
	if (invariant)
		vp.flags[W_SYN] |= (1U << SYN_CONSTANT_TSC) | (1U << SYN_NONSTOP_TSC);

	vp_cache_probe(amd, max_ext, ext1_ecx);
	for (u32 i = 0; i < vp.ncache; i++) {
		struct vp_cache *ca = &vp.cache[i];

		if (ca->type != 3)
			continue;
		/* Intel reports the last-level unified cache, AMD the L2, like Linux's x86_cache_size. */
		if (amd ? ca->level == 2 : ca->level >= 2)
			vp.cache_size_kb = ca->size_kb;
	}

	if (invariant && vp.max_leaf >= 0x15) {
		vp_cpuid(0x15, 0, &a, &b, &c, &d);
		if (a && b && c)
			vp.tsc_khz_cpuid = div_u64((u64)c * b, a) / 1000;
	}
	if (!vp.tsc_khz_cpuid && invariant && vp.max_leaf >= 0x16) {
		vp_cpuid(0x16, 0, &a, &b, &c, &d);
		if (a)
			vp.tsc_khz_cpuid = (u64)a * 1000;
	}
	vp.ns0 = ktime_get_raw_ns();
	vp.tsc0 = vp_rdtsc();
	return 0;
}

/* The TSC rate in kHz: from CPUID when it gives one, else measured since boot against the kernel clock (cached once the window is >= 100 ms). */
static u64 vp_tsc_khz(void)
{
	static u64 measured;
	u64 dns, dtsc, khz;

	if (vp.tsc_khz_cpuid)
		return vp.tsc_khz_cpuid;
	khz = READ_ONCE(measured);
	if (khz)
		return khz;
	dns = ktime_get_raw_ns() - vp.ns0;
	dtsc = vp_rdtsc() - vp.tsc0;
	if (!dns)
		return 0;
	khz = mul_u64_u64_div_u64(dtsc, 1000000, dns);
	if (dns >= 100 * NSEC_PER_MSEC)
		WRITE_ONCE(measured, khz);
	return khz;
}

#ifdef CONFIG_PROC_FS
static void *vp_cpuinfo_start(struct seq_file *m, loff_t *pos)
{
	return *pos < lkl_vcpu_count() ? (void *)(unsigned long)(*pos + 1) : NULL;
}

static void *vp_cpuinfo_next(struct seq_file *m, void *v, loff_t *pos)
{
	++*pos;
	return vp_cpuinfo_start(m, pos);
}

static void vp_cpuinfo_stop(struct seq_file *m, void *v)
{
}

static int vp_cpuinfo_show(struct seq_file *m, void *v)
{
	unsigned int cpu = (unsigned long)v - 1, n = lkl_vcpu_count();
	u64 khz = vp_tsc_khz();

	seq_printf(m, "processor\t: %u\n"
		   "vendor_id\t: %s\n"
		   "cpu family\t: %u\n"
		   "model\t\t: %u\n"
		   "model name\t: %s\n"
		   "stepping\t: %u\n"
		   "microcode\t: 0x0\n"
		   "cpu MHz\t\t: %u.%03u\n",
		   cpu, vp.vendor, vp.family, vp.model, vp.model_name, vp.stepping,
		   (unsigned int)(khz / 1000), (unsigned int)(khz % 1000));
	if (vp.cache_size_kb)
		seq_printf(m, "cache size\t: %u KB\n", vp.cache_size_kb);
	seq_printf(m, "physical id\t: 0\n"
		   "siblings\t: %u\n"
		   "core id\t\t: %u\n"
		   "cpu cores\t: %u\n"
		   "apicid\t\t: %u\n"
		   "initial apicid\t: %u\n"
		   "fpu\t\t: yes\n"
		   "fpu_exception\t: yes\n"
		   "cpuid level\t: %u\n"
		   "wp\t\t: yes\n"
		   "flags\t\t:",
		   n, cpu, n, cpu, cpu, vp.max_leaf);
	for (int w = 0; w < W_NR; w++)
		for (int bit = 0; bit < 32; bit++)
			if (flag_names[w][bit] && (vp.flags[w] & (1U << bit)))
				seq_printf(m, " %s", flag_names[w][bit]);
	seq_printf(m, "\nbugs\t\t:\n"
		   "bogomips\t: %u.%02u\n"
		   "clflush size\t: %u\n"
		   "cache_alignment\t: %u\n"
		   "address sizes\t: %u bits physical, %u bits virtual\n"
		   "power management:\n\n",
		   (unsigned int)(khz / 500), (unsigned int)((khz / 5) % 100),
		   vp.clflush, vp.clflush, vp.phys_bits, vp.virt_bits);
	return 0;
}

const struct seq_operations cpuinfo_op = {
	.start	= vp_cpuinfo_start,
	.next	= vp_cpuinfo_next,
	.stop	= vp_cpuinfo_stop,
	.show	= vp_cpuinfo_show,
};
#endif /* CONFIG_PROC_FS */

/* ---- /sys/devices/system/cpu/cpuN/{online,topology,cache} ---- */

static ssize_t vp_emit_mask(char *buf, u64 mask, bool list)
{
	DECLARE_BITMAP(bits, LKL_VCPU_MAX);

	bitmap_from_u64(bits, mask);
	return list ? sysfs_emit(buf, "%*pbl\n", lkl_vcpu_count(), bits) : sysfs_emit(buf, "%*pb\n", lkl_vcpu_count(), bits);
}

static ssize_t vp_online_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1\n");
}

/* Every virtual CPU is permanently online: writing 1 is accepted, taking one offline is a design limitation. */
static ssize_t vp_online_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	bool on;
	int err = kstrtobool(buf, &on);

	if (err)
		return err;
	return on ? count : -EOPNOTSUPP;
}
static DEVICE_ATTR(online, 0644, vp_online_show, vp_online_store);

static struct attribute *vp_online_attrs[] = {
	&dev_attr_online.attr,
	NULL
};

static const struct attribute_group vp_online_group = {
	.attrs = vp_online_attrs,
};

#define VP_TOPO_ID(name, expr) \
static ssize_t vp_##name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	unsigned int cpu __maybe_unused = dev->id; \
	return sysfs_emit(buf, "%u\n", (unsigned int)(expr)); \
} \
static DEVICE_ATTR(name, 0444, vp_##name##_show, NULL)

#define VP_TOPO_MASK(name, expr) \
static ssize_t vp_##name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	unsigned int cpu __maybe_unused = dev->id; \
	return vp_emit_mask(buf, expr, false); \
} \
static DEVICE_ATTR(name, 0444, vp_##name##_show, NULL); \
static ssize_t vp_##name##_list_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	unsigned int cpu __maybe_unused = dev->id; \
	return vp_emit_mask(buf, expr, true); \
} \
static DEVICE_ATTR(name##_list, 0444, vp_##name##_list_show, NULL)

#define VP_SELF	(1ULL << cpu)

VP_TOPO_ID(physical_package_id, 0);
VP_TOPO_ID(die_id, 0);
VP_TOPO_ID(cluster_id, cpu);
VP_TOPO_ID(core_id, cpu);
VP_TOPO_MASK(core_cpus, VP_SELF);
VP_TOPO_MASK(thread_siblings, VP_SELF);
VP_TOPO_MASK(cluster_cpus, VP_SELF);
VP_TOPO_MASK(core_siblings, lkl_vcpu_all_mask());
VP_TOPO_MASK(package_cpus, lkl_vcpu_all_mask());
VP_TOPO_MASK(die_cpus, lkl_vcpu_all_mask());

static struct attribute *vp_topology_attrs[] = {
	&dev_attr_physical_package_id.attr,
	&dev_attr_die_id.attr,
	&dev_attr_cluster_id.attr,
	&dev_attr_core_id.attr,
	&dev_attr_thread_siblings.attr,
	&dev_attr_thread_siblings_list.attr,
	&dev_attr_core_cpus.attr,
	&dev_attr_core_cpus_list.attr,
	&dev_attr_cluster_cpus.attr,
	&dev_attr_cluster_cpus_list.attr,
	&dev_attr_core_siblings.attr,
	&dev_attr_core_siblings_list.attr,
	&dev_attr_package_cpus.attr,
	&dev_attr_package_cpus_list.attr,
	&dev_attr_die_cpus.attr,
	&dev_attr_die_cpus_list.attr,
	NULL
};

static const struct attribute_group vp_topology_group = {
	.name = "topology",
	.attrs = vp_topology_attrs,
};

/* The cache leaf device's drvdata packs (cpu << 8) | index. */
static const struct vp_cache *vp_leaf(struct device *dev, unsigned int *cpu)
{
	unsigned long v = (unsigned long)dev_get_drvdata(dev);

	*cpu = v >> 8;
	return &vp.cache[v & 0xff];
}

#define VP_CACHE_NUM(name, field) \
static ssize_t vp_cache_##name##_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	unsigned int cpu; \
	const struct vp_cache *ca = vp_leaf(dev, &cpu); \
	return sysfs_emit(buf, "%u\n", (unsigned int)(field)); \
} \
static DEVICE_ATTR(name, 0444, vp_cache_##name##_show, NULL)

VP_CACHE_NUM(level, ca->level);
VP_CACHE_NUM(coherency_line_size, ca->line);
VP_CACHE_NUM(number_of_sets, ca->sets);
VP_CACHE_NUM(ways_of_associativity, ca->ways);
VP_CACHE_NUM(physical_line_partition, ca->parts);
VP_CACHE_NUM(id, lkl_vcpu_cache_id(ca->level, ca->sharing, cpu));

static ssize_t vp_cache_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int cpu;
	const struct vp_cache *ca = vp_leaf(dev, &cpu);

	return sysfs_emit(buf, "%s\n", ca->type == 1 ? "Data" : ca->type == 2 ? "Instruction" : "Unified");
}
static DEVICE_ATTR(type, 0444, vp_cache_type_show, NULL);

static ssize_t vp_cache_size_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int cpu;
	const struct vp_cache *ca = vp_leaf(dev, &cpu);

	return sysfs_emit(buf, "%uK\n", ca->size_kb);
}
static DEVICE_ATTR(size, 0444, vp_cache_size_show, NULL);

static ssize_t vp_cache_shared_cpu_map_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int cpu;
	const struct vp_cache *ca = vp_leaf(dev, &cpu);

	return vp_emit_mask(buf, lkl_vcpu_cache_mask(ca->level, ca->sharing, cpu, lkl_vcpu_count()), false);
}
static DEVICE_ATTR(shared_cpu_map, 0444, vp_cache_shared_cpu_map_show, NULL);

static ssize_t vp_cache_shared_cpu_list_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int cpu;
	const struct vp_cache *ca = vp_leaf(dev, &cpu);

	return vp_emit_mask(buf, lkl_vcpu_cache_mask(ca->level, ca->sharing, cpu, lkl_vcpu_count()), true);
}
static DEVICE_ATTR(shared_cpu_list, 0444, vp_cache_shared_cpu_list_show, NULL);

static struct attribute *vp_cache_attrs[] = {
	&dev_attr_id.attr,
	&dev_attr_level.attr,
	&dev_attr_type.attr,
	&dev_attr_size.attr,
	&dev_attr_coherency_line_size.attr,
	&dev_attr_number_of_sets.attr,
	&dev_attr_ways_of_associativity.attr,
	&dev_attr_physical_line_partition.attr,
	&dev_attr_shared_cpu_map.attr,
	&dev_attr_shared_cpu_list.attr,
	NULL
};
ATTRIBUTE_GROUPS(vp_cache);

static const struct attribute_group *vp_cpu_groups[] = {
	&vp_online_group,
	&vp_topology_group,
	NULL
};

static void vp_cpu_release(struct device *dev)
{
	kfree(dev);
}

static int __init vp_cache_register(struct device *cpu_dev, unsigned int cpu)
{
	struct device *cache;

	if (!vp.ncache)
		return 0;
	cache = cpu_device_create(cpu_dev, NULL, NULL, "cache");
	if (IS_ERR(cache))
		return PTR_ERR(cache);
	for (u32 i = 0; i < vp.ncache; i++) {
		struct device *idx = cpu_device_create(cache, (void *)(unsigned long)((cpu << 8) | i), vp_cache_groups, "index%u", i);

		if (IS_ERR(idx))
			return PTR_ERR(idx);
	}
	return 0;
}

static int __init vp_sysfs_init(void)
{
	unsigned int n = lkl_vcpu_count();

	for (unsigned int cpu = 0; cpu < n; cpu++) {
		struct device *dev = NULL;
		int err;

		if (!cpu || IS_ENABLED(CONFIG_LKL_SMP))
			dev = get_cpu_device(cpu);
		if (dev) {
			/* Preserve the boot CPU's lack of an "online" file. */
			if (!cpu)
				err = sysfs_create_group(&dev->kobj, &vp_topology_group);
			else
				err = sysfs_create_groups(&dev->kobj, vp_cpu_groups);
		} else {
			if (!cpu)
				return -ENODEV;
			dev = kzalloc(sizeof(*dev), GFP_KERNEL);
			if (!dev)
				return -ENOMEM;
			dev->id = cpu;
			dev->bus = &cpu_subsys;
			dev->release = vp_cpu_release;
			dev->groups = vp_cpu_groups;
			err = device_register(dev);
			if (err)
				put_device(dev);
		}
		if (!err)
			err = vp_cache_register(dev, cpu);
		if (err) {
			pr_warn("lkl: virtual cpu%u sysfs registration failed (%d)\n", cpu, err);
			return err;
		}
	}
	return 0;
}

static int __init vp_init(void)
{
	vp_cpuid_collect();
	return vp_sysfs_init();
}
device_initcall(vp_init);
