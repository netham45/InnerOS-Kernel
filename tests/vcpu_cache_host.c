/* What the guest is told shares each cache (kernel/arch/lkl/include/asm/vcpu_cache.h): the PS5's two L3s, not one for all 13 CPUs.
 * cc -std=gnu11 -Wall -Werror -Ikernel/arch/lkl/include tests/vcpu_cache_host.c && ./a.out */
#include <assert.h>
#include <stdio.h>
#include <asm/vcpu_cache.h>

int main(void)
{
	/* the console: 13 CPUs for the guest, an L3 per 8 */
	for (unsigned int cpu = 0; cpu < 13; cpu++) {
		assert(lkl_vcpu_cache_mask(3, 8, cpu, 13) == (cpu < 8 ? 0x00ffULL : 0x1f00ULL));
		assert(lkl_vcpu_cache_id(3, 8, cpu) == (cpu < 8 ? 0 : 1));
		assert(lkl_vcpu_cache_mask(2, 2, cpu, 13) == 1ULL << cpu && lkl_vcpu_cache_id(1, 2, cpu) == cpu);
	}
	/* one L3 for everything, or CPUID silent about it */
	assert(lkl_vcpu_cache_mask(3, 16, 5, 13) == 0x1fffULL && lkl_vcpu_cache_mask(3, 0, 5, 13) == 0x1fffULL);
	assert(lkl_vcpu_cache_id(3, 0, 5) == 0);
	assert(lkl_vcpu_cache_mask(3, 64, 63, 64) == ~0ULL);
	puts("vcpu_cache_host: PASS");
	return 0;
}
