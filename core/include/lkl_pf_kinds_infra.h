/* X-macro list. Kind 0 also accounts for drops whose kind is unavailable. */
PF_KIND(INFRA_UNKNOWN, 0x000, "a=unused; b=unused; c=unused")
PF_KIND(THR, 0x001, "a=tgid low32, BSD tid high32; b=comm bytes 0..7 little-endian; c=comm bytes 8..15 little-endian")
