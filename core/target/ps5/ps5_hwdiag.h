#ifndef PS5_HWDIAG_H
#define PS5_HWDIAG_H

/* Hardware facts for the console-death investigation (docs/PS5_FIRST_CORE_RUN.md "Memory-type audit and the machine-check read").
 *
 * 1. Boot-time read of the machine-check state (ps5_hwdiag_report): MCG_CAP / MCG_STATUS and the status of every error bank.  A platform
 *    reset with no kernel panic (sync flood, HV abort) can leave the last error in MCi_STATUS, which AMD keeps across a warm reset.  Every MSR read
 *    here is passed through by Sony's hypervisor: configure_gameos_msr (hv_1060 ELF +0x13760) clears the MSR-permission-map bits of MCG_CAP read
 *    (0x179), MCG_STATUS (0x17a) and of all four registers of banks 0..MCG_CAP.Count-1 (0x400 + 4 * bank + 0..3), so a RDMSR runs on the real CPU
 *    and cannot be answered by the HV.  Sony's own kernel reads the same registers (hw.mca.* sysctls, "MCA: Bank %d, Status" in kernel_1060.bin).
 *    Not read, because the HV intercepts it: MCG_CTL (0x17b read) and the SMCA registers at 0xC0002000+ (outside the three MSRPM ranges, always intercepted).
 * 2. The memory-type facts those need: the PAT MSR (0x277, passed through) and the MTRRs (0xfe, 0x200-0x20f, 0x250, 0x258, 0x259, 0x268-0x26f, passed
 *    through; MTRRdefType 0x2ff is emulated by the HV and not read).
 * 3. `pf core mt` events (ps5_mt_event): one line per step of every operation that changes the memory type of a mapping of physical memory (the DMAP
 *    PDPE switch UC -> WB and its restore) with the physical range, old and new entry, old and new type decoded with the live PAT, the CPU and the TSC.
 *    The lines go into the PF ring, which the frontend's gasp thread sends by UDP every 5 ms, so they survive a death that leaves no TCP tail. */

#define PS5_HWDIAG_BANKS 32u
#define PS5_HWDIAG_MTRR_VAR 8u
#define PS5_HWDIAG_MTRR_FIX 11u

struct ps5_hwdiag_bank {
    unsigned long long status, addr, misc;
};

struct ps5_hwdiag {
    unsigned cpu;                                     /* APIC id of the CPU that read (CPUID 1, EBX[31:24]) */
    unsigned nbanks, nvar;                            /* banks read (MCG_CAP.Count, capped), variable MTRR pairs read (MTRRcap.VCNT, capped) */
    unsigned long long mcg_cap, mcg_status, pat, mtrrcap;
    unsigned long long mtrr_var[2 * PS5_HWDIAG_MTRR_VAR];     /* base, mask, base, mask, ... (MSR 0x200..) */
    unsigned long long mtrr_fix[PS5_HWDIAG_MTRR_FIX];         /* 0x250, 0x258, 0x259, 0x268..0x26f */
    struct ps5_hwdiag_bank bank[PS5_HWDIAG_BANKS];            /* status always; addr/misc only when VAL */
};

/* RDMSRs on the calling CPU.  Target only (the formatter below is pure). */
void ps5_hwdiag_read(struct ps5_hwdiag *d);

/* Line @line of the report as text without a trailing LF: 0 = the summary (`ps5: hwdiag <why> cpu= pat= ... mcg_cap= banks= mcg_status= valid=`),
 * 1 = the memory-type registers (`ps5: mtrr <why> ...`), 2.. = the banks whose status has VAL set (`ps5: mca <why> cpu= bank= status= addr= misc= flags=`).
 * Returns the length, 0 when there is no such line or it does not fit. */
int ps5_hwdiag_format(char *buf, unsigned long len, const struct ps5_hwdiag *d, const char *why, unsigned line);

/* Read and print (lkl_printf: the core log ring, then TCP 9530) the whole report.  @why names the call site (`init`). */
void ps5_hwdiag_report(const char *why);

/* Memory type of PAT entry @idx (0-7) in the PAT MSR value @pat: "UC", "WC", "WT", "WP", "WB", "UC-" or "??". */
const char *ps5_pat_type(unsigned long long pat, unsigned idx);

/* PAT index selected by a page-table entry: PWT (bit 3), PCD (bit 4) and PAT (bit 12 of a 2 MiB / 1 GiB leaf, bit 7 of a 4 KiB PTE). */
unsigned ps5_pte_pat_index(unsigned long long pte, int large);

/* One `pf core mt` line (leading LF, trailing LF) of at most @len bytes; returns its length or 0 when it does not fit.  @large selects the PAT bit position
 * of @old / @nw. */
int ps5_mt_format(char *buf, unsigned long len, unsigned long long seq, unsigned long long tsc, unsigned cpu, const char *op, const char *step,
                  unsigned long long pa, unsigned long long bytes, unsigned long long old, unsigned long long nw, int large, unsigned long long pat);

/* Record one step of a memory-type-changing operation: reads the TSC, the CPU id and the PAT MSR, writes the line into the PF ring (when the PF recorder is
 * compiled in) and prints it to the core log.  Called from ps5_ram.c around the DMAP switch; a weak reference there, so host tests link without it. */
void ps5_mt_event(const char *op, const char *step, unsigned long long pa, unsigned long long bytes, unsigned long long old, unsigned long long nw);

#endif
