#ifndef KFSW_SERVICES_EVENT_IDS_H
#define KFSW_SERVICES_EVENT_IDS_H

/**
 * @file
 * @brief Stable evidence IDs, usable without enabling the producing services.
 */

/**
 * Event IDs of the boot service. IDs are never reused.
 */
enum kfsw_boot_event {
	/** Startup finished. Payload: reset cause big-endian u32, then a byte
	 *  that is non-zero when the cause could not be read. */
	KFSW_EVENT_BOOT_READY = 1,
	/** The previous run left a note. Payload: reason byte, then detail, uptime
	 *  in milliseconds and boot count, each a big-endian u32. */
	KFSW_EVENT_BOOT_LASTWORDS = 2,
};

/** Event IDs of this service. */
enum kfsw_gndwdt_event {
	/** No valid feed arrived before the timeout; a reset follows. */
	KFSW_EVENT_GNDWDT_EXPIRED = 1,
};

/** Event IDs of this service. */
enum kfsw_resmon_event {
	/** A thread reached the alert percentage. Payload: the percentage used,
	 *  then its unused bytes as a big-endian u32.
	 */
	KFSW_EVENT_RESMON_LOW_STACK = 1,
};

/** Event IDs of this service. */
enum kfsw_scrub_event {
	/** A region's image no longer matches its reference. Payload: the
	 *  region id, then the measured CRC32 as a big-endian u32.
	 */
	KFSW_EVENT_SCRUB_MISMATCH = 1,
};

/** Event source id of this service is KFSW_EVENT_SOURCE_LIMITS. */
enum kfsw_limits_event {
	/** A rule released its action. Payload: rule index, then the node as a
	 *  big-endian u16.
	 */
	KFSW_EVENT_LIMITS_FIRED = 1,
};

/** Event IDs of this service. */
enum kfsw_table_event {
	/** A file was refused; nothing was applied. */
	KFSW_EVENT_TABLE_REJECTED = 1,
	/** A file was adopted. */
	KFSW_EVENT_TABLE_LOADED = 2,
	/** The last load was undone. */
	KFSW_EVENT_TABLE_REVERTED = 3,
};

/** FWU evidence. Payload: state u8 (1 accepted, 2 completed, 3 failed),
 * signed result big-endian i32, attempts big-endian u32. */
enum kfsw_fwu_event {
	KFSW_EVENT_FWU_GOLDEN = 1,
};

#endif
