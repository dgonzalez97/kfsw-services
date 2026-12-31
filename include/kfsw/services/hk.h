#ifndef KFSW_SERVICES_HK_H
#define KFSW_SERVICES_HK_H

/**
 * @defgroup kfsw_services_hk Housekeeping
 * @ingroup kfsw_services
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <kfsw/services/parameter.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Housekeeping parameter table. */
#define KFSW_HK_PARAM_TABLE_ID 33U
#define KFSW_HK_PARAM_TABLE_NAME "hk"

/** Wire format version; other versions are rejected. */
#define KFSW_HK_PROTOCOL_VERSION 1U

/** K-FSW retrieval classes: a three-bit value, lower classes retrieved first. */
#define KFSW_HK_CLASS_MAX 7U
#define KFSW_HK_CLASS_DEFAULT 4U
/** All eight retrieval classes selected. */
#define KFSW_HK_CLASS_MASK_ALL 0xFFU
/** Report selector for class-based retrieval across reports. */
#define KFSW_HK_REPORT_ALL 0xFFU

/** Bytes before the first value in a serialised sample. */
#define KFSW_HK_HEADER_SIZE 10U

/** Set when at least one entry could not be sampled and was zero-filled. */
#define KFSW_HK_FLAG_INCOMPLETE 0x01U

/**
 * Set when the node's clock was not set, so the timestamp is zero. Periodic
 * collection waits for the clock, so this only appears on manual collections.
 */
#define KFSW_HK_FLAG_CLOCK_UNSET 0x02U

/** Node number meaning the local node. */
#define KFSW_HK_NODE_LOCAL 0U

/** One value a report collects, by wire ID. */
struct kfsw_hk_entry {
	/** Node to read from, or KFSW_HK_NODE_LOCAL. */
	uint16_t node;
	/** KFSW_PARAM_ID(table, offset). */
	uint16_t param_id;
};

/** Collected values and collection start time. */
struct kfsw_hk_sample {
	uint32_t seconds;
	uint16_t sequence;
	uint8_t entry_count;
	uint8_t flags;
	uint16_t length;
	uint8_t data[CONFIG_KFSW_HK_SAMPLE_BYTES];
};

/**
 * A setting took effect in RAM, but its snapshot could not be saved.
 * Setters return this value; last_save_error holds the filesystem error.
 * A rejected snapshot is preserved until an explicit kfsw_hk_save().
 */
#define KFSW_HK_APPLIED_UNSAVED 1

/** Housekeeping state and counters. */
struct kfsw_hk_stats {
	uint32_t collections;
	uint32_t scheduled_attempts;
	/** Elapsed periodic slots skipped after a collection, saturating. */
	uint32_t missed_slots;
	/** Runtime settings differ from the last successful snapshot. */
	bool settings_dirty;
	int last_save_error;
	/**
	 * -EAGAIN while an older file waits for another node to give its widths.
	 * -ESTALE when a saved report names a parameter that no longer exists, or
	 * its store file cannot be continued: the rest is restored, and the file is
	 * kept until the next save.
	 */
	int last_load_error;
	uint32_t failures;
	uint32_t entries_failed;
	uint32_t overwritten;
	uint32_t last_seconds;
	uint8_t reports;
	/** Whether the wall clock is set. */
	bool clock_valid;
	/** Whether periodic collection is enabled. */
	bool enabled;
	/** Beacons put on the link since boot. */
	uint32_t beacons_sent;
	/** Beacons skipped because CSP buffers were short. */
	uint32_t beacons_skipped;
};

/** Prepare the service. Safe to call before CSP exists. */
int kfsw_hk_init(void);

/** True after restore finishes, including diagnostic operation with defaults. */
bool kfsw_hk_is_ready(void);

#if CONFIG_KFSW_HK_PERSISTENCE
/** Save current settings explicitly; permits replacing a rejected snapshot. */
int kfsw_hk_save(void);
#endif

/** Start collecting reports that have been given a period. */
int kfsw_hk_start(void);

#if CONFIG_KFSW_HK_CSP
/** Serve housekeeping requests from other nodes. Call after the router starts. */
int kfsw_hk_server_start(void);
#endif

/**
 * @brief Set the values a report collects, replacing the old definition.
 *
 * Every parameter must exist and the values must fit one sample. If not, the
 * definition is refused and the previous one stays. Uses class 4 by default.
 * -EBUSY means another definition kept reading its nodes for 20 s.
 */
int kfsw_hk_define(uint8_t report, const struct kfsw_hk_entry *entries, size_t count);

/**
 * Define a report with a retrieval class (0..7). Refuses larger values with
 * -ERANGE before changing anything. Replacing a definition discards its history.
 * Class affects retrieval only, never collection or scheduling.
 */
int kfsw_hk_define_class(uint8_t report, const struct kfsw_hk_entry *entries, size_t count,
			 uint8_t retrieval_class);

/** Read the class carried by a report definition; -ENOENT when undefined. */
int kfsw_hk_get_class(uint8_t report, uint8_t *retrieval_class);

/**
 * Read selected RAM samples across reports: lower class first, newest collection
 * first within each class. Bit n of class_mask selects class n; zero selects
 * nothing. Index counts from zero. Returns -ENOENT past selected history.
 */
int kfsw_hk_get_selected(uint8_t class_mask, uint16_t index, struct kfsw_hk_sample *sample);

/** Delete a report definition and its samples. */
int kfsw_hk_clear(uint8_t report);

/** Copy a report's definition. @p count is in and out. */
int kfsw_hk_get_definition(uint8_t report, struct kfsw_hk_entry *entries, size_t *count);

/**
 * @brief Collect a report now.
 *
 * Blocks while remote values are read. Don't call it from a parameter sample
 * callback, which holds the table lock this needs. Existing samples stay
 * readable meanwhile. Returns -EAGAIN and drops the sample if the definition
 * changed during the collection.
 */
int kfsw_hk_collect(uint8_t report);

/**
 * @brief Read back a collected sample, counting backwards from the newest.
 *
 * @p age of 0 is the most recent. Returns -ENOENT past what the ring holds.
 */
int kfsw_hk_get(uint8_t report, uint16_t age, struct kfsw_hk_sample *sample);

/** How many samples a report is currently holding. */
int kfsw_hk_depth(uint8_t report, uint16_t *depth);

/** Collect this report every @p period_ms, or stop when it is zero. */
int kfsw_hk_set_period(uint8_t report, uint32_t period_ms);

/** Read the configured period. */
int kfsw_hk_get_period(uint8_t report, uint32_t *period_ms);

/** Copy the service counters. Returns 0, or -EINVAL when @p stats is NULL. */
int kfsw_hk_get_stats(struct kfsw_hk_stats *stats);

/**
 * @brief Start or stop periodic collection.
 *
 * Definitions and samples are kept, and manual collection still works.
 *
 * @param enabled True to collect on each report's period.
 */
void kfsw_hk_set_enabled(bool enabled);

/**
 * @brief Store a report's samples in a file, written every @p interval_ms.
 *
 * The interval is capped by the ring depth so no sample is overwritten before
 * it is written. A store that is already running keeps its samples when the
 * interval changes.
 *
 * @param report Report index.
 * @param interval_ms Milliseconds between writes, or 0 to keep samples in RAM.
 * @retval 0 Storage configured.
 * @retval -EINVAL Unknown report.
 * @retval -ENOENT The report is not defined.
 * @retval -ERANGE The interval is below CONFIG_KFSW_HK_STORE_FLOOR_MS.
 * @retval -ENOSPC The file would not fit.
 * @retval -ENODEV There is no storage.
 */
int kfsw_hk_set_store(uint8_t report, uint32_t interval_ms);

/**
 * @brief Send a report's newest sample to a node periodically.
 *
 * The frame is the one a request gets, sent without a connection at low
 * priority, and skipped when CSP buffers are short. Nothing is sent while the
 * report is not collecting or the clock is not set.
 *
 * @param report Report index.
 * @param node Destination address.
 * @param interval_ms Milliseconds between beacons, or 0 to stop.
 * @retval 0 Configured.
 * @retval -EINVAL Unknown report, or an address outside 1..KFSW_CSP_BROADCAST_ADDRESS - 1.
 * @retval -ERANGE The interval is below CONFIG_KFSW_HK_BEACON_FLOOR_MS.
 */
int kfsw_hk_set_beacon(uint8_t report, uint16_t node, uint32_t interval_ms);

/**
 * @brief Read back a report's beacon destination and interval.
 *
 * @param report Report index.
 * @param[out] node Destination address.
 * @param[out] interval_ms Milliseconds between beacons, 0 when not beaconing.
 * @retval 0 Written.
 * @retval -EINVAL Unknown report or a NULL destination.
 */
int kfsw_hk_get_beacon(uint8_t report, uint16_t *node, uint32_t *interval_ms);

/**
 * @brief Stop storing a report and delete its file.
 *
 * Setting the interval to zero stops writing but keeps the file.
 *
 * @param report Report index.
 * @retval 0 Stopped, and the file is gone.
 * @retval -EINVAL Unknown report.
 */
int kfsw_hk_clear_store(uint8_t report);

/**
 * @brief Read back a report's store interval.
 *
 * @param report Report index.
 * @param[out] interval_ms Milliseconds between writes, 0 when RAM only.
 * @retval 0 The interval was written.
 * @retval -EINVAL Unknown report or NULL destination.
 */
int kfsw_hk_get_store(uint8_t report, uint32_t *interval_ms);

/**
 * @brief Whether periodic collection is enabled.
 *
 * @return True when reports with a period are being collected.
 */
bool kfsw_hk_enabled(void);

/**
 * Where stored samples are kept. File transfer already serves this directory
 * read-only, so an extract written here is downloadable without anything else.
 */
#define KFSW_HK_STORE_PATH "/kfsw/hk"

/** What a report's stored history holds right now. */
struct kfsw_hk_store_info {
	/** Bytes per stored record, fixed when the file was created. */
	uint16_t record_size;
	/** Slots the file has. */
	uint32_t capacity;
	/** Slots that hold a record. */
	uint16_t records;
	/** Sequence of the oldest readable record. */
	uint16_t oldest;
	/** Sequence of the newest. */
	uint16_t newest;
	/** Milliseconds between writes, 0 when the report is RAM only. */
	uint32_t interval_ms;
};

/**
 * Which stored records to read. A zeroed filter, apart from the report, selects
 * everything the file holds.
 *
 * Sequence numbers wrap at 16 bits, so a window is compared as a signed
 * difference: a range that straddles the wrap still selects what it should.
 */
struct kfsw_hk_store_filter {
	/** Report to read. */
	uint8_t report;
	/** Read from this sequence on; 0 means from the oldest kept. */
	uint16_t from_sequence;
	/** Stop after this sequence; 0 means up to the newest. */
	uint16_t to_sequence;
	/** Only records collected at or after this time; 0 means no bound. */
	uint32_t from_seconds;
	/** Only records collected at or before this time; 0 means no bound. */
	uint32_t to_seconds;
	/** Skip records carrying any of these flags, such as KFSW_HK_FLAG_INCOMPLETE. */
	uint8_t without_flags;
};

/**
 * @brief Read what a report's stored history holds.
 *
 * @param report Report index.
 * @param[out] info Destination.
 * @retval 0 Written.
 * @retval -EINVAL Unknown report or a NULL destination.
 * @retval -ENODEV There is no storage.
 * @retval -ENOENT The report has no file.
 * @retval -EBADMSG The file is not this report's store.
 */
int kfsw_hk_store_query(uint8_t report, struct kfsw_hk_store_info *info);

/**
 * @brief Count the stored records a filter selects.
 *
 * @param filter What to select.
 * @param[out] records How many match.
 * @return The codes of @ref kfsw_hk_store_query.
 */
int kfsw_hk_store_count(const struct kfsw_hk_store_filter *filter, uint16_t *records);

/**
 * @brief Read one stored record a filter selects, oldest first.
 *
 * The sample is the one @ref kfsw_hk_get would have returned when it was
 * collected, so the same printer and the same remote reply serve both.
 *
 * @param filter What to select.
 * @param index Position among the matching records, 0 being the oldest.
 * @param[out] sample Destination.
 * @retval 0 Written.
 * @retval -ENOENT Fewer records match than @p index asks for.
 * @return Otherwise the codes of @ref kfsw_hk_store_query.
 */
int kfsw_hk_store_read(const struct kfsw_hk_store_filter *filter, uint16_t index,
		       struct kfsw_hk_sample *sample);

/**
 * @brief Write the stored records a filter selects to a file, for downlink.
 *
 * The file is a 20-byte header (magic `KHKD`, version, report, record size,
 * record count, the first and last sequence, and a CRC32) followed by the
 * matching records unchanged, so the ground decodes them with the report
 * definition it already has. It is written beside the target and renamed over
 * it, so an interrupted extract leaves the previous file.
 *
 * @param filter What to select.
 * @param path File to write.
 * @param[out] records How many were written. May be NULL.
 * @retval 0 The file holds the selected records.
 * @retval -EINVAL A NULL argument, or a path that is empty or too long.
 * @retval -ENOENT Nothing matched, and no file was written.
 * @retval <0 An errno from the filesystem; any previous file is unchanged.
 * @return Otherwise the codes of @ref kfsw_hk_store_query.
 */
int kfsw_hk_store_extract(const struct kfsw_hk_store_filter *filter, const char *path,
			  uint16_t *records);

/** Definitions this service publishes as parameter table 33. */
extern const struct kfsw_param_definition_set kfsw_hk_param_definitions;

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* KFSW_SERVICES_HK_H */
