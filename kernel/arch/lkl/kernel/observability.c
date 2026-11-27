// SPDX-License-Identifier: GPL-2.0
#include <linux/types.h>
#include <asm/byteorder.h>
#include <linux/crc32.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/jump_label.h>
#include <linux/trace_events.h>
#include <linux/ktime.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include <asm/cpu.h>
#include <asm/host_ops.h>
#include "observability_internal.h"

#define LKL_KOBS_MAGIC 0x53424f4bU
#define LKL_KOBS_SCHEMA 1
#define LKL_KOBS_REVISION 3
#define LKL_KOBS_KIND_OBSERVER_READY 1
#define LKL_KOBS_KIND_HEALTH 2
#define LKL_KOBS_KIND_HOST_FINAL 3
#define LKL_KOBS_KIND_SYSCALLS 4
#define LKL_KOBS_HEALTH_INTERVAL (30 * HZ)

struct lkl_kobs_header_v1 {
	__le32 magic;
	__le16 schema;
	__le16 kind;
	__le32 length;
	u8 run_nonce[16];
	__le64 sequence;
	__le64 snapshot_id;
	__le16 part;
	__le16 parts;
	__le64 kernel_time_ns;
	__le32 payload_crc32c;
	__le32 schema_revision;
} __packed;

struct lkl_kobs_health_v1 {
	__le64 produced_records;
	__le64 emitted_records;
	__le64 emit_failures;
	__le64 exporter_held_ns;
	__le64 exporter_max_held_ns;
	__le32 milestone;
	__le32 reserved;
} __packed;

struct lkl_kobs_syscall_v1 {
	char comm[16];
	__le64 nr;
	__le32 scope;
	__le32 active;
	__le64 attempted;
	__le64 entered;
	__le64 completed;
	__le64 succeeded;
	__le64 failed;
	__le64 interrupted;
	__le64 service_ns;
	__le64 maximum_ns;
	__le64 bins[LKL_KOBS_SYSCALL_BINS];
	__le64 row_overflow;
	__le64 unmatched;
	__le64 aggregation_ns;
	__le64 aggregation_calls;
} __packed;

struct lkl_kobs_record_v1 {
	struct lkl_kobs_header_v1 header;
	u8 payload[sizeof(struct lkl_kobs_syscall_v1)];
} __packed;
static_assert(sizeof(struct lkl_kobs_header_v1) == 64);
static_assert(sizeof(struct lkl_kobs_health_v1) == 48);
static_assert(sizeof(struct lkl_kobs_syscall_v1) == 288);

DEFINE_STATIC_KEY_FALSE(lkl_observe_key);
static struct delayed_work lkl_kobs_health_work;
static bool lkl_kobs_requested;
static bool lkl_kobs_tracefs_requested;
static u8 lkl_kobs_nonce[16];
static u64 lkl_kobs_sequence;
static u64 lkl_kobs_snapshot;
static u64 lkl_kobs_emitted;
static bool lkl_kobs_final_emitted;
static u64 lkl_kobs_emit_failures;
static u64 lkl_kobs_exporter_ns;
static u64 lkl_kobs_exporter_max_ns;

static u32 lkl_kobs_crc32c(const void *data, size_t length)
{
	return __crc32c_le(~0U, data, length) ^ ~0U;
}

static int lkl_kobs_emit_record(u16 kind, u64 snapshot, u16 part, u16 parts,
				u64 kernel_time_ns, const void *payload,
				size_t payload_length)
{
	struct lkl_kobs_record_v1 record;
	size_t length = sizeof(record.header) + payload_length;
	u64 start_ns, elapsed_ns;
	int ret;

	if (!static_branch_unlikely(&lkl_observe_key))
		return -EOPNOTSUPP;
	if (!lkl_ops->observability_emit)
		return -ENOSYS;
	if (payload_length > sizeof(record.payload))
		return -E2BIG;

	memset(&record, 0, sizeof(record));
	record.header.magic = cpu_to_le32(LKL_KOBS_MAGIC);
	record.header.schema = cpu_to_le16(LKL_KOBS_SCHEMA);
	record.header.kind = cpu_to_le16(kind);
	record.header.length = cpu_to_le32(length);
	memcpy(record.header.run_nonce, lkl_kobs_nonce,
	       sizeof(record.header.run_nonce));
	record.header.sequence = cpu_to_le64(++lkl_kobs_sequence);
	record.header.snapshot_id = cpu_to_le64(snapshot);
	record.header.part = cpu_to_le16(part);
	record.header.parts = cpu_to_le16(parts);
	record.header.kernel_time_ns = cpu_to_le64(kernel_time_ns);
	record.header.schema_revision = cpu_to_le32(LKL_KOBS_REVISION);
	memcpy(record.payload, payload, payload_length);
	record.header.payload_crc32c = cpu_to_le32(lkl_kobs_crc32c(
		record.payload, payload_length));

	start_ns = lkl_ops->time();
	ret = lkl_ops->observability_emit(lkl_ops->observability_opaque,
		&record, length);
	elapsed_ns = lkl_ops->time() - start_ns;
	lkl_kobs_exporter_ns += elapsed_ns;
	if (elapsed_ns > lkl_kobs_exporter_max_ns)
		lkl_kobs_exporter_max_ns = elapsed_ns;
	if (ret == 0)
		lkl_kobs_emitted++;
	else
		lkl_kobs_emit_failures++;
	return ret;
}

static void lkl_kobs_fill_syscall(struct lkl_kobs_syscall_v1 *payload,
				  const struct lkl_kobs_syscall_export *source)
{
	unsigned int index;

	memset(payload, 0, sizeof(*payload));
	memcpy(payload->comm, source->comm, sizeof(payload->comm));
	payload->nr = cpu_to_le64(source->nr);
	payload->scope = cpu_to_le32(source->scope);
	payload->active = cpu_to_le32(lkl_kobs_syscall_active());
	payload->attempted = cpu_to_le64(source->metric.attempted);
	payload->entered = cpu_to_le64(source->metric.entered);
	payload->completed = cpu_to_le64(source->metric.completed);
	payload->succeeded = cpu_to_le64(source->metric.succeeded);
	payload->failed = cpu_to_le64(source->metric.failed);
	payload->interrupted = cpu_to_le64(source->metric.interrupted);
	payload->service_ns = cpu_to_le64(source->metric.service_ns);
	payload->maximum_ns = cpu_to_le64(source->metric.maximum_ns);
	for (index = 0; index < LKL_KOBS_SYSCALL_BINS; index++)
		payload->bins[index] = cpu_to_le64(source->metric.bins[index]);
	payload->row_overflow = cpu_to_le64(lkl_kobs_syscall_row_overflow());
	payload->unmatched = cpu_to_le64(lkl_kobs_syscall_unmatched());
	payload->aggregation_ns = cpu_to_le64(lkl_kobs_syscall_aggregation_ns());
	payload->aggregation_calls =
		cpu_to_le64(lkl_kobs_syscall_aggregation_calls());
}

static int lkl_kobs_emit_snapshot(u16 milestone)
{
	struct lkl_kobs_health_v1 health;
	struct lkl_kobs_syscall_export source;
	struct lkl_kobs_syscall_v1 payload;
	u16 rows = milestone == LKL_KOBS_KIND_HEALTH ||
		milestone == LKL_KOBS_KIND_HOST_FINAL ?
		lkl_kobs_syscall_export_count() : 0;
	u16 parts = rows + 1;
	u64 snapshot = ++lkl_kobs_snapshot;
	u64 now = ktime_get_ns();
	int first_error = 0;
	int ret;
	u16 index;

	memset(&health, 0, sizeof(health));
	health.produced_records = cpu_to_le64(lkl_kobs_sequence + 1);
	health.emitted_records = cpu_to_le64(lkl_kobs_emitted + 1);
	health.emit_failures = cpu_to_le64(lkl_kobs_emit_failures);
	health.exporter_held_ns = cpu_to_le64(lkl_kobs_exporter_ns);
	health.exporter_max_held_ns = cpu_to_le64(lkl_kobs_exporter_max_ns);
	health.milestone = cpu_to_le32(milestone);
	ret = lkl_kobs_emit_record(milestone, snapshot, 1, parts, now,
		&health, sizeof(health));
	if (ret)
		first_error = ret;

	for (index = 0; index < rows; index++) {
		ret = lkl_kobs_syscall_export(index, &source);
		if (ret) {
			if (!first_error)
				first_error = ret;
			continue;
		}
		lkl_kobs_fill_syscall(&payload, &source);
		ret = lkl_kobs_emit_record(LKL_KOBS_KIND_SYSCALLS, snapshot,
			index + 2, parts, now, &payload, sizeof(payload));
		if (ret && !first_error)
			first_error = ret;
	}
	return first_error;
}

static void lkl_kobs_health_worker(struct work_struct *work)
{
	(void)work;
	lkl_kobs_emit_snapshot(LKL_KOBS_KIND_HEALTH);
	schedule_delayed_work(&lkl_kobs_health_work,
		LKL_KOBS_HEALTH_INTERVAL);
}

static int __init lkl_kobs_param(char *value)
{
	if (value && (!strcmp(value, "on") || !strcmp(value, "1")))
		lkl_kobs_requested = true;
	return 0;
}
early_param("lkl_observe", lkl_kobs_param);

static int __init lkl_kobs_tracefs_param(char *value)
{
	if (value && (!strcmp(value, "on") || !strcmp(value, "1")))
		lkl_kobs_tracefs_requested = true;
	return 0;
}
early_param("lkl_observe_tracefs", lkl_kobs_tracefs_param);

static int __init lkl_kobs_init(void)
{
	int ret;

	if (!lkl_kobs_requested)
		return 0;
	static_branch_enable(&lkl_observe_key);
	memcpy(lkl_kobs_nonce, lkl_ops->observability_run_nonce,
	       sizeof(lkl_kobs_nonce));
	INIT_DELAYED_WORK(&lkl_kobs_health_work, lkl_kobs_health_worker);
	ret = lkl_kobs_syscalls_init();
	if (ret) {
		static_branch_disable(&lkl_observe_key);
		return ret;
	}
	if (lkl_kobs_tracefs_requested) {
		ret = trace_set_clr_event("raw_syscalls", "sys_enter", 1);
		if (!ret)
			ret = trace_set_clr_event("raw_syscalls", "sys_exit", 1);
		if (ret) {
			trace_set_clr_event("raw_syscalls", "sys_enter", 0);
			lkl_kobs_syscalls_exit();
			static_branch_disable(&lkl_observe_key);
			return ret;
		}
	}
	lkl_kobs_emit_snapshot(LKL_KOBS_KIND_OBSERVER_READY);
	schedule_delayed_work(&lkl_kobs_health_work,
		LKL_KOBS_HEALTH_INTERVAL);
	return 0;
}
late_initcall(lkl_kobs_init);

int lkl_observability_snapshot(unsigned int kind)
{
	int ret;

	if (!static_branch_unlikely(&lkl_observe_key))
		return -EOPNOTSUPP;
	if (kind != LKL_KOBS_KIND_HOST_FINAL)
		return -EINVAL;
	ret = lkl_cpu_try_get();
	if (ret <= 0)
		return ret == 0 ? -EAGAIN : ret;
	if (lkl_kobs_final_emitted) {
		lkl_cpu_put();
		return 0;
	}
	cancel_delayed_work(&lkl_kobs_health_work);
	lkl_kobs_final_emitted = true;
	ret = lkl_kobs_emit_snapshot(kind);
	lkl_cpu_put();
	return ret;
}
