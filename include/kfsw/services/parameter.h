#ifndef KFSW_SERVICES_PARAMETER_H
#define KFSW_SERVICES_PARAMETER_H

/**
 * @addtogroup kfsw_services_param
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <kfsw/services/ids.h>

#ifdef __cplusplus
extern "C" {
#endif

enum kfsw_param_type {
	KFSW_PARAM_U8,
	KFSW_PARAM_U16,
	KFSW_PARAM_U32,
	KFSW_PARAM_U64,
	KFSW_PARAM_I8,
	KFSW_PARAM_I16,
	KFSW_PARAM_I32,
	KFSW_PARAM_I64,
	KFSW_PARAM_X8,
	KFSW_PARAM_X16,
	KFSW_PARAM_X32,
	KFSW_PARAM_X64,
	KFSW_PARAM_FLOAT,
	KFSW_PARAM_DOUBLE,
	KFSW_PARAM_STRING,
	/** Fixed-length byte array, such as per-module log levels.
	 */
	KFSW_PARAM_DATA,
	KFSW_PARAM_INVALID,
};

union kfsw_param_scalar {
	uint8_t u8;
	uint16_t u16;
	uint32_t u32;
	uint64_t u64;
	int8_t i8;
	int16_t i16;
	int32_t i32;
	int64_t i64;
	float f32;
	double f64;
};

/** Longest string parameter, including the terminator. */
#define KFSW_PARAM_STRING_MAX CONFIG_KFSW_PARAM_STRING_MAX

/**
 * @brief Bytes one descriptor takes on the link.
 *
 * The record without the help text, which is not sent: the ground reads it
 * from the interface document.
 */
#define KFSW_PARAM_WIRE_BYTES 58U

/**
 * @brief Largest a table may be on the link.
 *
 * 4800 baud is the slowest link this has to work on, and carries 480 bytes a
 * second, so 2 KB is 4.2 seconds: inside the refresh budget with room for a
 * retry. A table that outgrows this is split, not carried.
 */
#define KFSW_PARAM_TABLE_WIRE_MAX 2048U

/**
 * @brief Longest description a parameter or a table may carry.
 *
 * A remote table listing carries the description on the wire and the receiver
 * holds it in a buffer this size, so a longer one makes the listing fail
 * rather than truncate. It also keeps a `param describe` line, which starts
 * the description at column 71, inside 140 columns.
 */
#define KFSW_PARAM_DESCRIPTION_MAX 64U

/**
 * @brief Refuse at build time a table too large for the slowest link.
 *
 * Place it next to the definition set it guards.
 */
#define KFSW_PARAM_TABLE_FITS_THE_LINK(definitions)                                                \
	BUILD_ASSERT(ARRAY_SIZE(definitions) * KFSW_PARAM_WIRE_BYTES <= KFSW_PARAM_TABLE_WIRE_MAX, \
		     "a parameter table must fit 2 KB on a 4800 baud link")

/** One typed value, with shared storage for text and bytes. */
struct kfsw_param_value {
	enum kfsw_param_type type;
	/** Bytes carried: the scalar width, or the string length with its terminator.
	 */
	size_t size;
	union kfsw_param_scalar scalar;
	union {
		/** String value.
		 * @details KFSW_PARAM_STRING includes a trailing NUL.
		 */
		char text[KFSW_PARAM_STRING_MAX];
		/** Raw data value.
		 * @details KFSW_PARAM_DATA uses size as the element count.
		 */
		uint8_t bytes[KFSW_PARAM_STRING_MAX];
	};
};

/**
 * Version of the interface the ground sees: parameter names, commands and
 * their replies. Raised once for each change a ground tool has to follow, and
 * readable on the node as the parameter param_icd_version.
 *
 * 2: prefixed names for the core and button tables (the former names still
 * resolve), the button table renamed to button, and a 64-bit uptime in
 * the info command reply.
 */
#define KFSW_ICD_VERSION 2U

/** Longest parameter name, excluding the terminator. Longer names are refused. */
#define KFSW_PARAM_NAME_MAX 32U

/** Largest offset addressable within one table. */
#define KFSW_PARAM_OFFSET_MAX 255U

struct kfsw_param_info {
	uint16_t node;
	/** Wire ID: table in the high byte, offset in the low byte. */
	uint16_t id;
	/** Table identifier. */
	uint8_t table;
	/** Byte offset of this parameter within its table. */
	uint8_t offset;
	uint16_t array_size;
	enum kfsw_param_type type;
	uint32_t flags;
	/** Table name, or NULL for a remote parameter whose table is unnamed. */
	const char *table_name;
	const char *name;
	const char *unit;
	const char *description;
	bool read_only;
};

/** One table as a whole. */
struct kfsw_param_table_info {
	/** Table identifier, 1..99. */
	uint8_t id;
	/** Stable lowercase table name. */
	const char *name;
	/** What the table holds, or NULL. */
	const char *description;
	/** Parameters registered in this table. */
	uint16_t count;
};

/** Parameter cannot be changed through local or remote set operations. */
#define KFSW_PARAM_FLAG_READ_ONLY 0x00000001UL
/** Parameter controls operator-selected configuration. */
#define KFSW_PARAM_FLAG_CONFIGURATION 0x00000004UL
/** Parameter reports build or runtime system identity. */
#define KFSW_PARAM_FLAG_SYSTEM_INFO 0x00000040UL
/** Parameter exists for diagnostic or test behavior. */
#define KFSW_PARAM_FLAG_DEBUG 0x00000200UL
/** User flag: the value survives reset. Uses the snapshot unless OWNER_STORE. */
#define KFSW_PARAM_FLAG_PERSISTENT 0x00010000UL
/** Owner persists writes; exclude from snapshot save/load and RAM defaults. */
#define KFSW_PARAM_FLAG_OWNER_STORE 0x00080000UL
/**
 * User flag: a write takes effect immediately. Set for every definition with a
 * change callback; a definition that reads its value every cycle can set it too.
 */
#define KFSW_PARAM_FLAG_LIVE 0x00020000UL

/** Remote writes need the PIN of this node; local writes remain permitted. */
#define KFSW_PARAM_FLAG_ACTIVATION 0x00100000UL

/** Parameter may be configured locally, but remote writes are refused. */
#define KFSW_PARAM_FLAG_LOCAL_ONLY 0x00040000UL

/**
 * Validate a proposed scalar value; return zero to accept it.
 * Validators must not change stored values or apply side effects. Packet preflight
 * may validate a value and later reject the packet. Apply accepted values in the
 * changed callback instead, or use apply for work that can fail.
 */
typedef int (*kfsw_param_validator_t)(const union kfsw_param_scalar *value);
/**
 * Validate a proposed string; return zero to accept it. Separate from the
 * scalar validator because a string does not fit the scalar union. The same
 * side-effect-free contract applies.
 */
typedef int (*kfsw_param_text_validator_t)(const char *text);
/**
 * Validate the whole proposed byte array; return zero to accept it. The same
 * side-effect-free contract as the scalar validator applies.
 */
typedef int (*kfsw_param_data_validator_t)(const uint8_t *data, size_t size);
/**
 * Apply a validated scalar before committing storage. Return zero on success or
 * a negative errno without changing owner state on failure. Runs under the table
 * lock and must not call the parameter API. Remote writes must contain only this
 * value. Registry initialization copies defaults without calling this callback.
 */
typedef int (*kfsw_param_apply_t)(const union kfsw_param_scalar *value);
/** Called after the stored scalar changes. */
typedef void (*kfsw_param_changed_t)(const union kfsw_param_scalar *value);
/** Called after the stored string changes. */
typedef void (*kfsw_param_text_changed_t)(const char *text);
/** Called after the stored byte array changes. */
typedef void (*kfsw_param_data_changed_t)(const uint8_t *data, size_t size);
/**
 * Refresh the stored value just before it is read. Runs under the table lock, so
 * it must not call the parameter API.
 */
typedef void (*kfsw_param_sample_t)(void *value);

/**
 * One parameter definition.
 *
 * The definition, its strings and its storage must stay valid while the service
 * runs. Defaults are copied into storage at init. Validators, appliers and
 * change callbacks run under the parameter lock, so they must not call the parameter
 * API.
 */
struct kfsw_param_definition {
	/** Byte offset within the table; unique inside it. */
	uint8_t offset;
	enum kfsw_param_type type;
	/**
	 * Storage in bytes: for a KFSW_PARAM_STRING the capacity with its
	 * terminator, for a KFSW_PARAM_DATA the element count. Left zero for a
	 * scalar, whose width comes from its type.
	 */
	uint16_t capacity;
	uint32_t flags;
	const char *name;
	/**
	 * The name this parameter had before it was renamed, or NULL. A lookup by
	 * name still finds it under this one, so a stored snapshot, a rule file or
	 * a ground script written for the old name keeps working. Listings carry
	 * only @c name.
	 */
	const char *former_name;
	const char *unit;
	const char *description;
	void *value;
	/**
	 * Default, validator and change callback. @c type selects the member that is
	 * read: the scalar one, the string one or the data one. They share storage
	 * because the definitions are a large part of the image.
	 */
	union {
		union kfsw_param_scalar default_value;
		/** Compiled default for a KFSW_PARAM_STRING; NULL means empty. */
		const char *default_text;
		/** Compiled default for a KFSW_PARAM_DATA; NULL means all zero. */
		const uint8_t *default_data;
	};
	union {
		kfsw_param_validator_t validate;
		kfsw_param_text_validator_t validate_text;
		kfsw_param_data_validator_t validate_data;
	};
	union {
		kfsw_param_changed_t changed;
		kfsw_param_text_changed_t changed_text;
		kfsw_param_data_changed_t changed_data;
	};
	/** Scalars only. */
	kfsw_param_apply_t apply;
	kfsw_param_sample_t sample;
};

/** One parameter table: a compile-time group of definitions. */
struct kfsw_param_definition_set {
	/** Table ID, in the band of the component that defines it. */
	uint8_t table;
	/** Stable lowercase table name, at most KFSW_PARAM_NAME_MAX. */
	const char *name;
	/** What the table holds, one short line for listings; may be NULL. */
	const char *description;
	const struct kfsw_param_definition *definitions;
	size_t count;
};

typedef bool (*kfsw_param_visitor_t)(const struct kfsw_param_info *info, void *context);
typedef bool (*kfsw_param_table_visitor_t)(const struct kfsw_param_table_info *info, void *context);

/**
 * Aggregate, validate, and enable the supplied component definition sets.
 * @retval -ENOTSUP A type is disabled or the configured snapshot cannot store
 * a persistent parameter. Owner-managed storage does not use the snapshot.
 */
int kfsw_param_init(const struct kfsw_param_definition_set *const *sets, size_t set_count);

/** Return whether the local parameter table was initialized successfully. */
bool kfsw_param_is_initialized(void);

/**
 * @brief Read a value of this parameter's type from text.
 *
 * The type in @p value chooses how the text is read and what range is
 * accepted. The scalar is written only when the whole text parses and fits.
 *
 * @retval 0 on success.
 * @retval -EINVAL when the text is not a value of that type.
 * @retval -ERANGE when it does not fit the type.
 * @retval -EMSGSIZE when a string or byte list exceeds the value buffer.
 */
int kfsw_param_parse_text(const char *text, struct kfsw_param_value *value);

/** Read a local parameter by name. */
int kfsw_param_get(const char *name, struct kfsw_param_value *value);

/** Write a local parameter after exact type and size validation. */
int kfsw_param_set(const char *name, const struct kfsw_param_value *value);

/** Validate and apply a local value without initiating a snapshot write. */
int kfsw_param_set_volatile(const char *name, const struct kfsw_param_value *value);

/**
 * @brief Read a parameter by its wire ID. Samples the value like kfsw_param_get().
 */
int kfsw_param_get_by_id(uint16_t id, struct kfsw_param_value *value);

/**
 * @brief Build the wire ID for a table and offset.
 */
#define KFSW_PARAM_ID(table, offset) ((uint16_t)(((uint16_t)(table) << 8) | (uint8_t)(offset)))

/**
 * @brief Read one local parameter's description by name.
 *
 * @param name Parameter name.
 * @param[out] info Destination description.
 *
 * @retval 0 The description was written.
 * @retval -EINVAL @p name or @p info is NULL.
 * @retval -EACCES The local table is not initialized.
 * @retval -ENOENT No parameter of that name is registered.
 */
int kfsw_param_get_info(const char *name, struct kfsw_param_info *info);

/** Visit local parameter descriptions, ordered by table then offset. */
int kfsw_param_visit(kfsw_param_visitor_t visitor, void *context);

/** Visit each registered local table once, in ascending identifier order. */
int kfsw_param_visit_tables(kfsw_param_table_visitor_t visitor, void *context);

/**
 * @brief Visit the tables another node carries, without its descriptors.
 *
 * One exchange instead of one for every parameter in them, and the names come
 * from the node, so a table this build does not carry is still named. The
 * description is NULL: it is not carried.
 *
 * @retval 0 when every table was visited.
 * @retval -ENOTSUP when the node does not answer this request.
 * @retval -EMSGSIZE when the node has more tables than one reply holds.
 */
int kfsw_param_remote_tables(uint16_t node, kfsw_param_table_visitor_t visitor, void *context);

/** Registered local tables. */
size_t kfsw_param_table_count(void);

/** Parameter counts and service counters. */
struct kfsw_param_stats {
	/** Parameters registered across every table. */
	uint16_t count;
	/** Tables registered. */
	uint16_t tables;
	/** Persistent parameters, including those saved by their owner. */
	uint16_t persistent;
	/** Snapshots written since boot. */
	uint32_t saves;
	/** Snapshot loads that failed for a reason other than absence. */
	uint32_t load_failures;
	/** Snapshot writes that failed, since boot. */
	uint32_t save_failures;
	/** Incoming CSP value requests dropped before the worker could accept them. */
	uint32_t requests_dropped;
	/** Extra outgoing read request packets after timeouts; saturates at UINT32_MAX since boot.
	 */
	uint32_t read_resends;
};

/** Read service counters. Returns -EINVAL for a NULL destination. */
int kfsw_param_get_stats(struct kfsw_param_stats *stats);

/** Parameter table of the parameter service, in the service band. */
#define KFSW_PARAM_PARAM_TABLE_ID 26U
/** Parameter table name. */
#define KFSW_PARAM_PARAM_TABLE_NAME "param"

/** Parameter service counters and settings. */
extern const struct kfsw_param_definition_set kfsw_param_param_definitions;

/** Read the live autosave setting under the parameter table mutex. Thread context only. */
bool kfsw_param_autosave_enabled(void);

/**
 * @brief Name of the band a table ID falls in.
 *
 * @return "core", "service", "module", or "invalid" for an unallocated value.
 */
const char *kfsw_param_band_name(uint8_t table);

/**
 * @brief How a parameter can be written, as letters.
 *
 *   r    read-only
 *   w    writable
 *   p    persistent: the value survives a reset
 *   b    boot: the write is read when the node next starts
 *
 * The returned pointer is a string literal.
 */
const char *kfsw_param_mode_name(uint32_t flags);

#if CONFIG_KFSW_PARAM_PERSISTENCE
/** Save snapshot-backed parameters atomically. Owner stores are separate. */
int kfsw_param_persist_save(void);

/** Update one snapshot-backed value, preserving all other saved entries. */
int kfsw_param_persist_save_one(const char *name);

/** True if the last load applied this value, including through its former name. */
bool kfsw_param_persist_restored(const char *name);

/**
 * Compare the current value against a fresh, validated read of the snapshot.
 * Returns zero on a match, -ENOENT for an absent value, -ESTALE for a
 * mismatch, or a negative error if the record cannot be checked.
 */
int kfsw_param_persist_verify(const char *name);

/**
 * Load a valid snapshot, ignoring unknown names and incompatible entries.
 * A snapshot holds only persistent values, and registration refuses a
 * persistent parameter with an apply callback, so no entry applies a fallible
 * scalar. Application errors are returned to the caller.
 */
int kfsw_param_persist_load(void);

/** Delete the active persistent snapshot and any abandoned temporary file. */
int kfsw_param_persist_clear(void);

/**
 * @brief Count table entries eligible for the shared parameter snapshot.
 *
 * @param table Table identifier.
 * @param[out] count Snapshot entries, excluding values stored by their owner.
 * @retval 0 Counted.
 * @retval -EINVAL NULL destination.
 * @retval -ENOENT No such table.
 */
int kfsw_param_persist_table_count(uint8_t table, uint16_t *count);

/** Space the last successfully written or loaded snapshot occupied, in bytes. */
uint32_t kfsw_param_persist_bytes(void);

/** Most space a snapshot is allowed to occupy, in bytes. */
uint32_t kfsw_param_persist_max_bytes(void);

/**
 * Restore snapshot parameters to compiled defaults in RAM; owner stores stay.
 * Registration refuses a persistent parameter with an apply callback, so the
 * reset applies no fallible scalar. Application errors are returned to the
 * caller.
 */
int kfsw_param_restore_defaults(void);
#endif

#if CONFIG_KFSW_PARAM_CSP
/**
 * Register the optional CSP parameter and parameter-list endpoints once.
 * With CONFIG_KFSW_CSP_HMAC_REQUIRE, unsigned writes and incoming cache updates
 * are dropped without a reply. Reads and list requests remain available.
 */
int kfsw_param_server_start(void);

/** Refresh a node's indexed v4 list; publish it only after count and CRC verification. */
int kfsw_param_remote_refresh(uint16_t node);

/** Read a scalar parameter with the bounded retry policy of kfsw_param_remote_get_many(). */
int kfsw_param_remote_get(uint16_t node, const char *name, struct kfsw_param_value *value);

/**
 * @brief Read several parameters from one node in as few exchanges as possible.
 *
 * The whole operation shares one time budget, and each receive is also limited
 * by CONFIG_KFSW_PARAM_TIMEOUT_MS. @p values must hold @p count entries. All
 * names are resolved before anything is requested. Returns 0 with every value
 * filled, or an errno if any value is missing.
 * Only -ETIMEDOUT is retried, with at most three total read attempts within
 * the original budget. When less than two receive limits remain, a receive waits
 * for half of the time left, so that a lost reply can still be asked for again.
 * Earlier batches may be read again; this is not a snapshot.
 */
int kfsw_param_remote_get_many(uint16_t node, const char *const *names, size_t count,
			       struct kfsw_param_value *values);

/** Same read with an absolute kfsw_time_monotonic_ms() deadline, including mutex waits. */
int kfsw_param_remote_get_many_until(uint16_t node, const char *const *names, size_t count,
				     struct kfsw_param_value *values, int64_t deadline);

/** Visit within an absolute uptime deadline. Copy names before returning from the callback.
 * The callback must not call remote PARAM operations or block indefinitely.
 */
int kfsw_param_remote_visit_until(uint16_t node, kfsw_param_visitor_t visitor, void *context,
				  int64_t deadline);

/**
 * Write a parameter on a selected CSP node.
 * @retval -EMSGSIZE The supplied type or size disagrees with the descriptor.
 * @retval -EBADMSG The reply was malformed.
 * @retval -EACCES The descriptor is read-only.
 * @retval -EPERM The parameter is protected and the write carried no PIN.
 * @retval -ERANGE The remote node refused the value. An older node does not answer.
 */
int kfsw_param_remote_set(uint16_t node, const char *name, const struct kfsw_param_value *value);

/**
 * Same write, quoting the PIN of the selected node. Only a write of a parameter
 * with KFSW_PARAM_FLAG_ACTIVATION carries it. A node from v1.2.5 or earlier
 * knows no PIN: it refuses the write or does not answer, and applies nothing.
 * @param node Node to write to.
 * @param name Parameter name on that node.
 * @param value New value.
 * @param pin Four digits, or NULL for none.
 * @retval -EINVAL The PIN does not have four characters.
 * @retval -EPERM The PIN is missing or wrong.
 */
int kfsw_param_remote_set_pin(uint16_t node, const char *name, const struct kfsw_param_value *value,
			      const char *pin);

/** Visit a node's descriptors. Copy borrowed strings before the callback returns. */
int kfsw_param_remote_visit(uint16_t node, kfsw_param_visitor_t visitor, void *context);

/**
 * @brief Visit one table of another node.
 *
 * A whole node does not fit the refresh budget on a slow link; one table
 * does.
 *
 * @retval 0 on success, a negative errno otherwise.
 * @retval -EINVAL when @p table is zero.
 */
int kfsw_param_remote_visit_table(uint16_t node, uint8_t table, kfsw_param_visitor_t visitor,
				  void *context);

/**
 * Visit one nonzero table before an absolute kfsw_time_monotonic_ms() deadline.
 * Reuse a complete cached table. A peer silent on the first table request
 * gets an indexed whole-node request within the same budget. Only descriptors
 * from the requested table reach the visitor. Copy names before returning.
 */
int kfsw_param_remote_visit_table_until(uint16_t node, uint8_t table, kfsw_param_visitor_t visitor,
					void *context, int64_t deadline);
#endif

/** Return a stable printable name for a K-FSW parameter type. */
const char *kfsw_param_type_name(enum kfsw_param_type type);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
