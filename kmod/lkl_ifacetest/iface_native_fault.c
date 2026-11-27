/* Observer/failure seam behind the guarded hooks in lkl_tables.c. See the
 * header for contract and limits. No logging, no sleeping, no busy waiting:
 * every operation is a bounded atomic update on static storage.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <machine/atomic.h>
#include "iface_control.h"
#include "iface_native_fault.h"

#define NF_SLOTS 4U

struct nf_slot {
	volatile u_int		claimed;
	volatile uintptr_t	owner;		/* key thread; published last */
	const struct iface_context *ctx;
	struct iface_native_plan plan;
	volatile u_int		enters[IFACE_NSITE_COUNT];
	volatile u_int		started[IFACE_NSITE_COUNT];
	volatile u_int		completed[IFACE_NSITE_COUNT];
	volatile u_int		injected[IFACE_NSITE_COUNT];
	volatile u_int		cancelled[IFACE_NSITE_COUNT];
	int			last_error[IFACE_NSITE_COUNT];
	unsigned int		last_reason[IFACE_NSITE_COUNT];
	long			last_result[IFACE_NSITE_COUNT];
	volatile u_long		pages_acquired;
	volatile u_long		pages_released;
	volatile u_long		pages_wired_at_release;
};

static struct nf_slot nf_slots[NF_SLOTS];

/* Only sites that create a new native resource can be aborted by cancellation. */
#define NF_CANCEL_SITES \
	((1U << IFACE_NSITE_PAGE_ALLOC) | (1U << IFACE_NSITE_PAGE_WAIT) | \
	(1U << IFACE_NSITE_VM_MAP_INSERT) | (1U << IFACE_NSITE_VMSPACE_EXEC) | \
	(1U << IFACE_NSITE_FORK1) | (1U << IFACE_NSITE_THREAD_ALLOC) | \
	(1U << IFACE_NSITE_KERN_THR_ALLOC))

static struct nf_slot *
nf_find(struct thread *key)
{
	unsigned int i;

	for (i = 0; i < NF_SLOTS; i++) {
		if (atomic_load_acq_ptr(&nf_slots[i].owner) == (uintptr_t)key)
			return (&nf_slots[i]);
	}
	return (NULL);
}

int
iface_native_arm(struct iface_context *ctx, struct thread *key,
    const struct iface_native_plan *plan)
{
	struct nf_slot *slot;
	unsigned int i;

	if (key == NULL)
		key = curthread;
	if (ctx == NULL || plan == NULL)
		return (EINVAL);
	for (i = 0; i < IFACE_NSITE_COUNT; i++) {
		if (plan->fail_ordinal[i] != 0 && plan->fail_errno[i] == 0)
			return (EINVAL);
	}
	if (nf_find(key) != NULL)
		return (EBUSY);
	for (i = 0; i < NF_SLOTS; i++) {
		if (atomic_cmpset_int(&nf_slots[i].claimed, 0, 1) != 0)
			break;
	}
	if (i == NF_SLOTS)
		return (EBUSY);
	slot = &nf_slots[i];
	/* Claimed but unowned: no thunk can match it while it is initialized. */
	bzero(__DEVOLATILE(void *, slot->enters), sizeof(slot->enters));
	bzero(__DEVOLATILE(void *, slot->started), sizeof(slot->started));
	bzero(__DEVOLATILE(void *, slot->completed), sizeof(slot->completed));
	bzero(__DEVOLATILE(void *, slot->injected), sizeof(slot->injected));
	bzero(__DEVOLATILE(void *, slot->cancelled), sizeof(slot->cancelled));
	bzero(slot->last_error, sizeof(slot->last_error));
	bzero(slot->last_reason, sizeof(slot->last_reason));
	bzero(slot->last_result, sizeof(slot->last_result));
	slot->pages_acquired = 0;
	slot->pages_released = 0;
	slot->pages_wired_at_release = 0;
	slot->plan = *plan;
	slot->ctx = ctx;
	atomic_store_rel_ptr(&slot->owner, (uintptr_t)key);
	return (0);
}

static void
nf_copy(const struct nf_slot *slot, struct iface_native_report *report)
{
	unsigned int i;

	bzero(report, sizeof(*report));
	for (i = 0; i < IFACE_NSITE_COUNT; i++) {
		report->enters[i] = slot->enters[i];
		report->started[i] = slot->started[i];
		report->completed[i] = slot->completed[i];
		report->injected[i] = slot->injected[i];
		report->cancelled[i] = slot->cancelled[i];
		report->last_error[i] = slot->last_error[i];
		report->last_reason[i] = slot->last_reason[i];
		report->last_result[i] = slot->last_result[i];
	}
	report->pages_acquired = slot->pages_acquired;
	report->pages_released = slot->pages_released;
	report->pages_wired_at_release = slot->pages_wired_at_release;
}

int
iface_native_snapshot(struct thread *key, struct iface_native_report *report)
{
	struct nf_slot *slot;

	slot = nf_find(key != NULL ? key : curthread);
	if (slot == NULL)
		return (ENOENT);
	nf_copy(slot, report);
	return (0);
}

int
iface_native_finish(struct thread *key, struct iface_native_report *report)
{
	struct nf_slot *slot;

	slot = nf_find(key != NULL ? key : curthread);
	if (slot == NULL)
		return (ENOENT);
	atomic_store_rel_ptr(&slot->owner, 0);
	if (report != NULL)
		nf_copy(slot, report);
	slot->ctx = NULL;
	atomic_store_rel_int(&slot->claimed, 0);
	return (0);
}

void
iface_native_report_add(struct iface_native_report *total,
    const struct iface_native_report *part)
{
	unsigned int i;

	for (i = 0; i < IFACE_NSITE_COUNT; i++) {
		total->enters[i] += part->enters[i];
		total->started[i] += part->started[i];
		total->completed[i] += part->completed[i];
		total->injected[i] += part->injected[i];
		total->cancelled[i] += part->cancelled[i];
		if (part->last_reason[i] != IFACE_NATIVE_REASON_NONE) {
			total->last_error[i] = part->last_error[i];
			total->last_reason[i] = part->last_reason[i];
		}
		if (part->completed[i] != 0)
			total->last_result[i] = part->last_result[i];
	}
	total->pages_acquired += part->pages_acquired;
	total->pages_released += part->pages_released;
	total->pages_wired_at_release += part->pages_wired_at_release;
}

void
iface_native_report_format(const struct iface_native_report *report,
    char *buffer, size_t length)
{
	static const char *const names[IFACE_NSITE_COUNT] = {
		"alloc", "reclaim", "wait", "free", "mapins", "maprem",
		"vmexec", "fork1", "tdalloc", "thralloc"
	};
	char part[48];
	unsigned int i;

	if (length == 0)
		return;
	buffer[0] = '\0';
	for (i = 0; i < IFACE_NSITE_COUNT; i++) {
		if (report->enters[i] == 0)
			continue;
		snprintf(part, sizeof(part), "%s e%u s%u d%u i%u c%u; ",
		    names[i], report->enters[i], report->started[i],
		    report->completed[i], report->injected[i],
		    report->cancelled[i]);
		strlcat(buffer, part, length);
	}
	snprintf(part, sizeof(part), "pg acq%lu rel%lu wired%lu",
	    report->pages_acquired, report->pages_released,
	    report->pages_wired_at_release);
	strlcat(buffer, part, length);
}

int
iface_native_fault_enter(enum iface_native_site site, int cancel_value)
{
	struct nf_slot *slot;
	unsigned int ordinal, first, count;

	if ((unsigned int)site >= IFACE_NSITE_COUNT)
		return (0);
	slot = nf_find(curthread);
	if (slot == NULL)
		return (0);
	ordinal = atomic_fetchadd_int(&slot->enters[site], 1) + 1;
	if (cancel_value != 0 && ((NF_CANCEL_SITES >> site) & 1U) != 0 &&
	    iface_case_cancelled((const struct iface_context *)slot->ctx)) {
		atomic_add_int(&slot->cancelled[site], 1);
		slot->last_error[site] = cancel_value;
		slot->last_reason[site] = IFACE_NATIVE_REASON_CANCELLED;
		return (cancel_value);
	}
	first = slot->plan.fail_ordinal[site];
	count = slot->plan.fail_count[site] != 0 ? slot->plan.fail_count[site] : 1;
	if (first != 0 && ordinal >= first && ordinal - first < count) {
		atomic_add_int(&slot->injected[site], 1);
		slot->last_error[site] = slot->plan.fail_errno[site];
		slot->last_reason[site] = IFACE_NATIVE_REASON_INJECTED;
		return (slot->plan.fail_errno[site]);
	}
	atomic_add_int(&slot->started[site], 1);
	return (0);
}

void
iface_native_fault_done(enum iface_native_site site, long result, u_long pages)
{
	struct nf_slot *slot;

	if ((unsigned int)site >= IFACE_NSITE_COUNT)
		return;
	slot = nf_find(curthread);
	if (slot == NULL)
		return;
	slot->last_result[site] = result;
	if (site == IFACE_NSITE_PAGE_ALLOC && result != 0)
		atomic_add_long(&slot->pages_acquired, pages);
	else if (site == IFACE_NSITE_PAGE_FREE) {
		atomic_add_long(&slot->pages_released, pages);
		atomic_add_long(&slot->pages_wired_at_release, (u_long)result);
	}
	atomic_add_int(&slot->completed[site], 1);
}
