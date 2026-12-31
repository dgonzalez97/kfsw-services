#ifndef KFSW_SERVICES_PARAMETER_INTERNAL_H
#define KFSW_SERVICES_PARAMETER_INTERNAL_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include <kfsw/services/parameter.h>

/* Replies to a write, beside libparam's acknowledgement. */
#define KFSW_PARAM_PUSH_DENIED 0x02U
#define KFSW_PARAM_PUSH_REFUSED 0x04U
/* In a write: the sender knows KFSW_PARAM_PUSH_REFUSED. Another libparam client
 * takes any reply for success, so without this flag a refused value stays
 * unanswered.
 */
#define KFSW_PARAM_PUSH_TELL 0x08U
/* In a write: the last KFSW_AUTHORITY_PIN_SIZE bytes are the PIN of the target,
 * after the queue and the optional hardware ID. A node without this flag reads
 * them as a broken queue and applies nothing.
 */
#define KFSW_PARAM_PUSH_PIN 0x10U

#define KFSW_PARAM_MAX_DEFINITIONS CONFIG_KFSW_PARAM_MAX_DEFINITIONS
#define KFSW_PARAM_MAX_TABLES CONFIG_KFSW_PARAM_MAX_TABLES

struct kfsw_param_entry {
	struct kfsw_param_info info;
	const struct kfsw_param_definition *definition;
};

/* Registry indexes stay fixed after initialization. One bit per local value. */
struct kfsw_param_selection {
	uint8_t bits[(KFSW_PARAM_MAX_DEFINITIONS + 7U) / 8U];
};

static inline void kfsw_param_select(struct kfsw_param_selection *selection, size_t index)
{
	selection->bits[index / 8U] |= (uint8_t)(1U << (index % 8U));
}

static inline bool kfsw_param_selected(const struct kfsw_param_selection *selection, size_t index)
{
	return (selection->bits[index / 8U] & (1U << (index % 8U))) != 0U;
}

bool kfsw_param_take_changes(struct kfsw_param_selection *selection);
int kfsw_param_persist_selected(const struct kfsw_param_selection *selection);

static inline bool kfsw_param_uses_snapshot(uint32_t flags)
{
	return ((flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U) &&
	       ((flags & KFSW_PARAM_FLAG_OWNER_STORE) == 0U);
}

/** Compose the wire identifier from a table and an offset inside it. */
/* The public spelling; kept as an alias so the two cannot drift apart. */
#define KFSW_PARAM_WIRE_ID(table, offset) KFSW_PARAM_ID(table, offset)

void kfsw_param_table_lock(void);
void kfsw_param_table_unlock(void);
int kfsw_param_table_lock_until(int64_t deadline);

size_t kfsw_param_entry_count(void);
const struct kfsw_param_entry *kfsw_param_entry_at(size_t index);
const struct kfsw_param_entry *kfsw_param_find_id(uint16_t id);
const struct kfsw_param_entry *kfsw_param_find_name(const char *name);
size_t kfsw_param_scalar_size(enum kfsw_param_type type);
int kfsw_param_check_size(enum kfsw_param_type type, uint16_t array_size,
			  const struct kfsw_param_value *value);
int kfsw_param_read_entry(const struct kfsw_param_entry *entry, struct kfsw_param_value *value);
int kfsw_param_read_stored_entry(const struct kfsw_param_entry *entry,
				 struct kfsw_param_value *value);
int kfsw_param_validate_entry(const struct kfsw_param_entry *entry,
			      const struct kfsw_param_value *value);
int kfsw_param_write_entry(const struct kfsw_param_entry *entry,
			   const union kfsw_param_scalar *value);
void kfsw_param_write_text_entry(const struct kfsw_param_entry *entry, const char *text);
void kfsw_param_write_data_entry(const struct kfsw_param_entry *entry, const uint8_t *data,
				 size_t size);
int kfsw_param_write_default(const struct kfsw_param_entry *entry);
void kfsw_param_value_accepted(uint16_t id);
/**
 * Report whether a value stored in the snapshot was accepted since the last
 * call, then clear the report. The CSP server checks under the
 * table lock and performs any snapshot I/O after releasing it.
 */
bool kfsw_param_take_persistent_accepted(void);
void kfsw_param_sample_all(void);
/** Count a successful save and return its number since boot. */
uint32_t kfsw_param_count_save(void);
void kfsw_param_count_load_failure(void);
void kfsw_param_count_save_failure(void);
#if CONFIG_KFSW_PARAM_CSP
uint32_t kfsw_param_csp_dropped_requests(void);
uint32_t kfsw_param_csp_read_resends(void);
#endif

#endif
