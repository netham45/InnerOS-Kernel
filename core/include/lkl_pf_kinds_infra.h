/* X-macro list. Kind 0 also accounts for drops whose kind is unavailable. */
PF_KIND(INFRA_UNKNOWN, 0x000, "a=unused; b=unused; c=unused")
PF_KIND(THR, 0x001, "a=tgid low32, BSD tid high32; b=comm bytes 0..7 little-endian; c=comm bytes 8..15 little-endian")
PF_KIND(THR_CPU, 0x002, "tid=native BSD TID; t0=previous tick or endpoint start snapshot; t1=sample/end; a=role ID (256 guest endpoint, 257-263 core native); b=CPU delta ns (UINT64_MAX if no start); c=absolute thread CPU ns")
PF_KIND(THR_CPU_COVERAGE, 0x003, "t0=start snapshot midpoint; t1=end snapshot midpoint; a=start total; b=end total; c=start truncated count high32, end truncated count low32; newly created TIDs have THR_CPU.b=UINT64_MAX")
PF_KIND(INFRA_GAUGE, 0x004, "tid=0; t0=t1=sample time; a=gauge set (bits 0-7; 0: b=pt_free | pt_min<<32, c=pt_refused | mm_shortage<<32; 1: b=gpu_ctx_live | gpu_fences_pending<<32, c=net_live | blk_workers<<32) | phase<<8 (0 window open, 1 window close) | window low32<<32; values are 32-bit gauges, not cumulative rates")
