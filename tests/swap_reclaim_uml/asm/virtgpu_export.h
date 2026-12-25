/* Used by mm/swapfile.c and mm/vmscan.c for declarations only. */
unsigned long lkl_swap_free_in_ram(void);
unsigned long lkl_reclaim_pages(unsigned long nr);
#define LKL_COLD_GROUPS	1024
#define LKL_COLD_EVEN	256
extern u16 lkl_cold_weight[2][LKL_COLD_GROUPS];
