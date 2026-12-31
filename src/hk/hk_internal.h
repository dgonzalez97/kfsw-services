#ifndef KFSW_HK_INTERNAL_H
#define KFSW_HK_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <kfsw/services/hk.h>

/* Collection snapshot: no history ring or scheduling state. */
struct kfsw_hk_definition {
	struct kfsw_hk_entry entries[CONFIG_KFSW_HK_ENTRIES];
	uint16_t widths[CONFIG_KFSW_HK_ENTRIES];
	uint16_t offsets[CONFIG_KFSW_HK_ENTRIES];
	uint16_t payload_bytes;
	uint16_t sequence;
	uint8_t entry_count;
	uint8_t retrieval_class;
};

/** Report definition, schedule and sample ring. */
struct kfsw_hk_report {
	struct kfsw_hk_entry entries[CONFIG_KFSW_HK_ENTRIES];
	/* Resolved when the report is defined. */
	uint16_t widths[CONFIG_KFSW_HK_ENTRIES];
	uint16_t offsets[CONFIG_KFSW_HK_ENTRIES];
	uint8_t entry_count;
	uint8_t retrieval_class;
	bool defined;
	uint16_t payload_bytes;
	uint32_t period_ms;
	int64_t next_uptime_ms;

	struct kfsw_hk_sample ring[CONFIG_KFSW_HK_HISTORY];
	uint64_t collected_order[CONFIG_KFSW_HK_HISTORY];
	uint16_t held;
	uint16_t next_slot;
	uint16_t sequence;
};

struct kfsw_hk_report *kfsw_hk_report_at(uint8_t report);
void kfsw_hk_lock(void);
void kfsw_hk_unlock(void);
void kfsw_hk_count_overwritten(void);

struct kfsw_hk_due {
	uint64_t revision;
	int64_t uptime_ms;
	uint32_t period_ms;
};

int kfsw_hk_config_begin(void);
int kfsw_hk_config_end(int result);

/** Wire width of a value from its declaration; zero for a type HK can't carry. */
size_t kfsw_hk_entry_width(enum kfsw_param_type type, uint16_t array_size);

/** One descriptor deadline for a definition or an entire restore. */
int64_t kfsw_hk_definition_deadline(void);

/**
 * Check a definition and lay out its sample.
 *
 * With @p remote_widths NULL, another node is asked for the widths of its
 * entries, which can take CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS. Otherwise those
 * widths are used and no node is asked; a zero one gives -EAGAIN.
 */
int kfsw_hk_prepare_definition(uint8_t report, const struct kfsw_hk_entry *entries, size_t count,
			       const uint16_t *remote_widths, struct kfsw_hk_definition *definition,
			       int64_t deadline);
void kfsw_hk_wake(void);
bool kfsw_hk_schedule_take(uint8_t report, int64_t now, struct kfsw_hk_due *due);
void kfsw_hk_schedule_finish(uint8_t report, const struct kfsw_hk_due *due, int64_t now);
int64_t kfsw_hk_schedule_wait(int64_t now);
int64_t kfsw_hk_next_due(int64_t due, uint32_t period, int64_t now);

/** Serialise one collection into @p sample. Takes the clock and the values. */
int kfsw_hk_collect_report(const struct kfsw_hk_definition *entry, struct kfsw_hk_sample *sample,
			   uint32_t *failures);

/** Serialise one value at its fixed width, big-endian. */
bool kfsw_hk_clock_valid(void);

void kfsw_hk_write_value(uint8_t *out, size_t width, const struct kfsw_param_value *value);

/** Count one entry that could not be read. */
/* Lock order: collection, storage, HK. Never hold HK during I/O. */
void kfsw_hk_storage_lock(void);
void kfsw_hk_storage_unlock(void);

#if CONFIG_KFSW_PARAM_CSP
static inline bool kfsw_hk_same_table(const struct kfsw_hk_entry *a, const struct kfsw_hk_entry *b)
{
	return a->node == b->node && (a->param_id >> 8) == (b->param_id >> 8);
}

/** Collect the entries sharing the source node and table. */
int kfsw_hk_collect_remote(const struct kfsw_hk_definition *entry,
			   const struct kfsw_hk_entry *source, struct kfsw_hk_sample *sample,
			   uint32_t *failures, int64_t deadline);
#endif

#if CONFIG_KFSW_HK_PERSISTENCE
int kfsw_hk_persist_save(void);
uint64_t kfsw_hk_config_revision(void);
bool kfsw_hk_save_blocked(void);
void kfsw_hk_save_result(uint64_t revision, int result);
void kfsw_hk_restore_begin(void);
void kfsw_hk_restore_end(int result, bool lost_reports);
void kfsw_hk_restore_report(uint8_t report, const struct kfsw_hk_definition *definition,
			    uint32_t period_ms);
int kfsw_hk_persist_load(void);

/** A saved file waits for another node, and no setting changed since. */
bool kfsw_hk_restore_pending(void);
/** Ask the other nodes and finish that restore. Blocks; HK thread only. */
void kfsw_hk_persist_resolve(void);
#endif

#if CONFIG_KFSW_HK_STORE
/*
 * The stored history on disk: a header, then one fixed-size slot per sequence
 * number modulo the capacity. Both the writer and the reader need these.
 *
 *   0  magic "KHKS"
 *   4  format version
 *   5  report
 *   6  record size
 *   8  capacity
 *
 * A slot holds the report's frame unchanged, which carries its own version,
 * report, sequence and collection time, so a slot identifies itself.
 */
#define KFSW_HK_STORE_DIRECTORY KFSW_HK_STORE_PATH
#define KFSW_HK_STORE_MAGIC "KHKS"
#define KFSW_HK_STORE_MAGIC_SIZE 4U
#define KFSW_HK_STORE_VERSION 1U
#define KFSW_HK_STORE_HEADER_SIZE 12U

/** Path of a report's store file. */
void kfsw_hk_store_path(uint8_t report, char *out, size_t size);

int kfsw_hk_store_configure(uint8_t report, uint32_t interval_ms, uint32_t period_ms,
			    uint16_t record_size);
void kfsw_hk_store_set_period(uint8_t report, uint32_t period_ms);
uint32_t kfsw_hk_store_interval(uint8_t report);
void kfsw_hk_store_forget(uint8_t report);
int kfsw_hk_store_flush(uint8_t report, uint16_t next_sequence);
int kfsw_hk_store_bytes_needed(uint16_t record_size);
#if CONFIG_KFSW_HK_PERSISTENCE
int kfsw_hk_store_restore_prepare(uint8_t report, uint32_t interval_ms, uint32_t period_ms,
				  uint16_t record_size);
void kfsw_hk_store_restore_commit(void);
uint16_t kfsw_hk_store_restore_sequence(uint8_t report);
#endif
#endif

#if CONFIG_KFSW_HK_BEACON
void kfsw_hk_beacon_stats(uint32_t *sent, uint32_t *skipped);

/* Save a beacon setting, like a period. */
void kfsw_hk_beacon_restore(uint8_t report, uint16_t node, uint32_t interval_ms);
void kfsw_hk_beacon_tick(uint8_t report, int64_t now);
int64_t kfsw_hk_beacon_wait(uint8_t report, int64_t now);
#endif

#if CONFIG_KFSW_HK_CSP
int kfsw_hk_server_start(void);

/* Forward declaration, to keep the CSP headers out. */
struct csp_conn_s;
struct csp_packet_s;

/**
 * @brief Answer one request, sending a packet per sample on @p connection.
 *
 * Separate from the accept loop so tests can call it. Frees @p request.
 */
void kfsw_hk_serve_request(struct csp_conn_s *connection, struct csp_packet_s *request);
#endif

#endif /* KFSW_HK_INTERNAL_H */
