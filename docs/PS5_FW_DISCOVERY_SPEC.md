# PS5 firmware discovery: contracts (v1)

Plan and rationale: `docs/PS5_FW_DISCOVERY_PLAN.md`. Rule: `AGENTS.md` "Kernel-image discovery". This file is the
**contract** every implementer builds against. Change it only with Main/the coordinating agent; a change bumps `schema`.

All addresses are **raw image offsets** (text-relative: `VA = text_base + raw`, KNOWN_FACTS 55), written as lowercase
hex strings `"0x..."`. Corpus: `ps5/fw/corpus.json`.

## 1. ID registry (golden 10.60 values)

Fragments `ps5/fw/registry.d/<area>.json`, merged by `tools/ps5-fw-registry.py` into `ps5/fw/registry.json` (generated,
never hand-edited). Fragment format:

```json
{ "schema": 1, "area": "core_bound", "records": [ RECORD, ... ] }
```

RECORD:

| field | type | meaning |
|---|---|---|
| `id` | string | stable ID (naming below) |
| `kind` | `func` `data` `off` `size` `const` `bytes` `cfi_table` `cfi_route` `var` `fw` | what the value is |
| `space` | `text` `data` `none` | address space of `func`/`data`/`cfi_*`; `none` otherwise |
| `value` | see below | the **golden 10.60 value exactly as the working code uses it** |
| `struct` | string or null | owning struct for `off`/`size` (`thread`, `proc`, `sysentvec`, `sockbuf`, ...) |
| `consumers` | `[{path, line, symbol}]` | every source site that uses the value (path relative to its repo root; loader paths prefixed `InnerOS-Loader/`) |
| `origin` | `fb` `sony` `mixed` | FreeBSD-11-shaped or Sony-only |
| `boot_variant` | bool | true only for values the code reads live per boot (bases, DMAP indices, ticks); such IDs are located but never cached |
| `notes` | string | short; cite evidence file:line when the meaning is not obvious |
| `aliases` | `[id]` (optional) | other ledger IDs naming the **same** fact (e.g. `loader.copyin`, `helpers.fget`); they never appear as records themselves |

`value` encoding: `func`/`data`/`cfi_table` → hex string offset; `off`/`size`/`const` → hex string; `bytes` → bare lowercase
even-length hex of the bytes (no `0x`, no spaces); `cfi_route` → `{"table":"0x..","entries":"0x..","thunk":"0x..","landing":"0x.."}`;
`var` → integer variant number (10.60 = 0 unless stated); `fw` → hex string.
For `ps5.const.cpumode_pair_excluded` specifically, bit 63 tags a runtime-pair binding: bits
62–32 hold the text-relative selector address, bits 31–0 the text-relative pair-table address.
The untagged 10.60 value stays the working fixed mask `0x50`; the 13.60 tagged binding is
discovered from code references and the mutable selector is read only by the core at run time.
The tagged binding describes exactly two table entries, each a pair of adjacent u32 CPU indices;
the core rejects selectors outside 0–1 and indices outside the registered all-CPU mask.

ID naming: reuse ledger IDs from `ps5/iface/ps5_bindings.json` when the value is that ledger record
(`kimports.<f>`, `kabi.offset.<struct>.<member>`, `kabi.size.<struct>`, `kabi.constant.<NAME>`, `symbol.<x>`, `loader.<x>`).
Otherwise: `ps5.func.<name>`, `ps5.data.<name>`, `ps5.off.<struct>.<field>`, `ps5.size.<struct>`, `ps5.const.<name>`,
`ps5.bytes.<name>`, `ps5.cfi.table.<name>`, `ps5.cfi.route.<core|iface|loader>.<name>`, `ps5.var.<function>`,
`loader.profile.<field>`. **One semantic fact = one ID**: `PS5_RAW_MTX_LOCK`, `PS5_FDNET_RAW_MTX_LOCK` and the bound
`mtx_lock_flags_` row are the same ID with three consumers. Canonical ID priority when several ledger IDs name the same fact: `kimports.*` > `kabi.*` > `symbol.*` > `ps5.*` >
`loader.*` > `hook.*`/`inline.*` > `helpers.*`; the others go into `aliases`. Two different facts never share an ID even when the
numbers are equal (`vmspace` embedded pmap 0x2e8 vs pmap pointer slot 0x1d8 are two IDs).

Merge rules (`tools/ps5-fw-registry.py`, exit 1 on any violation): an ID may appear in several fragments only with the
identical `kind`/`space`/`value`/`struct`; consumers are unioned; every `func`/`data` value lies in the corpus
envelopes (text `[0, text_end)`, data `[data_start, size)` of the golden image); output sorted by `id`.
Scope: **no optional IDs** — the registry is exactly what the working 10.60 code binds, in all its builds (i386,
`LKL_PRI_ELEVATE`, `LKL_CORE_TEST`, diagnostics). Values the code deliberately leaves NULL/ABSENT are not IDs.

The SoC identity is read live by `sceKernelGetMainSocId()` in both discover.elf and the loader. It is not
a registry ID or a table value: it participates in the cache key and the loader checks the verified cache
identity against the live SoC before binding the table. A 13.60 scan needs no supplied SoC to resolve all IDs.

## 2. Recipes

Fragments `ps5/fw/recipes/<family>.json`:

```json
{ "schema": 1, "family": "syscall_funcs", "helpers": [ RECIPE... ], "recipes": [ RECIPE... ] }
```

`helpers` resolve internal IDs (prefix `h.`), never emitted as registry values (e.g. `h.sys_wait4`).
RECIPE = `{ "id", "deps": [ids], "trunk": STEP_LIST, "alternates": [ {"steps": STEP_LIST, "added_for": "13.60",
"why": "..."} ], "validators": [VALIDATOR...], "why": "semantic justification (why this identifies that fact)" }`.
A STEP_LIST is an array of steps run in order; each step's result is `$` for the next step; the last step's result is
the candidate. Each **step list** is evaluated independently. Step results are typed: integer (default), hex-byte string (`bytes`, `bytes_const`) or route object (`cfi_route`); `agree`/equality compare like types.

### 2.1 Pattern syntax

Space-separated tokens: `48` exact byte; `??` any byte; `?{n,m}` gap of n..m any bytes (non-greedy, m ≤ 4096);
captures (little-endian, consume their width): `[rel32:x]` → `x = field_end + s32`; `[rel32:x@k]` → `x = field_end + k + s32`
(k = bytes from field end to instruction end; use for RIP-relative operands followed by an immediate); `[rel8:x]`;
`[s8:x]` `[s32:x]` signed values; `[u8:x]` `[u16:x]` `[u32:x]` `[u64:x]` unsigned values. Captured code/data targets
are raw offsets.

### 2.2 Steps

| step | fields | result |
|---|---|---|
| `{"op":"ref","id":ID}` | | the resolved value of a dep |
| `{"op":"pattern","scope":SCOPE,"bytes":"..","take":"start\|end\|<capture>","align":N?}` | must match **exactly once** in scope (else the step list fails: 0 → `nomatch`, >1 → `ambiguous`) | match start / end / capture value |
| `{"op":"eq","value":"0x..","mask":"0x..?"}` | `$ & mask` must equal `value`, else the step list fails (`nomatch`): selects a value no image holds by the firmware (`env`) | `$`, unchanged |
| `{"op":"thunk"}` | `$` must point at `e9 rel32` | the jump target |
| `{"op":"read","width":1\|2\|4\|8,"at_off":N?,"end_ptr":bool?}` | read image bytes at `$+N`; 8-byte reads of kernel pointers are converted to raw offsets (`ptr - base`) when they fall in `[base, base+size)`. With `"end_ptr":true` (width 8 only) the value must be a kernel pointer in `[base, base+size]` (one-past-the-end allowed) and is always converted | value |
| `{"op":"table","base":ID,"stride":S,"index":I,"field":F}` | reads u64 at `base + S*I + F`, converts pointer → raw | value |
| `{"op":"struct_scan","scope":SCOPE,"stride":S,"count":N,"elems":[{"off":O,"width":W,"eq":"0x..","seq":[...]}...],"kptr":[O...]}` | finds the unique offset where element `i` satisfies field `O` == `seq[i]` (or `eq`) and every `kptr` field is a kernel pointer into the image | start offset |
| `{"op":"xref_u64","scope":SCOPE,"to":"$"}` | unique 8-byte-aligned u64 equal to `base + $` | its offset |
| `{"op":"add","n":"0x.."}` | `$ + n`; `n` may be signed (`"-0x8"`), 64-bit two's-complement | value |
| `{"op":"add_ref","id":ID,"neg":false}` | `$ + value(ID)` (or `$ - value(ID)` with `"neg":true`); ID must be resolved and integer-typed | value |
| `{"op":"pack","high":STEP_LIST,"low":STEP_LIST}` | evaluate both integer step lists independently; each must resolve uniquely; high ≤ `0x7fffffff`, low ≤ `0xffffffff` (otherwise `nomatch`) | `0x8000000000000000 \| (high << 32) \| low`, tagged runtime-pair binding; scalar 10.60 masks have bit 63 clear |
| `{"op":"const","value":"0x.."}` | fixed value (constants that are ABI facts); pair with a `pattern` validator proving a use site | value |
| `{"op":"variant","variants":[{"n":0,"steps":STEP_LIST},...]}` | exactly one variant's step list must succeed | its `n` |
| `{"op":"bytes","len":N}` | read N image bytes at `$` | bare lowercase hex string (value of a `bytes` ID) |
| `{"op":"bytes_const","value":"cc.."}` | fixed architectural byte pattern (pair with a `pattern` validator proving it in the image) | that hex string |
| `{"op":"env","key":"firmware"}` | firmware identity supplied by the caller (CLI `--env firmware=0x..`; corpus `firmware`; on the console `kernel_get_fw_version()`); missing key → step fails | value |
| `{"op":"image","key":"size\|text_end\|data_start"}` | the engine context's own image extent (offline: the image file / corpus envelopes; on the console: the extent discover.elf mapped) | value |
| `{"op":"cfi_route","table":ID,"entries":ID,"rank":N,"exclude":[route IDs],"landing_len":32}` | candidates = 8-byte thunks `e9 rel32 cc cc cc` in `[table, table+8*entries)` whose landing is `landing_len` × `cc`, where neither the thunk nor the landing address is referenced by **code** anywhere in the image (rel32 call/jmp targets, RIP-relative operands) **except the candidate thunk's own `e9 rel32` edge to its landing**; this is the census criterion that chose the 10.60 routes (`ps5/iface/cfi_thunk_census.json` `criterion`). u64 data pointers to the thunk or landing do not disqualify unless `"forbid_data_refs":true`; the engine lists them per ID in `resolved.json` (`data_refs`) so every route with a data reference is visible for review (the 10.60 upcall route's d_read reference was accepted in `core/target/ps5/ps5_cfi_route.h:55-57`), excluding thunks/landings of the `exclude` routes (resolved earlier); sorted by thunk address; picks index `rank` (0-based); fails if fewer | object `{"table","entries","thunk","landing"}` (value of a `cfi_route` ID) |
| `{"op":"cfi_return","table":ID,"scope":SCOPE,"bytes":".. [rel32:table] .. call"}` | match the checker-and-indirect-call byte pattern exactly once, require captured RIP-relative `table` to equal the resolved table ID, return the pattern end (the call return PC). If the pattern includes a following branch to distinguish two sites, an `add` step subtracts that branch's encoded width. This derives every admitted return PC from the same CFI checker whose table anchor identifies the class. | raw return-PC offset |
| `{"op":"route","table":ID,"entries":ID,"thunk":ID,"landing":ID}` | assembles a route object from resolved scalar IDs (agreeing second list for `cfi_route` IDs); objects are equal when all four fields are equal | route object |
| `{"op":"route_field","field":"table\|entries\|thunk\|landing"}` | `$` must be a route object | that field (integer) |

For the sendsig class only, `cfi_route` specifies `"gated":true` and
`"landing_len":64`, validating every byte that the gate overwrites. Code
references remain disqualifying by default on every class. Only a gated
route may additionally specify `"allow_code_refs":true`, and only the 13.60
sendsig alternates do so; non-gated routes cannot use this override. The
13.60 sendsig table has just one int3-landing thunk (`0x268578`), referenced
by dormant direct calls. `core.sendsig` and `iface.ext_free` borrow that thunk
in different module lifetimes; installing either route requires its own
return-PC gate. The four `ps5.cfi.return.{core.sendsig,iface.ext_free}_{0,1}`
IDs are text-relative guarded-call return PCs, never functions to call. The
10.60 route thunks/landings remain unchanged and **also** use the gate.

The sendsig landing's 64-byte image begins with `mov rax,[rsp]`, compares it
against two `lea rcx,[rip+disp32]` return PCs, branches to `int3` for every
other caller, then executes `movabs rax,handler; jmp rax`. Only the landing
changes; the thunk and all callers remain stock. Installation verifies the
stock thunk and all 64 bytes of padding before modifying the mapping, writes
landing bytes 1–63 while byte 0 is `cc`, checks that tail, then publishes byte
0 with one byte store; teardown stores `cc` at byte 0 before restoring the
tail. Reinit accepts only the same instruction skeleton and matching
return-PC displacements (the old handler address may differ). The existing
mapping permission/synchronization path remains mandatory. The added IDs
change `PS5_FW_ID_SET_SHA256`; an old loader/core/discover cannot accept this
table because its ID-set digest fails validation, and a 10.60 console must
rediscover under the new cache key.

SCOPE: `{"in":"text"}`, `{"in":"data"}`, `{"in":"func","of":ID|"$","len":N}` (window `[f, f+N)`),
`{"in":"range","from":ID|"$","len":N}`, `{"in":"all"}`.

### 2.3 Validators

`{"v":"func_start"}` (16-aligned, previous byte ∈ {cc, c3, 90, 00} or a `jmp`/`ud2` end), `{"v":"in_text"}`,
`{"v":"in_data"}`, `{"v":"value","width":W,"eq":"0x.."}` / `"min"`,`"max"` (reads the image at the candidate; status
`unchecked` (counts as pass, reported) when that page is absent per the optional page-presence bitmap + page size of
the engine context; default all pages present), `{"v":"pattern","scope":SCOPE,"bytes":".."}` (must match exactly
once), `{"v":"agree","id":ID}` (equal to another resolved ID), `{"v":"lt","n":"0x.."}`.

### 2.4 Resolution rule

Evaluate the trunk and **every** alternate. A step list *matches* when all steps succeed and all validators pass.
`resolved` = ≥1 matching list and all matching lists produce the same value. `conflict` = matching lists disagree.
`unresolved` = none matched (`norecipe` IDs are `unresolved` and also counted in `counts.norecipe`). **Go** = every registry ID `resolved` (no optional IDs). Dependency order is topological;
a dep that is not resolved makes dependents `unresolved` (reason `dep`).

## 3. Engine (`ps5/fwscan/`, C11, one implementation)

Library + host CLI `tools/ps5-fwscan` (built by `make -C ps5/fwscan`), later linked into `discover.elf`. No dependency
beyond libc. Host CLI:

```
ps5-fwscan --image PATH --base 0x.. --size-check N --text-end 0x.. --data-start 0x.. \
           --recipes DIR [--registry ps5/fw/registry.json] [--page-sidecar PATH] --out resolved.json
```

`resolved.json`:
`{"schema":1,"image":{"sha256","size","base"},"go":bool,"counts":{"resolved","unresolved","conflict","norecipe"},"ids":{ID:{"status","value","reason",
"lists":[{"which":"trunk|alt0..","status":"match|nomatch|ambiguous|validator|dep","matches":n,"value","unchecked":n}]}}}`.
Route IDs (`cfi_route` results) additionally carry `"data_refs":["0x..",...]`: raw offsets of u64 pointers to the chosen thunk or landing.
With `--registry`, every registry ID with no recipe is `unresolved` (reason `norecipe`); `go` follows 2.4.
`--page-sidecar` is one byte per 4096-byte raw-image page (zero = absent,
nonzero = present). It accepts either the whole image's bitmap or a data-only
bitmap (prefixing all text pages as present when `text_end` is page-aligned).
Absent pages prevent patterns and reads from manufacturing matches; a value
validator touching one is recorded as `unchecked`.


## 4. Gates

- `tests/ps5_fw_registry_host.py`: merge succeeds; envelopes; no duplicate semantics with different values.
- `tests/ps5_fwscan_engine_host.py`: synthetic images exercise every step/validator, uniqueness, conflict, dep
  failure, mutation cases (corrupted pattern → unresolved; duplicated body → ambiguous/conflict).
- `tests/ps5_fw_golden_gate.py`: run the engine on every corpus image; **10.60: every registry ID resolved and equal
  to golden**; 13.60: report (gate once P4 starts). A missing image is a **failure**, never a skip.

## 5. Ownership (wave 1)

| path | owner |
|---|---|
| `ps5/fwscan/**`, `tests/ps5_fwscan_engine_host.py` | engine agent |
| `tools/ps5-fw-registry.py`, `tests/ps5_fw_registry_host.py`, `ps5/fw/registry.d/core_bound.json` | registry-A |
| `ps5/fw/registry.d/core_adapters.json` | registry-B |
| `ps5/fw/registry.d/loader.json`, `ps5/fw/registry.d/iface.json` | registry-C |
| `tools/ps5-fw-author.py`, `ps5/fw/corpus.json` (text_end/data_start of 13.60), `ps5/fw/recipes/anchors.json` | author agent |
| `ps5/build_module_loader.py`, `ps5/loader-patches/standalone-9a-drop-dead-kdlsym.patch`, `ps5/release/loader.json`, `ps5/loader-patches/README.md` | loader agent |

## 6. Ownership (wave 2: recipe families)

The owner family of each registry ID is computed by `tools/ps5-fw-assign.py` from `ps5/fw/assignment.json` (first
matching rule). Family `F` owns `ps5/fw/recipes/F.json` only; its helpers are named `h.F.<name>` (anchors keep `h.sys_*`
etc. in `anchors.json`). A recipe may depend on IDs of any family. Families: anchors (FwAuthor), cfi_loader,
constants_abi, constants_ps5, layout_thread, layout_proc_sys, layout_other, syscall_funcs, net_file, vm_pmap, sync_time,
proc_thread, sony_misc. Gate tooling: `tools/ps5-fw-gate.py`, `tests/ps5_fw_golden_gate.py` (FwGate).

## 7. Flat table (loader → core, §1b #1 of the plan)

Generated header `core/target/ps5/ps5_fw_ids.h` (from `ps5/fw/registry.json` by `tools/ps5-fw-table-gen.py`; never
hand-edited): `enum ps5_fw_id { PS5_FW_<SANITIZED_ID>, ..., PS5_FW_COUNT }` in registry order (sorted by id),
`PS5_FW_ID_SET_SHA256` (sha256 of the ids joined by `\n` plus a trailing `\n`), and per-ID kind tags. The same header is
compiled into the loader (via a loader patch), `discover.elf` and the host tools.

Wire format (little-endian, 8-aligned), built by the loader from the cache JSON:

```
struct ps5_fw_table {
    u64 magic;              /* "PS5FWTB1" */
    u32 version;            /* 1 */
    u32 size;               /* total bytes incl. pool */
    u8  id_set_sha256[32];  /* must equal PS5_FW_ID_SET_SHA256 of the consumer */
    u32 firmware, soc_id;   /* the key's identity part */
    u8  key_sha256[32];     /* sha256 of the cache key JSON */
    u32 count;              /* == PS5_FW_COUNT */
    u32 pool_bytes;
    u64 values[count];      /* scalar kinds: the value; bytes/cfi_route: pool offset | (length << 48) */
    u8  pool[pool_bytes];   /* bytes values; routes as 4 x u64 {table, entries, thunk, landing} */
};
```

No presence bitmap: every ID is present or the loader refuses. Addresses are raw image offsets; consumers add the
text base they receive at run time.

## 8. Cache entry (`/data/inneros/core/fw/<key>.json`, written by discover.elf / fwcache)

`{schema:1, key:<sha256 of identity JSON>, identity:{firmware, soc_id, build, masked_text_sha256, recipes_sha256,
id_set_sha256, kimports_version, kabi_version, table_schema}, state, values:{ID: value in spec §1 encoding},
resolution:{engine resolved.json}, test_order, results, next, active, report}`. `state` ∈ `discovering`, `discovered`,
`failed:discovery`, `verifying`, `failed:verify:<k>`, `verified`. The loader uses an entry only when `state == verified`,
the identity's `firmware`/`soc_id`/`build` match the live kernel (including a fresh SoC read by
`sceKernelGetMainSocId()` in the loader), `id_set_sha256` matches its own compiled ID header and
every registry ID has a value; it then builds the §7 wire table from `values`. The verification suite appends to
`results` and fsyncs after every test (plan §7.3).

## 8a. Console image layout record and diagnostic import

`discover.elf` atomically rewrites `/data/inneros/core/fw/last-layout.json`
with `write_atomic` in the snapshot path after the preload_metadata image
bound is found, **before any data-page read**. It rewrites the record with
the live build when the image has been read. Failures while copying data,
running recipes or resolving IDs do not remove the record. If the
preload_metadata pattern/metadata value cannot be resolved, it writes the
same record with `image_end: null` and a diagnostic `image_end_reason`.
Early bootstrap failures write whatever fields are known, with null bounds.

Exact schema (`schema: 1`):

```json
{
  \"schema\": 1, \"firmware\": \"0x10600006\", \"soc_id\": \"0x00840f80\",
  \"build\": \"r222754/releases/10.60 Jan 16 2025 02:17:16\",
  \"text_base\": \"0xffffffff9bc50000\", \"text_end\": \"0xcc0000\",
  \"image_end\": \"0x3c8c000\", \"image_end_reason\": null,
  \"mapped_end\": \"0x5fb0000\", \"masked_text_sha256\": \"<64 lowercase hex digits>\",
  \"recipes_sha256\": \"<64 lowercase hex digits>\",
  \"id_set_sha256\": \"<64 lowercase hex digits>\",
  \"snapshot\": \"last-snapshot.json\", \"pid\": 123, \"written_unix\": 1733000000
}
```

All extents are **raw offsets** from `text_base` (not VAs), page-aligned
lowercase hexadecimal strings. `text_base` is the live SDK base, `firmware`
and `soc_id` are lowercase eight-digit hex strings. `build` is the image's
`rNNNNNN/releases/...` build string, or null until it can be read.
`masked_text_sha256` is null when a valid image bound/full text snapshot
does not exist. `text_end`/`mapped_end` are null if the corresponding
page-table facts could not be established. `image_end_reason` is null
when `image_end` is known; otherwise it explains the failure. `snapshot`
is null unless this run fsynced `last-snapshot.json`, whose `runs` are
`[first_raw, end_raw, \"x|nx[-uc]\"]` and whose historical `image_end`
actually names the mapped extent, **not** the preload_metadata image end.
`pid` and `written_unix` are JSON integers.

The launcher exports `core/fw/*` as individual archive files and, by
default, a live raw text-base-relative image at `kernel/kernel.bin`. Its
`kernel/layout.json` records `schema`, `firmware`, `soc_id`, `text_base`,
`data_base`, `allproc`, `ksize`, `module_info` (the preload record VA),
`bytes_written`, `complete`, and `method: "preload-modinfo"`. The launcher
finds the preload module-info record by bounded page scanning, then dumps
`ksize` bytes from `text_base`; failures and short reads also produce
`kernel/error.json`. `kernel/README.txt` names the importer.

After downloading diagnostics, run:

```
tools/ps5-fw-import-diag.py inneros-diagnostics.tar.gz [--name NEW_FW] [--text-end BYTES] [--write-corpus]
```

The importer accepts complete `kernel/kernel.bin` dumps and older
`kernel/kernel.elf`/segment layouts. It validates the raw dump's size,
then independently verifies `text_base` from the unique `hammer_time`
preload_metadata store in text: the metadata pointer minus the dump size
must equal `kernel/layout.json`'s `text_base`. The offline image cannot
reveal the NX transition. A firmware-specific corpus entry supplies
`text_end` when available; otherwise a `core/fw/last-layout.json` can
supply it only when the archive layout also includes a matching build.
For new firmwares without that build identity, specify `--text-end`
explicitly. `--text-end` overrides the inferred value.

The tool saves the raw image in `~/ps5_kernel/`, preserves every `core/fw/`
regular member beside it, and runs `tools/ps5-fwscan`. Older sparse ELF
dumps additionally produce a `.bin.pages` bitmap for unavailable pages.
It prints the candidate corpus entry (only `--write-corpus` appends it
to `ps5/fw/corpus.json`), a per-family resolution summary, unresolved
offline IDs, and the console/offline diff. The worksheet lists unresolved
or conflicting IDs with recipes and golden values. Use the author tool's
`sig`, `diff`, `callers`, and `datarefs` commands manually. A new-style
archive with `kernel/error.json` is rejected as incomplete, not scanned.

## 9. Core consumption (P2 cutover)

- `core/target/ps5/ps5_fw.h` / `ps5_fw.c` (one owner): `int ps5_fw_bind(const void *table, ps5_u64 size)` validates
  the §7 wire table (magic, version, size, `id_set_sha256 == PS5_FW_ID_SET_SHA256`, count, pool bounds) and **copies** it
  into blob-owned static storage (the loader's buffer is never referenced afterwards); 0 or a `PS5_E_FWTABLE` detail.
  Accessors (valid only after a successful bind; calling them before is a bug caught by an assert in host builds):
  `ps5_u64 ps5_fw(enum ps5_fw_id)` (scalar), `ps5_u64 ps5_fw_text(enum ps5_fw_id, const struct ps5_bases *)`
  (`text + raw`), `const ps5_u8 *ps5_fw_bytes(enum ps5_fw_id, ps5_u32 *len)`, `void ps5_fw_route(enum ps5_fw_id,
  struct ps5_cfi_route_spec *)`.
- Contract: the core's 504 call receives the kernel address of the wire table in `uap[3]` (`PS5_UAP_FWTABLE`) for
  both HELLO and FINI; `uap[2]` remains the stage word. The table's byte size is its own `size` field (bounded by
  `PS5_FW_TABLE_MAX`). Stage 0 validates read-only; stage 1 (`BIND`) binds before `ps5_tables_build`. FINI of a
  never-bound image validates its incoming table and writes `td_retval` using its wire offset, never an unbound accessor.
  `PS5_CTX_ABI` / `PS5_GENERATION` bump; an old loader (no table) is refused with `PS5_E_FWTABLE`, never run with
  guessed values.
- Migration rule: every firmware fact in `core/target/ps5/**` and `core/host/host_thread.c` is read through these
  accessors by registry ID; `ps5_bound_table.h`, `tools/ps5-core-table-gen.py` and every `PS5_*RAW*` / hand literal of a
  kernel fact are deleted (clean cutover, no fallback table in the blob). Values that were compile-time constants
  (static initializers, `case` labels, array sizes, `_Static_assert`s on mirrored Sony structs) become run-time reads
  set up at bind; mirrored Sony structs become accessor-based field access.
- After the cutover `ps5/fw/registry.json` (frozen fragments) is the authoritative golden 10.60 record. Extractors
  read checksum-verified bytes from `ps5/fw/baseline/62bc541a/`, never live sources; if the pinned pre-cutover
  revision `62bc541a997d7ccd7a31bf27dc291d261209c683` is locally available, every read is also compared with
  `git show`. `tools/ps5-fw-baseline-fixture.py --check` validates all manifest hashes and cross-checks the complete
  file list and bytes against Git when available; `--write` regenerates the fixture only from that commit. This
  keeps the source-derived registry assertion reproducible in a published snapshot without Git history.
  The live mode of `tests/ps5_fw_literal_lint.py` requires every remaining numeric literal in those paths to be allowlisted.
  The allowlist is keyed by file + a hash of the stripped source line + the literal, so editing a line invalidates its entries: a changed or new line needs its entries (and the stale ones removed) in the same commit as the code, or the lint goes red for everyone.  It was already red by 2026-12-09 (489 findings) and by 2026-12-18 held about 1,700 unlisted keys and 359 stale ones; it was regenerated then.  Reasons are a closed vocabulary: `zero/null/init`, `unit/index`, `core-owned-policy`, `x86-architectural`, `protocol/status`, `errno`, `test-operand`, `core-owned-struct`, `interface-private-format`, `timeout`, `test-bound`.  A literal that IS a firmware fact is not allowlisted under those: it becomes a recipe ID (as `ps5.off.vm_map_entry.*`, `ps5.off.pmap.pm_active` and `ps5.size.runq_cached_stride` did on 2026-12-18) or is listed with a reason starting `UNRESOLVED:` so that `grep UNRESOLVED ps5/fw/literal_allowlist.json` is the debt list: the BFS signature bytes in `ps5_tables.c` / `ps5_stage.c` and the raw 10.60 offsets of the version-locked AMPR diagnostic (`ps5_ampr_diag.c`, `ps5_ampr_diag_layout.h`).
- Host tests bind the golden table generated by `tools/ps5-fw-table-gen.py --golden-table` before calling
  `ps5_tables_build`; `tests/ps5_fw_filled_state_host.c` must reproduce `ps5/fw/filled_state_1060.json` byte for byte. Values that point into the host test binary (in-blob adapter/thunk addresses) are canonicalized to `sym:<name>+off`; the baseline is generated from the frozen pre-cutover source fixture above (whose source commit is recorded in the file).

## 10. Decisions taken during the cutover (2026-12-03)

- **No kernel data cave (user).** The loader's former `DATA_CAVE` contents live in loaded kernel pages: pre-malloc
  bootstrap scratch in pipe buffers (the mechanism already used for the 16 KiB exec scratch; large pipe for the
  temporary cloned sysent/vector), long-lived state in loader-allocated pages registered with the core through the
  init-syscall context (or a core-image cave, FwCoreInfra's choice). A later loader run finds an existing module through
  a boot-keyed locator file validated against the live kernel. `loader.profile.data_cave` leaves the registry.
- **Interface module table delivery.** The all-RX interface module carries a reserved page-aligned `.ps5fw` region; the
  loader copies the §7 table into it before the RX flip; the module reads it RIP-relative and validates it at init.
- **Plain hello without the core-mode magic** now returns EINVAL (no trusted `td_retval` offset exists without a table).
- **No table-free M1 shim.** `PS5_CORE_STAGES=0` is retired: it embedded the 10.60 `td_retval` offset and cannot serve a firmware-independent blob. PS5 builds default to the release stage 2 and reject 0.
- **Reference verification (10.60).** A shipped reference table (`ps5/fw/reference/<fw>.json`) applies when firmware,
  soc_id and the kernel build string match the live kernel. The masked text digest is recorded but not required (console
  run fwdisc.3 ended `discovered`, most likely because live text differs from the dump). Verification is exact
  equality of every discovered value with the reference: equal → `verified` (result entry recorded and synced), any
  difference → `failed:verify:reference` with the differing IDs. A firmware with no applicable reference stays
  `discovered`; the report and last-run `error` say why (e.g. which field differs) until the verification suite
  (plan §7.3) runs. 13.60 currently ends `failed:discovery` (one unresolved ID, `ps5.const.cpumode_pair_excluded`,
  needs variant code).
- **Run record and launcher handshake.** Every `discover.elf` run ends by atomically rewriting
  `/data/inneros/core/fw/last-run.json`, even after failures that write no cache entry:
  `{"schema":1,"finished_unix","pid","exit","key","entry","state","error"}`, with `key`/`entry`/`state` null when no entry
  was reached. Cache entries are immutable per key, so a rerun on a `verified` or `failed:*` entry leaves the entry file
  untouched. Loader status 71 means only "no verified cache entry for the live kernel"; the launcher runs `discover.elf`
  on 71 and retries once. Other table failures are 72 (boot identity for the module locator unreadable), 73 (table not
  retained after preallocation) and 74 (retained table missing/unreadable).
