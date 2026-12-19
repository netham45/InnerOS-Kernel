/* SPDX-License-Identifier: GPL-2.0 */
/*
 * hostx_elfscan.h - what binfmt_host needs to know about an ELF file that is NOT on the host's tree, to decide whether it is a host program (a PS5 payload) or an ordinary
 * Linux program.  Pure code over a read callback (no kernel services beyond the u8..u64 types), so tests/core_host_fs_host.c compiles this very file and runs real ELF files
 * through it.
 *
 * Gathered, bounded and read-only:
 *   - the ELF identity (64-bit little-endian x86-64, e_type, EI_OSABI),
 *   - whether the program headers contain PT_INTERP (a Linux or FreeBSD dynamic program names its interpreter; a PS5 payload never does),
 *   - the DT_NEEDED names of PT_DYNAMIC (a PS5 payload needs Sony modules: libkernel_web.sprx, libSceLibcInternal.sprx, libSceNet.sprx ...).
 * The platform decides from those facts (lkl_host_exec.h `probe_dyn`); this file only reads them.  A file whose structure does not fit the bounds is "not scannable"
 * (-1) and is never claimed: the guest runs it as a Linux program.
 */
#ifndef _HOSTX_ELFSCAN_H
#define _HOSTX_ELFSCAN_H

#define HOSTX_PT_LOAD		1u
#define HOSTX_PT_DYNAMIC	2u
#define HOSTX_PT_INTERP		3u
#define HOSTX_DT_NULL		0u
#define HOSTX_DT_NEEDED		1u
#define HOSTX_DT_STRTAB		5u
#define HOSTX_DT_STRSZ		10u
#define HOSTX_EHDR_SIZE		64u
#define HOSTX_PHDR_SIZE		56u
#define HOSTX_PHNUM_MAX		16u
#define HOSTX_DYN_MAX		4096u		/* bytes of PT_DYNAMIC read */
#define HOSTX_DYN_CHUNK		256u
#define HOSTX_NEEDED_MAX	2048u		/* bytes of names kept */
#define HOSTX_NEEDED_COUNT	32u
#define HOSTX_NAME_MAX		160u

struct hostx_elfinfo {
	u16 type;
	u8 osabi;
	u8 has_interp;
	u8 has_dynamic;
	u32 needed_len;				/* bytes of `needed` in use */
	char needed[HOSTX_NEEDED_MAX];		/* DT_NEEDED names, each NUL terminated, back to back */
};

/* Read exactly @len bytes at file offset @off; 0 = done, nonzero = could not. */
typedef int (*hostx_read_fn)(void *ctx, u64 off, void *buf, u32 len);

static inline u16 hostx_le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static inline u32 hostx_le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static inline u64 hostx_le64(const u8 *p) { return (u64)hostx_le32(p) | (u64)hostx_le32(p + 4) << 32; }

/*
 * @eh = the file's first 64 bytes, @size = the file's length.  Returns 0 with @o filled (type / osabi always; has_interp / has_dynamic / needed only for ET_EXEC and ET_DYN),
 * -1 when it is not a 64-bit little-endian x86-64 ELF or its tables do not fit the bounds above.
 */
static inline int hostx_elf_scan(hostx_read_fn rd, void *ctx, u64 size, const u8 *eh, struct hostx_elfinfo *o)
{
	u8 ph[HOSTX_PHNUM_MAX * HOSTX_PHDR_SIZE];
	u8 dyn[HOSTX_DYN_CHUNK];
	u32 noff[HOSTX_NEEDED_COUNT];
	u64 phoff, dyn_off = 0, dyn_sz = 0, strtab = 0, strsz = 0, pos;
	u32 phnum, nneeded = 0, i;

	o->type = 0;
	o->osabi = 0;
	o->has_interp = o->has_dynamic = 0;
	o->needed_len = 0;
	o->needed[0] = 0;
	if (size < HOSTX_EHDR_SIZE || eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' || eh[4] != 2 || eh[5] != 1)
		return -1;
	if (hostx_le16(eh + 18) != 62)
		return -1;
	o->type = hostx_le16(eh + 16);
	o->osabi = eh[7];
	if (o->type != 2 && o->type != 3)
		return 0;				/* ET_SCE_* and the rest: the header says all there is */
	phoff = hostx_le64(eh + 32);
	phnum = hostx_le16(eh + 56);
	if (hostx_le16(eh + 54) != HOSTX_PHDR_SIZE || phnum == 0 || phnum > HOSTX_PHNUM_MAX)
		return -1;
	if (phoff > size || (u64)phnum * HOSTX_PHDR_SIZE > size - phoff)
		return -1;
	if (rd(ctx, phoff, ph, phnum * HOSTX_PHDR_SIZE))
		return -1;
	for (i = 0; i < phnum; i++) {
		const u8 *p = ph + i * HOSTX_PHDR_SIZE;
		u32 t = hostx_le32(p);

		if (t == HOSTX_PT_INTERP)
			o->has_interp = 1;
		else if (t == HOSTX_PT_DYNAMIC && !o->has_dynamic) {
			o->has_dynamic = 1;
			dyn_off = hostx_le64(p + 8);
			dyn_sz = hostx_le64(p + 32);
		}
	}
	if (o->has_interp || !o->has_dynamic)
		return 0;
	if (dyn_sz > HOSTX_DYN_MAX)
		dyn_sz = HOSTX_DYN_MAX;
	if (dyn_off > size || dyn_sz > size - dyn_off)
		return -1;
	for (pos = 0; pos + 16 <= dyn_sz;) {
		u32 n = dyn_sz - pos < HOSTX_DYN_CHUNK ? (u32)(dyn_sz - pos) & ~15u : HOSTX_DYN_CHUNK;
		u32 k;

		if (rd(ctx, dyn_off + pos, dyn, n))
			return -1;
		for (k = 0; k + 16 <= n; k += 16) {
			u64 tag = hostx_le64(dyn + k), val = hostx_le64(dyn + k + 8);

			if (tag == HOSTX_DT_NULL) {
				pos = dyn_sz;
				break;
			}
			if (tag == HOSTX_DT_NEEDED && nneeded < HOSTX_NEEDED_COUNT && val < 0x100000)
				noff[nneeded++] = (u32)val;
			else if (tag == HOSTX_DT_STRTAB)
				strtab = val;
			else if (tag == HOSTX_DT_STRSZ)
				strsz = val;
		}
		pos += n;
	}
	if (nneeded == 0 || strtab == 0 || strsz == 0)
		return 0;
	/* DT_STRTAB is a virtual address: find its file offset through the PT_LOAD that holds it. */
	{
		u64 stroff = 0;
		int found = 0;

		for (i = 0; i < phnum && !found; i++) {
			const u8 *p = ph + i * HOSTX_PHDR_SIZE;
			u64 off = hostx_le64(p + 8), va = hostx_le64(p + 16), fsz = hostx_le64(p + 32);

			if (hostx_le32(p) == HOSTX_PT_LOAD && strtab >= va && strtab - va < fsz) {
				stroff = off + (strtab - va);
				found = 1;
			}
		}
		if (!found || stroff > size)
			return -1;
		for (i = 0; i < nneeded; i++) {
			char name[HOSTX_NAME_MAX];
			u64 at = stroff + noff[i], room;
			u32 n, l;

			if (noff[i] >= strsz || at >= size)
				continue;
			room = strsz - noff[i];
			if (room > size - at)
				room = size - at;
			n = room < HOSTX_NAME_MAX - 1 ? (u32)room : HOSTX_NAME_MAX - 1;
			if (rd(ctx, at, name, n))
				return -1;
			for (l = 0; l < n && name[l]; l++)
				;
			if (l == n || o->needed_len + l + 1 > HOSTX_NEEDED_MAX)
				continue;		/* unterminated within the bound, or no room: skip it */
			{
				u32 c;

				for (c = 0; c < l; c++)
					o->needed[o->needed_len + c] = name[c];
				o->needed[o->needed_len + l] = 0;
				o->needed_len += l + 1;
			}
		}
	}
	return 0;
}

/* The backend's two judgements (lkl_host_exec.h `probe` / `probe_dyn`), as callbacks: binfmt_host forwards them to the host, the tests call the platform's real functions. */
struct hostx_judge {
	void *ctx;
	int (*probe)(void *ctx, const u8 *hdr, u32 len);
	int (*probe_dyn)(void *ctx, const u8 *hdr, u32 len, const char *needed, u32 needed_len);
};

/*
 * Is this ELF one of the host's own programs?  1 yes, 0 no.  @hdr = the file's first bytes (>= 64), @size = its length.  @scratch is NULL when the backend cannot take a program's
 * bytes and so has no dynamic-section probe (only the header is judged).
 *   - A header a Linux toolchain emits (OSABI System V / GNU, ET_EXEC or ET_DYN) is never decided by the header alone, so it skips the header judgement (and its host call).
 *   - An ET_EXEC / ET_DYN with no PT_INTERP goes to `probe_dyn` with its DT_NEEDED names: a PS5 payload (ps5-payload-sdk: System V ET_DYN, no interpreter, Sony `*.sprx` modules)
 *     is claimed there, a Linux static or static-pie program is not.  A program that names an interpreter is a dynamic Linux (or FreeBSD) program: never a dyn-probe candidate.
 *   - A file whose tables do not fit the scanner's bounds is not claimed by the dyn probe.
 */
static inline int hostx_decide(hostx_read_fn rd, void *rctx, u64 size, const u8 *hdr, const struct hostx_judge *j, struct hostx_elfinfo *scratch)
{
	u16 type = hostx_le16(hdr + 16);
	int linux_like = (hdr[7] == 0 || hdr[7] == 3) && (type == 2 || type == 3);

	if (size < HOSTX_EHDR_SIZE)
		return 0;
	if (!linux_like && j->probe(j->ctx, hdr, 64))
		return 1;
	if (scratch == 0 || j->probe_dyn == 0)
		return 0;
	if (hostx_elf_scan(rd, rctx, size, hdr, scratch) || (scratch->type != 2 && scratch->type != 3) || scratch->has_interp)
		return 0;
	return j->probe_dyn(j->ctx, hdr, 64, scratch->needed, scratch->needed_len) ? 1 : 0;
}

#endif /* _HOSTX_ELFSCAN_H */
