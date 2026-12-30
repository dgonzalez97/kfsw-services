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

#define KFSW_PARAM_MAX_DEFINITIONS CONFIG_KFSW_PARAM_MAX_DEFINITIONS
#define KFSW_PARAM_MAX_TABLES CONFIG_KFSW_PARAM_MAX_TABLES

struct kfsw_param_entry {
	struct kfsw_param_info info;
	const struct kfsw_param_definition *definition;
};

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
 * Report whether a persistent value was accepted since the last call, and clear
 * the report. The CSP server calls it after releasing the table lock, so remote
 * writes are saved by the same autosave policy as local ones.
 */
bool kfsw_param_take_persistent_accepted(void);
void kfsw_param_sample_all(void);
void kfsw_param_count_save(void);
void kfsw_param_count_load_failure(void);
void kfsw_param_count_save_failure(void);
#if CONFIG_KFSW_PARAM_CSP
uint32_t kfsw_param_csp_dropped_requests(void);
uint32_t kfsw_param_csp_read_resends(void);
#endif

#endif
