#ifndef KFSW_SERVICES_EVENT_H
#define KFSW_SERVICES_EVENT_H

/**
 * @addtogroup kfsw_services_event
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if CONFIG_KFSW_PARAM
#include <kfsw/services/parameter.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file
 * @brief RAM record of numeric events, separate from the console log.
 *
 * Each event has an ID, timestamp, sequence number and small payload. The ring
 * does not survive a reset.
 */

/** Component that produced an event. IDs are unique per source. */
enum kfsw_event_source {
	KFSW_EVENT_SOURCE_BOOT = 1,
	KFSW_EVENT_SOURCE_COMMAND = 2,
	KFSW_EVENT_SOURCE_FTP = 3,
	KFSW_EVENT_SOURCE_APP = 4,
	KFSW_EVENT_SOURCE_FBO = 5,
	KFSW_EVENT_SOURCE_GNDWDT = 6,
	KFSW_EVENT_SOURCE_RESMON = 7,
	KFSW_EVENT_SOURCE_TABLE = 8,
	KFSW_EVENT_SOURCE_SCRUB = 9,
	KFSW_EVENT_SOURCE_LIMITS = 10,
	KFSW_EVENT_SOURCE_FWU = 11,
	/** Health supervision. Health faults used KFSW_EVENT_SOURCE_APP before ICD 2. */
	KFSW_EVENT_SOURCE_HEALTH = 12,
	/** The highest source. The event ring and the journal refuse anything above. */
	KFSW_EVENT_SOURCE_LAST = KFSW_EVENT_SOURCE_HEALTH,
};

/** Event severity. */
enum kfsw_event_severity {
	KFSW_EVENT_INFO = 0,
	KFSW_EVENT_WARNING = 1,
	KFSW_EVENT_ERROR = 2,
	KFSW_EVENT_CRITICAL = 3,
};

/**
 * Payload bytes are stored as given. Payloads sent over a link are big-endian.
 */
#define KFSW_EVENT_MAX_PAYLOAD_SIZE 16U

/** One recorded event. */
struct kfsw_event_record {
	uint64_t monotonic_us;
	/** Monotonic across the whole service; a gap means records were lost. */
	uint32_t sequence;
	uint16_t source;
	uint16_t id;
	uint8_t severity;
	uint8_t payload_size;
	uint8_t payload[KFSW_EVENT_MAX_PAYLOAD_SIZE];
};

/** Retention classes. Boot classes cannot displace one another. */
enum kfsw_event_retention {
	KFSW_EVENT_ROUTINE,
	KFSW_EVENT_RESET,
	KFSW_EVENT_LASTWORDS,
	KFSW_EVENT_FAULT,
};

/** Classify the explicit boot, fault and recovery source/ID pairs. */
enum kfsw_event_retention kfsw_event_retention(uint16_t source, uint16_t id);

/** Service counters. */
struct kfsw_event_stats {
	/** Events accepted since start. */
	uint32_t recorded;
	/** Events rejected for an invalid payload size or source. */
	uint32_t rejected;
	/** Events overwritten when the ring was full. */
	uint32_t overwritten;
	/** Records currently held. */
	uint16_t held;
	/** Capacity of the ring. */
	uint16_t capacity;
	/** Protected records replaced by newer evidence of the same class. */
	uint32_t protected_overwritten;
};

typedef bool (*kfsw_event_visitor_t)(const struct kfsw_event_record *record, void *context);

/**
 * Record one event.
 *
 * Safe from any thread and never blocks. Each class replaces its oldest record when full.
 * Ordinary traffic cannot consume the boot or fault reservations.
 */
void kfsw_event_emit(enum kfsw_event_source source, uint16_t id, enum kfsw_event_severity severity,
		     const void *payload, size_t payload_size);

/** Visit held records, oldest first. */
void kfsw_event_visit(kfsw_event_visitor_t visitor, void *context);

/**
 * Copy one held record by age, where 0 is the most recent.
 *
 * Returns -ENOENT when fewer records are held than requested.
 */
int kfsw_event_get(uint16_t age, struct kfsw_event_record *record);

/** Copy the current counters. Returns 0, or -EINVAL when @p stats is NULL. */
int kfsw_event_get_stats(struct kfsw_event_stats *stats);

/** Discard held records. Counters are preserved. */
void kfsw_event_clear(void);

/** Short name for a severity, for shell output. */
const char *kfsw_event_severity_name(enum kfsw_event_severity severity);

/** Short name for a source, for shell output. */
const char *kfsw_event_source_name(enum kfsw_event_source source);

#if CONFIG_KFSW_PARAM
/** Parameter table of this service, in the service band. */
#define KFSW_EVENT_PARAM_TABLE_ID 27U
/** Parameter table name. */
#define KFSW_EVENT_PARAM_TABLE_NAME "event"

/** Event record counters. */
extern const struct kfsw_param_definition_set kfsw_event_param_definitions;
#endif

#ifdef __cplusplus
}
#endif

/** @} */

#endif
