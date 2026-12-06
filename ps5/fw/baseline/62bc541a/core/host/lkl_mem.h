/*
 * lkl_mem.h - the target's fast mem copy / move / set, as the portable host ops see it: three functions defined by the target (PS5: core/target/ps5/ps5_mem.c) and referenced only when
 * LKL_TARGET_MEM_FAST is 1 (core/include/lkl_target.h), so every other target neither links nor changes anything.  Contract = libc's: cpy requires non-overlapping ranges, move any, set any; all
 * return dest; the direction flag is clear.
 */
#ifndef LKL_MEM_H
#define LKL_MEM_H

void *lkl_target_mem_cpy(void *dest, const void *src, unsigned long n);
void *lkl_target_mem_move(void *dest, const void *src, unsigned long n);
void *lkl_target_mem_set(void *s, int c, unsigned long n);
void lkl_target_mem_set_dev(void *s, int c, unsigned long n);      /* set + a compiler barrier: the stores are not dead (device-visible / secret memory) */

#endif /* LKL_MEM_H */
