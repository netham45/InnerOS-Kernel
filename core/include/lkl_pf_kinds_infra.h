/* X-macro list. Kind 0 also accounts for drops whose kind is unavailable. */
PF_KIND(INFRA_UNKNOWN, 0x000, "a=unused; b=unused; c=unused")
PF_KIND(THR, 0x001, "a=tgid low32, BSD tid high32; b=comm bytes 0..7 little-endian; c=comm bytes 8..15 little-endian")
PF_KIND(THR_CPU, 0x002, "tid=native BSD TID; t0=previous tick or endpoint start snapshot; t1=sample/end; a=role ID (256 guest endpoint, 257-263 core native); b=CPU delta ns (UINT64_MAX if no start); c=absolute thread CPU ns")
PF_KIND(THR_CPU_COVERAGE, 0x003, "t0=start snapshot midpoint; t1=end snapshot midpoint; a=start total; b=end total; c=start truncated count high32, end truncated count low32; newly created TIDs have THR_CPU.b=UINT64_MAX")
