#ifndef KFSW_SERVICES_JOURNAL_H
#define KFSW_SERVICES_JOURNAL_H

/**
 * @defgroup kfsw_services_journal Persistent event journal
 * @ingroup kfsw_services
 * @{
 */

#include <kfsw/services/event.h>

/** A durable event. UTC is sampled when the worker writes, not in the emitter. */
struct kfsw_journal_record {
	uint64_t sequence;
	uint64_t boot;
	int64_t utc_seconds;
	bool utc_valid;
	struct kfsw_event_record event;
};

/** Journal status; counters saturate and describe this process (corrupt describes the last scan).
 */
struct kfsw_journal_stats {
	uint16_t held;
	uint16_t queued;
	uint32_t dropped;
	uint32_t invalid;
	uint32_t filtered;
	uint32_t refused;
	uint32_t protected_refused;
	uint32_t overwritten;
	uint32_t protected_overwritten;
	uint32_t errors;
	uint32_t corrupt;
	int last_error;
	bool ready;
};

/** Initialize once and start the writer. Failed storage initialization is retried. */
int kfsw_journal_start(void);

/** Queue a selected event without blocking. Safe in interrupt context. */
void kfsw_journal_submit(const struct kfsw_event_record *event);

/** Flush one bounded batch on the calling thread. Never call from interrupt context. */
int kfsw_journal_flush(void);

/** Read a committed record by age, newest first. No records are consumed. */
int kfsw_journal_get(uint16_t age, struct kfsw_journal_record *record);

/**
 * Read the oldest committed record newer than @p sequence. Unlike an age, a
 * sequence does not move when a record is added, so this is how to read several.
 * Returns -ENOENT when there is none.
 */
int kfsw_journal_get_after(uint64_t sequence, struct kfsw_journal_record *record);

/** Copy the current status. Returns 0, or -EINVAL when @p stats is NULL. */
int kfsw_journal_get_stats(struct kfsw_journal_stats *stats);

/** @} */

#endif
