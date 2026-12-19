# PS5 hardware decompression for a PC game's assets: the opt-in console experiment

Owner: HangLive, requested by the user (feasibility: can Borderlands 4's asset decompression leave the guest CPUs?).  Offline findings come from `~/ps5_kernel/kernel_1060.bin` and the recovered a53
firmware sources (`~/ps5_kernel/a53-RE/recovered`); **V** = read from instructions/sources, **I** = inference.  **Nothing here has run on the console.**

## 1. The flag

Off by default, and it needs a LOCAL sample file (section 2: no game data is in this repository).  Turn it on for one boot with `boot.extra_cmdline` = `ps5_hwdecomp=1` in the launcher's install config (it becomes the recipe's `cmdline.extra`, read by the core as a core option like
`ps5_unlend=`).  The first successful BOOT starts one core thread; it sleeps 20 s (the boot is never held up), then runs and prints, in the core log (the `ps5:` lines):

```
ps5: hwdecomp start: <n> Kraken blocks from /data/inneros/hwdecomp-samples.bin, waits bounded to 2000 ms, stops at the first timeout (risk: ...)
ps5: hwdecomp result=<state> att=<Kb0+ Kc0d ...> win=<K|B><b|c|f> var1=<n|-> smp=<4 chars> match=<m>/4 iters=<i> q4_iters=<j> lat_us=<min>/<p50>/<p99>/<max> mibps=<serial> q4_mibps=<4 deep> fail=<c>@<iter> leaked=<0|1>
```

`state`: `ok`, `no-framing` (no attempt reproduced the software decode), `timeout` (a wait ran out: buffers leaked, nothing more is called), `no-memory`, `bad-sample`, `budget` (40 s ran out), `loop-fail`
(a timed iteration errored or differed: the loop stopped at the first), `skipped:<why>` (`not-10.60`, `prologue`, `no-host`, `thread`).  `att` is one token per framing attempt: API `K` = `a53io_decompress_kblocks`
with a size table, `B` = `a53io_decompress_block`; source `b` = the chunk body, `c` = the chunk with its 3 byte header, `f` = the whole PC block; the digit is the extra-bits encoding (section 3); the last
character is the outcome: `+` output equals the software decode, `d` decoded but different, `s` submit refused, `w` wait error, `x` nonzero status, `t` timeout, `g` wrote past its buffer.

## 2. What it tests, and what BL4 is (V, measured in the guest, read-only)

Borderlands 4 is Unreal IoStore: 361 `.utoc`/`.ucas` containers (116 GB), TOC version 8, **64 KiB compression blocks**, method "Oodle", Oodle statically linked in `Borderlands4.exe` (no `oo2core*.dll`, no
DirectStorage).  Of the largest container 94 % of blocks are compressed, 9.4 GB into 23.2 GB; every one of 2826 sampled compressed blocks starts `8C 06` = **Kraken**, one quantum, one LZ chunk.
**No game data is committed.**  The experiment reads its blocks at run time from `/data/inneros/hwdecomp-samples.bin` on the console, a file YOU make from YOUR installed game (a missing or invalid file
prints `result=skipped:no-samples errno=<n>` / `skipped:bad-samples code=<n>` and runs nothing).  Make it in two steps, keeping `samples.json` and the `.bin` out of git:
`python3 tools/ps5-hwdecomp-extract.py > samples.json` where the game is (read-only; picks four blocks: two chunk modes, two sizes each), then
`python3 tools/ps5-hwdecomp-samples.py --ooz-src <powzix/ooz checkout> samples.json hwdecomp-samples.bin` where a software Kraken decoder can be built (the expected SHA-256 of each block is the digest of
its SOFTWARE decode; `--ooz-lib` takes a ready `libooz.so`), and copy the `.bin` to `/data/inneros/` on the console.  The file format (`HD_FILE_*`, `hd_samples_parse`) is in `ps5_hwdecomp_lib.h`: a 16 byte head,
48 bytes per block (sizes, provenance, SHA-256), then the blocks.  The blocks are 4.2, 15.1, 24.4 and 33.0 KB of the game's compressed data, each decoding to 64 KiB.

The experiment: (A) find the call and framing that decode sample 0 (a mode-0 block), (B) find which encoding of the chunk mode a mode-1 block needs, (C) decode all four with the winner, (D) 1000 timed serial
decodes (latency = submit to wait return, comparison outside it) and 1000 four deep, every output compared with its SHA-256.

## 3. What the kernel and the firmware say (V unless marked)

* `a53io_decompress_kblocks` 0x6a5d20 (kernel_1060.bin raw offsets): `(dst, 0, declen, src, 0, table, 0, 0, u32 *id)`.  The caller (0x39c0c4, the PFS compressed-file reader) passes the decompressed-block cache
  buffer as `dst`, the compressed bytes as `src`, `declen` 0x20000 or 0x40000.  `declen` must be 1..256 KiB (else `invalid declen`), `table` has one u64 per 128 KiB chunk: low 48 bits the chunk's compressed
  byte count (1..0x20000), high 16 bits "extra bits"; the FIRST entry must have bit 63 set (`first chunk has invalid extra bits`).  The caller builds the entries from the file's offset table: byte count = next
  offset - this offset, extra bits copied from the table entry.  Command type 0x28.
* `a53io_decompress_block` 0x6a5b10: `(dst, dst_cap, src, src_len, ring 0, u32 *id)`, command type 0x23; the devpfs caller (0xb8ca31) refuses src of 0x20001 bytes or more; an unaligned (16 KiB) buffer is
  bounced through a53io's own staging.
* `a53io_wait_completion` 0x6a90c0: `(id, u16 *status, u32 *result, int timeout_ms)`.  `timeout_ms` 0 waits for ever, -1 polls, otherwise a timed condition wait (`a53iowcmp`, returns EWOULDBLOCK).  The request is
  freed on success only; after a timeout the request, and the buffers it names, stay the A53's.  This is what makes every wait of the experiment bounded.
* The engine: the a53 firmware has 11 decompression engines (ZDE0-10) and the `ExtFs Decompress` / `KrakenContinue` commands; a DRAM to DRAM decode takes input and output system virtual addresses and a PASID
  (`zcnDriverAddCommandsDramToDramDecompress`), so the output can land in a process's address space.  The kernel has the software twin, `Kraken_Decode_Headerless` (0x1f2200): decomp size at most 128 KiB, and
  `memcpy` / `lz` / mode passed as parameters, NOT read from the stream.
* Oodle Kraken framing (powzix ooz `Kraken_DecodeStep` / `_DecodeQuantum`): a 2 byte block header (`8C 06`), per 256 KiB quantum a 3 byte header (size - 1 in 18 bits), per 128 KiB chunk a 3 byte chunk header (bit 23
  LZ, bits 19..22 mode, bits 0..18 body size).  A 64 KiB IoStore block is exactly one of each.  Of the sampled blocks about 70 % are mode 1, 30 % mode 0, a few are entropy-only chunks.
* **I** that the "headerless" form is the chunk BODY with the chunk header's choices carried in the table's extra bits (bit 15 of them = the LZ flag, which also explains the first-chunk rule).  Which bit carries the
  mode is not known, so (B) tries five encodings (`hd_extra_bits`): 0 = LZ bit only, 1 = flag/mode lifted to bits 15/11..14, 2 = flag | mode, 3 = flag | mode << 1, 4 = flag | mode << 14.  For mode 0 all are 0x8000.
* **I** that the engine decodes PC `oo2core` output at all.  Oodle bitstreams are platform independent and PS5 packages are Kraken, but only this experiment can tell.

## 4. Risk

Every request goes through the one A53 ring that serves the SSD (BFS reads, swap, AMPR).  `ps5_ampr_diag.c` records that `a53io_wait_completion`'s sibling in the AMPR path holds the A53MM context mutex across
an unbounded sleep (0x82f9a2, 0x82fa22, 0x82fa36); the a53io wait used here takes only the request's own mutex and is bounded to 2 s, but a decode that never completes leaves its entry in the ring and can stall
SSD I/O console wide.  So: opt-in only; one thread; each wait 2 s; the whole run 40 s; the first timeout ends it and leaks the buffers (never freed, never reused); a request error is a normal completion and is
reported, not retried.  Only 10.60 runs: the three function offsets are called only after `ps5_fw()` identifies the 10.60 kernel (the `ps5_ampr_diag.c` checks) AND the first 17 bytes of each function equal
kernel_1060.bin's (`tests/ps5_hwdecomp_host.py` compares them with the image).  The wired buffer is one 1 MiB `malloc(M_WAITOK|M_ZERO)` (4 slots of 128 KiB in, 80 KiB out with a guard page, a table page).

## 5. After the result

* `win=K b`, `smp=++++`, `mibps` in the GB/s range: the engine takes PC Kraken blocks one 64 KiB block per command; next is the guest side (a virtio decompress device in the core, wired staging, bounded wait with a
  software fallback) and the hook in the game (Oodle is static in the exe: a detour of `OodleLZ_Decompress` from a Wine-side injected DLL).  A mode-1 mismatch only (`smp=+d+d`) means the mode encoding is
  one of the three not tried.
* `no-framing`: read the `att` letters: all `x` = the engine refuses the stream (wrong source kind or a Sony-specific framing); all `s` = the kernel refused the arguments (a different calling convention).
* `mibps` far below a software core's Kraken rate (about 1 GB/s per core): 64 KiB blocks do not pay for a command each; batch only if the table form takes more than one chunk, which a 64 KiB block cannot.

## 6. Tests

`PS5_HWDECOMP_SAMPLES=<your local sample file> OOZ_SRC=<powzix/ooz checkout> python3 tests/ps5_hwdecomp_host.py` (any host; builds ooz with a shim).  Always: the SHA-256, the framing and its
refusals and the sample file parser, all on synthetic blocks (no game data), the glue's offsets against the kernel image, and a guard that no sample file or game data is tracked.  With the local samples and a
software decoder as well: the digest of every sample against a fresh software decode, and a software model of the engine under each hypothesis (the driver must find it) with the bounds (timeout, budget,
mismatch, overrun, stale output, no memory).  Without them the engine model is skipped and the test says so.
