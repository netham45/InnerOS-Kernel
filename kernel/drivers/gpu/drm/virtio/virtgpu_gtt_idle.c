// SPDX-License-Identifier: GPL-2.0
/*
 * Which of Linux's pages nobody uses (virtgpu_gtt_idle.h).  Each look at a sampled page is what mm/page_idle.c does for /sys/kernel/mm/page_idle: its accessed bits are
 * cleared and kept as PG_young for reclaim, which so decides as if nobody had looked, and PG_idle is set; any use clears it.  A page that was freed, or whose place
 * another one took, has no PG_idle.
 *
 * Each count also tells reclaim how much every memory cgroup has of the pages that went unused longest (lkl_cold_weight).
 */
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mmu_notifier.h>
#include <linux/mmzone.h>
#include <linux/page_idle.h>
#include <linux/pagemap.h>
#include <linux/random.h>
#include <linux/rmap.h>
#include <linux/seqlock.h>
#include <linux/swap.h>
#include <linux/vmstat.h>
#include <linux/workqueue.h>
#include <asm/virtgpu_export.h>

#include "virtgpu_gtt_idle.h"

/* What a count found, by what counts as idle: untouched at 1 look, at 2 in a row. */
struct vgtt_idle_count {
	long anon[VGTT_IDLE_GAME];		/* idle program pages and tmpfs */
	long file_used[VGTT_IDLE_GAME];		/* page cache in use */
	long lru, stolen, back;			/* program pages on the lists; reclaimed and swapped in again since boot, at that moment */
	long owed;				/* vgtt_idle_owed */
};

/* Whose the sampled pages are and how long nobody used them: program pages [0], page cache [1].  For idle_recount only. */
struct vgtt_cold_count {
	u16 group[VGTT_IDLE_SLOTS];		/* a memory cgroup's place in lkl_cold_weight */
	u8 kind[VGTT_IDLE_SLOTS], age[VGTT_IDLE_SLOTS];
	unsigned int n;
	u16 ages[VGTT_IDLE_AGES];
	u16 all[2][LKL_COLD_GROUPS], cold[2][LKL_COLD_GROUPS];
};
static struct vgtt_cold_count cold;

static struct {
	u32 at[VGTT_IDLE_SLOTS];		/* the pages, from the first of memory: their numbers do not fit, memory is anywhere in the address space */
	u8 age[VGTT_IDLE_SLOTS];
	bool was_idle[VGTT_IDLE_SLOTS];		/* a program page that was idle at the last count */
	unsigned int next;			/* the batch whose turn it is */
	seqlock_t lock;				/* count */
	struct vgtt_idle_count count;
	unsigned long back[2], lately[2];	/* program pages [0] and page cache [1] that came back: since boot, lately */
	unsigned int file_share;		/* vgtt_file_share */
	struct delayed_work work;
} idle = { .lock = __SEQLOCK_UNLOCKED(idle.lock), .file_share = VGTT_SHARE_EVEN };

static bool idle_one(struct folio *folio, struct vm_area_struct *vma, unsigned long addr, void *arg)
{
	DEFINE_FOLIO_VMA_WALK(pvmw, folio, vma, addr, 0);
	bool used = false;

	while (page_vma_mapped_walk(&pvmw)) {
		if (pvmw.pte)
			used |= ptep_clear_young_notify(vma, pvmw.address, pvmw.pte);
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
		else
			used |= pmdp_clear_young_notify(vma, pvmw.address, pvmw.pmd);
#endif
	}
	if (used) {
		folio_clear_idle(folio);
		folio_set_young(folio);
	}
	return true;
}

/* False: somebody holds the page's lock, it could not be looked at. */
static bool idle_clear_refs(struct folio *folio)
{
	struct rmap_walk_control rwc = { .rmap_one = idle_one, .anon_lock = folio_lock_anon_vma_read };
	bool lock = !folio_test_anon(folio) || folio_test_ksm(folio);

	if (!folio_mapped(folio) || !folio->mapping)
		return true;
	if (lock && !folio_trylock(folio))
		return false;
	rmap_walk(folio, &rwc);
	if (lock)
		folio_unlock(folio);
	return true;
}

/* The program page or page cache at @pfn, with a reference. */
static struct folio *idle_folio(unsigned long pfn)
{
	struct folio *folio;

	if (!pfn_valid(pfn))
		return NULL;
	folio = page_folio(pfn_to_page(pfn));
	if (!folio_test_lru(folio) || folio_test_unevictable(folio) || !folio_try_get(folio))
		return NULL;
	if (page_folio(pfn_to_page(pfn)) != folio || !folio_test_lru(folio)) {
		folio_put(folio);
		return NULL;
	}
	return folio;
}

static unsigned long idle_pfn(unsigned int i)
{
	return node_start_pfn(numa_node_id()) + idle.at[i];
}

static void idle_look(unsigned int first, unsigned int end)
{
	struct folio *last = NULL;
	unsigned int i;

	for (i = first; i < end; i++, cond_resched()) {
		struct folio *folio = idle_folio(idle_pfn(i));

		if (!folio) {
			idle.age[i] = 0;
		} else if (folio == last) {		/* two samples in one large folio: it was marked a moment ago */
			idle.age[i] = idle.age[i - 1];
		} else if (idle_clear_refs(folio)) {
			idle.age[i] = vgtt_idle_age(idle.age[i], folio_test_idle(folio));
			idle.was_idle[i] &= idle.age[i] > 0;
			folio_set_idle(folio);
		}
		last = folio;
		if (folio)
			folio_put(folio);
	}
}

static long idle_lru_anon(void)
{
	return global_node_page_state(NR_ACTIVE_ANON) + global_node_page_state(NR_INACTIVE_ANON);
}

static long idle_events(enum vm_event_item item)
{
	unsigned long n = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		n += READ_ONCE(per_cpu(vm_event_states, cpu).event[item]);
	return n;
}

static void cold_add(struct folio *folio, bool file, unsigned int age)
{
	struct mem_cgroup *memcg;
	unsigned int id;

	rcu_read_lock();
	memcg = folio_memcg_check(folio);
	id = memcg ? mem_cgroup_id(memcg) : 0;
	rcu_read_unlock();
	cold.group[cold.n] = id < LKL_COLD_GROUPS ? id : 0;
	cold.kind[cold.n] = file;
	cold.age[cold.n++] = age;
	cold.ages[age]++;
}

static void cold_publish(void)
{
	unsigned int from = vgtt_cold_age(cold.ages), all_cold = 0, i, file;

	for (i = 0; i < cold.n; i++) {
		bool is = cold.age[i] >= from;

		file = cold.kind[i];
		all_cold += is;
		cold.all[file][cold.group[i]]++;
		cold.cold[file][cold.group[i]] += is;
	}
	for (file = 0; file < 2; file++)
		for (i = 0; i < LKL_COLD_GROUPS; i++)
			WRITE_ONCE(lkl_cold_weight[file][i], vgtt_cold_weight(cold.cold[file][i], cold.all[file][i], all_cold, cold.n, LKL_COLD_EVEN));
}

static long idle_lru_file(void)
{
	return global_node_page_state(NR_ACTIVE_FILE) + global_node_page_state(NR_INACTIVE_FILE);
}

static void idle_count_back(void)
{
	const unsigned long back[2] = { idle_events(PSWPIN), global_node_page_state(WORKINGSET_REFAULT_FILE) };
	int file;

	for (file = 0; file < 2; file++) {
		idle.lately[file] = vgtt_lately(idle.lately[file], back[file] - idle.back[file]);
		idle.back[file] = back[file];
	}
	idle.file_share = vgtt_file_share(idle.file_share, idle.lately[1], idle_lru_file(), idle.lately[0], idle_lru_anon());
	WRITE_ONCE(lkl_file_share, idle.file_share * LKL_COLD_EVEN / VGTT_SHARE_EVEN);
}

/* The sample's idle program pages that are still there and its page cache in use, scaled to all memory.  The counters are read first: what goes meanwhile is subtracted, not granted twice. */
static void idle_recount(void)
{
	unsigned long span = node_spanned_pages(numa_node_id());
	struct vgtt_idle_count c = { .lru = idle_lru_anon(), .stolen = idle_events(PGSTEAL_ANON), .back = idle_events(PSWPIN) };
	long gone = 0;				/* idle pages that are not there any more */
	unsigned int i, a;

	idle_count_back();
	memset(&cold, 0, sizeof(cold));
	for (i = 0; i < VGTT_IDLE_SLOTS; i++) {
		bool was = idle.was_idle[i], once;
		struct folio *folio;
		unsigned int age;

		if (!pfn_valid(idle_pfn(i)))
			continue;
		folio = page_folio(pfn_to_page(idle_pfn(i)));
		age = folio_test_idle(folio) ? idle.age[i] : 0;
		idle.was_idle[i] = age && folio_test_swapbacked(folio);
		gone += was && !idle.was_idle[i];
		if (!folio_test_lru(folio) || folio_test_unevictable(folio))
			continue;
		/* page cache that was read once: not read again (active), not mapped, and not read ahead and still to be read */
		once = !folio_test_swapbacked(folio) && !folio_mapped(folio) && !folio_test_active(folio) && folio_test_referenced(folio);
		for (a = 0; a < VGTT_IDLE_GAME; a++)
			if (folio_test_swapbacked(folio))
				c.anon[a] += age > a;
			else
				c.file_used[a] += age <= a && !once;
		cold_add(folio, !folio_test_swapbacked(folio), once ? VGTT_IDLE_AGES - 1 : age);
	}
	cold_publish();
	for (a = 0; a < VGTT_IDLE_GAME; a++) {
		c.anon[a] = (u64)c.anon[a] * span / VGTT_IDLE_SLOTS;
		c.file_used[a] = (u64)c.file_used[a] * span / VGTT_IDLE_SLOTS;
	}
	c.owed = vgtt_idle_owed(idle.count.owed, c.stolen - idle.count.stolen, (u64)gone * span / VGTT_IDLE_SLOTS, c.back - idle.count.back);
	write_seqlock(&idle.lock);
	idle.count = c;
	write_sequnlock(&idle.lock);
}

static void idle_work(struct work_struct *work)
{
	unsigned int b = idle.next;

	idle_look(b * VGTT_IDLE_SLOTS / VGTT_IDLE_BATCHES, (b + 1) * VGTT_IDLE_SLOTS / VGTT_IDLE_BATCHES);
	idle.next = (b + 1) % VGTT_IDLE_BATCHES;
	idle_recount();
	queue_delayed_work(system_unbound_wq, &idle.work, VGTT_IDLE_TICK);
}

void vgtt_idle_start(void)
{
	const u64 span = node_spanned_pages(numa_node_id());
	unsigned int i;

	BUILD_BUG_ON(VGTT_IDLE_AGES - 1 > U8_MAX);
	for (i = 0; i < VGTT_IDLE_SLOTS; i++) {
		u64 at = i * span / VGTT_IDLE_SLOTS, end = (i + 1) * span / VGTT_IDLE_SLOTS;

		idle.at[i] = at + (end > at ? get_random_u32_below(end - at) : 0);
		idle.age[i] = 0;
		idle.was_idle[i] = false;
	}
	idle_recount();
	idle.count.owed = 0;
	INIT_DELAYED_WORK(&idle.work, idle_work);
	queue_delayed_work(system_unbound_wq, &idle.work, 0);
}

void vgtt_idle_stop(void)
{
	cancel_delayed_work_sync(&idle.work);
	WRITE_ONCE(lkl_cold_weight[0][0], 0);
}

static struct zone *idle_zone(enum zone_type idx)
{
	return &NODE_DATA(numa_node_id())->node_zones[idx];
}

static long idle_spare_pages(long swap)
{
	struct zone *zone = idle_zone(ZONE_NORMAL);

	return vgtt_spare_pages(zone_page_state(zone, NR_FREE_PAGES),
				zone_page_state(zone, NR_ZONE_ACTIVE_FILE) + zone_page_state(zone, NR_ZONE_INACTIVE_FILE),
				zone_page_state(zone, NR_ZONE_ACTIVE_ANON) + zone_page_state(zone, NR_ZONE_INACTIVE_ANON),
				swap, low_wmark_pages(zone), VGTT_KERNEL_GROWTH >> PAGE_SHIFT);
}

long vgtt_normal_spare(void)
{
	return idle_spare_pages(max(get_nr_swap_pages(), 0L)) / (long)(SZ_2M >> PAGE_SHIFT);
}

u64 vgtt_idle(enum vgtt_class cls, bool told)
{
	struct zone *zone = idle_zone(ZONE_MOVABLE);
	long swap = max(get_nr_swap_pages(), 0L), stolen, slab, low = 0;
	unsigned int age = vgtt_idle_min_age(cls), seq;
	struct vgtt_idle_count c;
	struct vgtt_mem m = { };
	struct zone *z;

	do {
		seq = read_seqbegin(&idle.lock);
		c = idle.count;
	} while (read_seqretry(&idle.lock, seq));

	stolen = idle_events(PGSTEAL_ANON) - c.stolen;
	m.file = vgtt_idle_cache(c.file_used[age - 1], idle_lru_file());
	m.anon = told ? idle_lru_anon() : vgtt_idle_left(c.anon[age - 1], c.lru, idle_lru_anon(), stolen);
	m.owed = told ? 0 : c.owed + max(stolen - c.anon[0], 0L);
	m.free = global_zone_page_state(NR_FREE_PAGES);
	m.reserve = totalreserve_pages;
	for_each_zone(z)
		low += low_wmark_pages(z);
	slab = global_node_page_state_pages(NR_SLAB_RECLAIMABLE_B) + global_node_page_state(NR_KERNEL_MISC_RECLAIMABLE);
	m.slab = slab - min(slab / 2, low);		/* as si_mem_available: part of it is in use */
	m.swap_ram = min_t(long, lkl_swap_free_in_ram(), swap);
	m.swap_disk = swap - m.swap_ram;
	m.movable = zone_page_state(zone, NR_FREE_PAGES) + zone_page_state(zone, NR_ZONE_ACTIVE_FILE) + zone_page_state(zone, NR_ZONE_INACTIVE_FILE) +
		    zone_page_state(zone, NR_ZONE_ACTIVE_ANON) + zone_page_state(zone, NR_ZONE_INACTIVE_ANON) - high_wmark_pages(zone);
	m.spare = idle_spare_pages(swap);
	return vgtt_idle_pages(&m) << PAGE_SHIFT;
}
