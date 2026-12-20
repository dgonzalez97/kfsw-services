#include <errno.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <kfsw/platform/time.h>

#define KFSW_LOG_MODULE KFSW_LOG_MODULE_PARAM
#include <kfsw/services/log.h>
#include <kfsw/services/parameter.h>

#include "parameter_internal.h"
#include "param_wire.h"

static struct kfsw_param_entry parameter_table[KFSW_PARAM_MAX_DEFINITIONS];
static size_t parameter_count;

static struct kfsw_param_table_info parameter_tables[KFSW_PARAM_MAX_TABLES];
static size_t table_count;

K_MUTEX_DEFINE(kfsw_param_lock);

static bool initialized;

/* strnlen is not visible under the C17 profile these builds use, and a plain
 * strlen on a name that is not terminated would read past it.
 */
static bool name_is_within_limit(const char *name)
{
	for (size_t index = 0U; index <= KFSW_PARAM_NAME_MAX; index++) {
		if (name[index] == '\0') {
			return true;
		}
	}
	return false;
}

static bool same_name(const char *first, const char *second)
{
	return (first != NULL) && (second != NULL) && (strcmp(first, second) == 0);
}

/* A name, current or former, answers for one parameter only. */
static bool names_clash(const struct kfsw_param_entry *entry,
			const struct kfsw_param_definition *definition)
{
	const char *former = entry->definition->former_name;

	return same_name(entry->info.name, definition->name) ||
	       same_name(former, definition->name) ||
	       same_name(entry->info.name, definition->former_name) ||
	       same_name(former, definition->former_name);
}

static size_t scalar_size(enum kfsw_param_type type)
{
	switch (type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_I8:
	case KFSW_PARAM_X8:
		return sizeof(uint8_t);
	case KFSW_PARAM_U16:
	case KFSW_PARAM_I16:
	case KFSW_PARAM_X16:
		return sizeof(uint16_t);
	case KFSW_PARAM_U32:
	case KFSW_PARAM_I32:
	case KFSW_PARAM_X32:
		return sizeof(uint32_t);
	case KFSW_PARAM_U64:
	case KFSW_PARAM_I64:
	case KFSW_PARAM_X64:
		return sizeof(uint64_t);
	case KFSW_PARAM_FLOAT:
		return sizeof(float);
	case KFSW_PARAM_DOUBLE:
		return sizeof(double);
	case KFSW_PARAM_STRING:
	case KFSW_PARAM_DATA:
	case KFSW_PARAM_INVALID:
	default:
		return 0U;
	}
}

/* A scalar's width comes from its type; a string's from its declared capacity. */
static size_t entry_capacity(const struct kfsw_param_entry *entry)
{
	if ((entry->info.type == KFSW_PARAM_STRING) || (entry->info.type == KFSW_PARAM_DATA)) {
		return entry->info.array_size;
	}
	return scalar_size(entry->info.type);
}

/* Bounded copy that always terminates. */
static size_t copy_text(char *destination, size_t destination_size, const char *source,
			size_t source_size)
{
	size_t length = 0U;

	while ((length < source_size) && (length + 1U < destination_size) &&
	       (source[length] != '\0')) {
		destination[length] = source[length];
		length++;
	}
	destination[length] = '\0';
	return length;
}

int kfsw_param_parse_text(const char *text, struct kfsw_param_value *value)
{
	char *end = NULL;
	unsigned long long unsigned_value = 0U;
	long long signed_value = 0;

	errno = 0;
	switch (value->type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_U16:
	case KFSW_PARAM_U32:
	case KFSW_PARAM_U64:
	case KFSW_PARAM_X8:
	case KFSW_PARAM_X16:
	case KFSW_PARAM_X32:
	case KFSW_PARAM_X64:
		if (text[0] == '-') {
			return -ERANGE;
		}
		unsigned_value = strtoull(text, &end, 0);
		if ((errno == ERANGE) || (end == text) || (*end != '\0')) {
			return -EINVAL;
		}
		break;
	case KFSW_PARAM_I8:
	case KFSW_PARAM_I16:
	case KFSW_PARAM_I32:
	case KFSW_PARAM_I64:
		signed_value = strtoll(text, &end, 0);
		if ((errno == ERANGE) || (end == text) || (*end != '\0')) {
			return -EINVAL;
		}
		break;
#if CONFIG_KFSW_PARAM_FLOAT
	case KFSW_PARAM_FLOAT:
		value->scalar.f32 = strtof(text, &end);
		return ((errno == 0) && (end != text) && (*end == '\0')) ? 0 : -EINVAL;
	case KFSW_PARAM_DOUBLE:
		value->scalar.f64 = strtod(text, &end);
		return ((errno == 0) && (end != text) && (*end == '\0')) ? 0 : -EINVAL;
#endif
	case KFSW_PARAM_STRING: {
		size_t length = 0U;

		while ((length + 1U < sizeof(value->text)) && (text[length] != '\0')) {
			value->text[length] = text[length];
			length++;
		}
		if (text[length] != '\0') {
			return -EMSGSIZE;
		}
		value->text[length] = '\0';
		value->size = length + 1U;
		return 0;
	}
	case KFSW_PARAM_DATA: {
		/* Comma-separated, with the declared number of elements. */
		const char *cursor = text;
		size_t count = 0U;

		while ((*cursor != '\0') && (count < sizeof(value->bytes))) {
			unsigned long element;

			errno = 0;
			element = strtoul(cursor, &end, 0);
			if ((errno == ERANGE) || (end == cursor) || (element > UINT8_MAX)) {
				return -EINVAL;
			}
			value->bytes[count] = (uint8_t)element;
			count++;
			cursor = end;
			if (*cursor == ',') {
				cursor++;
			} else if (*cursor != '\0') {
				return -EINVAL;
			}
		}
		if (count == 0U) {
			return -EINVAL;
		}
		value->size = count;
		return 0;
	}
	case KFSW_PARAM_INVALID:
	default:
		return -ENOTSUP;
	}

	switch (value->type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_X8:
		if (unsigned_value > UINT8_MAX) {
			return -ERANGE;
		}
		value->scalar.u8 = (uint8_t)unsigned_value;
		break;
	case KFSW_PARAM_U16:
	case KFSW_PARAM_X16:
		if (unsigned_value > UINT16_MAX) {
			return -ERANGE;
		}
		value->scalar.u16 = (uint16_t)unsigned_value;
		break;
	case KFSW_PARAM_U32:
	case KFSW_PARAM_X32:
		if (unsigned_value > UINT32_MAX) {
			return -ERANGE;
		}
		value->scalar.u32 = (uint32_t)unsigned_value;
		break;
	case KFSW_PARAM_U64:
	case KFSW_PARAM_X64:
		value->scalar.u64 = (uint64_t)unsigned_value;
		break;
	case KFSW_PARAM_I8:
		if ((signed_value < INT8_MIN) || (signed_value > INT8_MAX)) {
			return -ERANGE;
		}
		value->scalar.i8 = (int8_t)signed_value;
		break;
	case KFSW_PARAM_I16:
		if ((signed_value < INT16_MIN) || (signed_value > INT16_MAX)) {
			return -ERANGE;
		}
		value->scalar.i16 = (int16_t)signed_value;
		break;
	case KFSW_PARAM_I32:
		if ((signed_value < INT32_MIN) || (signed_value > INT32_MAX)) {
			return -ERANGE;
		}
		value->scalar.i32 = (int32_t)signed_value;
		break;
	case KFSW_PARAM_I64:
		value->scalar.i64 = (int64_t)signed_value;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

void kfsw_param_table_lock(void)
{
	k_mutex_lock(&kfsw_param_lock, K_FOREVER);
}

int kfsw_param_table_lock_until(int64_t deadline)
{
	int64_t remaining = deadline - (int64_t)kfsw_time_monotonic_ms();

	return remaining <= 0 ? -ETIMEDOUT : k_mutex_lock(&kfsw_param_lock, K_MSEC(remaining));
}

void kfsw_param_table_unlock(void)
{
	k_mutex_unlock(&kfsw_param_lock);
}

size_t kfsw_param_entry_count(void)
{
	return parameter_count;
}

const struct kfsw_param_entry *kfsw_param_entry_at(size_t index)
{
	return (index < parameter_count) ? &parameter_table[index] : NULL;
}

/*
 * Tables are sorted by ID, so this is a binary search.
 */
const struct kfsw_param_entry *kfsw_param_find_id(uint16_t id)
{
	size_t low = 0U;
	size_t high = parameter_count;

	while (low < high) {
		size_t middle = low + ((high - low) / 2U);
		uint16_t found = parameter_table[middle].info.id;

		if (found == id) {
			return &parameter_table[middle];
		}
		if (found < id) {
			low = middle + 1U;
		} else {
			high = middle;
		}
	}
	return NULL;
}

const struct kfsw_param_entry *kfsw_param_find_name(const char *name)
{
	if (name == NULL) {
		return NULL;
	}

	for (size_t index = 0U; index < parameter_count; index++) {
		if (strcmp(parameter_table[index].info.name, name) == 0) {
			return &parameter_table[index];
		}
	}
	/* A renamed parameter still answers to the name it had. */
	for (size_t index = 0U; index < parameter_count; index++) {
		const char *former = parameter_table[index].definition->former_name;

		if ((former != NULL) && (strcmp(former, name) == 0)) {
			return &parameter_table[index];
		}
	}
	return NULL;
}

static int read_entry(const struct kfsw_param_entry *entry, struct kfsw_param_value *value,
		      bool sample)
{
	size_t size;

	if ((entry == NULL) || (value == NULL)) {
		return -EINVAL;
	}
	size = entry_capacity(entry);
	if (size == 0U) {
		return -ENOTSUP;
	}

	/* Refresh sampled values before reading them. */
	if (sample && (entry->definition->sample != NULL)) {
		entry->definition->sample(entry->definition->value);
	}

	memset(value, 0, sizeof(*value));
	value->type = entry->info.type;

	if (entry->info.type == KFSW_PARAM_STRING) {
		value->size = copy_text(value->text, sizeof(value->text), entry->definition->value,
					size) +
			      1U;
		return 0;
	}

	if (entry->info.type == KFSW_PARAM_DATA) {
		/* Always the whole array. */
		memcpy(value->bytes, entry->definition->value, size);
		value->size = size;
		return 0;
	}

	value->size = size;
	memcpy(&value->scalar, entry->definition->value, size);
	return 0;
}

int kfsw_param_read_entry(const struct kfsw_param_entry *entry, struct kfsw_param_value *value)
{
	return read_entry(entry, value, true);
}

/*
 * Read the stored value without sampling. A remote write stores the new value
 * first and then applies it from here; sampling would overwrite it.
 */
int kfsw_param_read_stored_entry(const struct kfsw_param_entry *entry,
				 struct kfsw_param_value *value)
{
	return read_entry(entry, value, false);
}

int kfsw_param_validate_entry(const struct kfsw_param_entry *entry,
			      const struct kfsw_param_value *value)
{
	size_t size;

	if ((entry == NULL) || (value == NULL)) {
		return -EINVAL;
	}
	size = entry_capacity(entry);
	if (size == 0U) {
		return -ENOTSUP;
	}
	if (value->type != entry->info.type) {
		return -EMSGSIZE;
	}

	if (entry->info.type == KFSW_PARAM_STRING) {
		/* size includes the terminator. */
		if ((value->size == 0U) || (value->size > size)) {
			return -EMSGSIZE;
		}
		if (entry->definition->validate_text != NULL) {
			return entry->definition->validate_text(value->text);
		}
		return 0;
	}

	if (entry->info.type == KFSW_PARAM_DATA) {
		/* Arrays are written whole. */
		if (value->size != size) {
			return -EMSGSIZE;
		}
		if (entry->definition->validate_data != NULL) {
			return entry->definition->validate_data(value->bytes, value->size);
		}
		return 0;
	}

	if (value->size != size) {
		return -EMSGSIZE;
	}
	if (entry->definition->validate != NULL) {
		return entry->definition->validate(&value->scalar);
	}
	return 0;
}

int kfsw_param_write_entry(const struct kfsw_param_entry *entry,
			   const union kfsw_param_scalar *value)
{
	const size_t size = scalar_size(entry->info.type);

	if (initialized && (entry->definition->apply != NULL)) {
		int result = entry->definition->apply(value);

		if (result != 0) {
			return result;
		}
	}
	memcpy(entry->definition->value, value, size);
	if (entry->definition->changed != NULL) {
		entry->definition->changed(value);
	}
	return 0;
}

void kfsw_param_write_data_entry(const struct kfsw_param_entry *entry, const uint8_t *data,
				 size_t size)
{
	memcpy(entry->definition->value, data, size);
	if (entry->definition->changed_data != NULL) {
		entry->definition->changed_data(entry->definition->value, size);
	}
}

void kfsw_param_write_text_entry(const struct kfsw_param_entry *entry, const char *text)
{
	(void)copy_text(entry->definition->value, entry->info.array_size, text,
			entry->info.array_size);
	if (entry->definition->changed_text != NULL) {
		entry->definition->changed_text(entry->definition->value);
	}
}

static void read_default(const struct kfsw_param_entry *entry, struct kfsw_param_value *value)
{
	*value = (struct kfsw_param_value){.type = entry->info.type, .size = entry_capacity(entry)};
	if (entry->info.type == KFSW_PARAM_DATA) {
		if (entry->definition->default_data != NULL) {
			memcpy(value->bytes, entry->definition->default_data, value->size);
		}
	} else if (entry->info.type == KFSW_PARAM_STRING) {
		const char *text = entry->definition->default_text;

		value->size = copy_text(value->text, sizeof(value->text), text != NULL ? text : "",
					entry->info.array_size) +
			      1U;
	} else {
		value->scalar = entry->definition->default_value;
	}
}

int kfsw_param_write_default(const struct kfsw_param_entry *entry)
{
	struct kfsw_param_value value;
	int result;

	read_default(entry, &value);
	result = initialized ? kfsw_param_validate_entry(entry, &value) : 0;
	return result == 0 ? kfsw_param_wire_apply(entry, &value) : result;
}

static void notify_changed(const struct kfsw_param_entry *entry,
			   const struct kfsw_param_value *value)
{
	if (entry->info.type == KFSW_PARAM_STRING) {
		if (entry->definition->changed_text != NULL) {
			entry->definition->changed_text(value->text);
		}
		return;
	}
	if (entry->info.type == KFSW_PARAM_DATA) {
		if (entry->definition->changed_data != NULL) {
			entry->definition->changed_data(value->bytes, value->size);
		}
		return;
	}
	if (entry->definition->changed != NULL) {
		entry->definition->changed(&value->scalar);
	}
}

/* Set under the table lock by a remote acceptance, taken after the lock is released. */
static atomic_t persistent_accepted;

void kfsw_param_value_accepted(uint16_t id)
{
	const struct kfsw_param_entry *entry = kfsw_param_find_id(id);
	struct kfsw_param_value value;

	if (entry != NULL && kfsw_param_read_stored_entry(entry, &value) == 0) {
		notify_changed(entry, &value);
		if ((entry->info.flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U) {
			atomic_set(&persistent_accepted, 1);
		}
	}
}

bool kfsw_param_take_persistent_accepted(void)
{
	return atomic_set(&persistent_accepted, 0) != 0;
}

static struct kfsw_param_table_info *find_table(uint8_t id)
{
	for (size_t index = 0U; index < table_count; index++) {
		if (parameter_tables[index].id == id) {
			return &parameter_tables[index];
		}
	}
	return NULL;
}

/* Table IDs must be in an allocated band; zero is reserved. */
static bool table_is_allocated(uint8_t table)
{
	return (table >= KFSW_PARAM_TABLE_CORE_FIRST) && (table <= KFSW_PARAM_TABLE_MODULE_LAST);
}

static int add_table(const struct kfsw_param_definition_set *set)
{
	size_t insert_at;

	if ((set->name == NULL) || (set->name[0] == '\0') || !name_is_within_limit(set->name)) {
		kfsw_log_error("PARAM: table %u has no usable name", set->table);
		return -EINVAL;
	}
	if (!table_is_allocated(set->table)) {
		kfsw_log_error("PARAM: table %u is outside every allocated band", set->table);
		return -EINVAL;
	}
	if (find_table(set->table) != NULL) {
		kfsw_log_error("PARAM: table %u (%s) is already registered", set->table, set->name);
		return -EEXIST;
	}
	if (table_count >= KFSW_PARAM_MAX_TABLES) {
		kfsw_log_error("PARAM: no room for table %u (%s)", set->table, set->name);
		return -ENOSPC;
	}

	/* Keep tables sorted by ID. */
	insert_at = table_count;
	for (size_t index = 0U; index < table_count; index++) {
		if (parameter_tables[index].id > set->table) {
			insert_at = index;
			break;
		}
	}
	if (insert_at < table_count) {
		memmove(&parameter_tables[insert_at + 1U], &parameter_tables[insert_at],
			(table_count - insert_at) * sizeof(parameter_tables[0]));
	}
	parameter_tables[insert_at] = (struct kfsw_param_table_info){
		.id = set->table,
		.name = set->name,
		.description = set->description,
		.count = 0U,
	};
	table_count++;
	return 0;
}

static int add_definition(const struct kfsw_param_definition_set *set,
			  const struct kfsw_param_definition *definition)
{
	struct kfsw_param_value default_value;
	struct kfsw_param_table_info *table;
	size_t insert_at = parameter_count;
	size_t size;
	uint16_t wire_id;
	uint32_t flags;

	if ((definition == NULL) || (definition->name == NULL) || (definition->name[0] == '\0') ||
	    (definition->value == NULL)) {
		return -EINVAL;
	}

	if ((definition->apply != NULL) &&
	    ((definition->type == KFSW_PARAM_STRING) || (definition->type == KFSW_PARAM_DATA))) {
		return -EINVAL;
	}

	/* A snapshot is restored as a whole, so one persistent parameter with an
	 * apply callback would make every other persistent value unrestorable.
	 * The combination is refused here, at registration, rather than left to
	 * fail half way through a restore. Owner-store parameters are exempt:
	 * the restore skips them, because their owner keeps them elsewhere.
	 */
	if ((definition->apply != NULL) &&
	    ((definition->flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U) &&
	    ((definition->flags & KFSW_PARAM_FLAG_OWNER_STORE) == 0U)) {
		kfsw_log_error("PARAM: %s is persistent and has an apply callback",
			       definition->name);
		return -EINVAL;
	}

	/* Strings and arrays declare their size; a missing or too large size is refused. */
	if (definition->type == KFSW_PARAM_DATA) {
		if ((definition->capacity == 0U) ||
		    (definition->capacity > KFSW_PARAM_STRING_MAX)) {
			kfsw_log_error("PARAM: %s declares %u elements", definition->name,
				       definition->capacity);
			return -EINVAL;
		}
		size = definition->capacity;
	} else if (definition->type == KFSW_PARAM_STRING) {
		if ((definition->capacity < 2U) || (definition->capacity > KFSW_PARAM_STRING_MAX)) {
			kfsw_log_error("PARAM: %s declares a capacity of %u", definition->name,
				       definition->capacity);
			return -EINVAL;
		}
		size = definition->capacity;
	} else {
#if !CONFIG_KFSW_PARAM_FLOAT
		if ((definition->type == KFSW_PARAM_FLOAT) ||
		    (definition->type == KFSW_PARAM_DOUBLE)) {
			kfsw_log_error("PARAM: %s needs KFSW_PARAM_FLOAT", definition->name);
			return -ENOTSUP;
		}
#endif
		size = scalar_size(definition->type);
		if (size == 0U) {
			return -EINVAL;
		}
	}
	if (!name_is_within_limit(definition->name)) {
		kfsw_log_error("PARAM: name '%s' is longer than %u characters", definition->name,
			       KFSW_PARAM_NAME_MAX);
		return -ENAMETOOLONG;
	}
	if ((definition->former_name != NULL) && !name_is_within_limit(definition->former_name)) {
		kfsw_log_error("PARAM: former name of %s is longer than %u characters",
			       definition->name, KFSW_PARAM_NAME_MAX);
		return -ENAMETOOLONG;
	}
	if (parameter_count >= KFSW_PARAM_MAX_DEFINITIONS) {
		kfsw_log_error("PARAM: no room for %s; the table holds %u", definition->name,
			       (unsigned int)KFSW_PARAM_MAX_DEFINITIONS);
		return -ENOSPC;
	}

	table = find_table(set->table);
	if (table == NULL) {
		return -ENOENT;
	}
	wire_id = KFSW_PARAM_WIRE_ID(set->table, definition->offset);

	/* A definition must accept its own default. */
	if (definition->type == KFSW_PARAM_DATA) {
		if (definition->validate_data != NULL) {
			static const uint8_t zero[KFSW_PARAM_STRING_MAX];
			const uint8_t *data = (definition->default_data != NULL)
						      ? definition->default_data
						      : zero;

			if (definition->validate_data(data, definition->capacity) != 0) {
				kfsw_log_error("PARAM: %s refuses its own default",
					       definition->name);
				return -ERANGE;
			}
		}
	} else if (definition->type == KFSW_PARAM_STRING) {
		const char *text =
			(definition->default_text != NULL) ? definition->default_text : "";

		if (copy_text(default_value.text, sizeof(default_value.text), text,
			      sizeof(default_value.text) - 1U) >= definition->capacity) {
			kfsw_log_error("PARAM: the default for %s does not fit its capacity",
				       definition->name);
			return -ERANGE;
		}
		if ((definition->validate_text != NULL) &&
		    (definition->validate_text(default_value.text) != 0)) {
			kfsw_log_error("PARAM: %s refuses its own default", definition->name);
			return -ERANGE;
		}
	} else {
		default_value.type = definition->type;
		default_value.size = size;
		default_value.scalar = definition->default_value;
		if ((definition->validate != NULL) &&
		    (definition->validate(&default_value.scalar) != 0)) {
			kfsw_log_error("PARAM: %s refuses its own default", definition->name);
			return -ERANGE;
		}
	}

	/* Offsets are unique in a table and names on the node. */
	for (size_t index = 0U; index < parameter_count; index++) {
		const struct kfsw_param_entry *entry = &parameter_table[index];

		if (entry->info.id == wire_id) {
			kfsw_log_error("PARAM: table %u offset 0x%02x is taken by %s", set->table,
				       definition->offset, entry->info.name);
			return -EEXIST;
		}
		if (names_clash(entry, definition)) {
			kfsw_log_error("PARAM: name '%s' is already registered", definition->name);
			return -EEXIST;
		}
		if ((insert_at == parameter_count) && (entry->info.id > wire_id)) {
			insert_at = index;
		}
	}

	flags = definition->flags;
	if ((definition->apply != NULL) || (definition->changed != NULL) ||
	    (definition->changed_text != NULL) || (definition->changed_data != NULL)) {
		flags |= KFSW_PARAM_FLAG_LIVE;
	}

	if (insert_at < parameter_count) {
		memmove(&parameter_table[insert_at + 1U], &parameter_table[insert_at],
			(parameter_count - insert_at) * sizeof(parameter_table[0]));
	}
	parameter_table[insert_at] = (struct kfsw_param_entry){
		.info =
			{
				.node = 0U,
				.id = wire_id,
				.table = set->table,
				.offset = definition->offset,
				.array_size = ((definition->type == KFSW_PARAM_STRING) ||
					       (definition->type == KFSW_PARAM_DATA))
						      ? definition->capacity
						      : 1U,
				.type = definition->type,
				.flags = flags,
				.table_name = set->name,
				.name = definition->name,
				.unit = definition->unit,
				.description = definition->description,
				.read_only = (flags & KFSW_PARAM_FLAG_READ_ONLY) != 0U,
			},
		.definition = definition,
	};
	parameter_count++;
	table->count++;
	return 0;
}

int kfsw_param_init(const struct kfsw_param_definition_set *const *sets, size_t set_count)
{
	int result = 0;

	if ((sets == NULL) || (set_count == 0U)) {
		return -EINVAL;
	}

	kfsw_param_table_lock();
	if (initialized) {
		kfsw_param_table_unlock();
		return 0;
	}

	parameter_count = 0U;
	table_count = 0U;
	for (size_t set_index = 0U; set_index < set_count; set_index++) {
		const struct kfsw_param_definition_set *set = sets[set_index];

		if ((set == NULL) || (set->definitions == NULL) || (set->count == 0U)) {
			result = -EINVAL;
			break;
		}
		result = add_table(set);
		if (result != 0) {
			break;
		}
		for (size_t definition_index = 0U; definition_index < set->count;
		     definition_index++) {
			result = add_definition(set, &set->definitions[definition_index]);
			if (result != 0) {
				kfsw_log_error("PARAM: table %u (%s) rejected %s: %d", set->table,
					       set->name, set->definitions[definition_index].name,
					       result);
				break;
			}
		}
		if (result != 0) {
			break;
		}
	}

	if ((result == 0) && (parameter_count == 0U)) {
		result = -ENOENT;
	}
	if (result == 0) {
		for (size_t index = 0U; index < parameter_count; index++) {
			const struct kfsw_param_entry *entry = &parameter_table[index];

			result = kfsw_param_write_default(entry);
			if (result != 0) {
				break;
			}
		}
		initialized = result == 0;
		kfsw_log_info("PARAM: %u parameters in %u tables", (unsigned int)parameter_count,
			      (unsigned int)table_count);
	} else {
		parameter_count = 0U;
		table_count = 0U;
	}
	kfsw_param_table_unlock();
	return result;
}

bool kfsw_param_is_initialized(void)
{
	return initialized;
}

int kfsw_param_get(const char *name, struct kfsw_param_value *value)
{
	const struct kfsw_param_entry *entry;
	int result;

	if ((name == NULL) || (value == NULL)) {
		return -EINVAL;
	}
	if (!initialized) {
		return -EACCES;
	}

	kfsw_param_table_lock();
	entry = kfsw_param_find_name(name);
	result = (entry == NULL) ? -ENOENT : kfsw_param_read_entry(entry, value);
	kfsw_param_table_unlock();
	return result;
}

int kfsw_param_get_by_id(uint16_t id, struct kfsw_param_value *value)
{
	const struct kfsw_param_entry *entry;
	int result;

	if (value == NULL) {
		return -EINVAL;
	}
	if (!initialized) {
		return -EACCES;
	}

	kfsw_param_table_lock();
	entry = kfsw_param_find_id(id);
	result = (entry == NULL) ? -ENOENT : kfsw_param_read_entry(entry, value);
	kfsw_param_table_unlock();
	return result;
}

int kfsw_param_set_protected_text(const char *name, const char *text)
{
	const struct kfsw_param_entry *entry;
	struct kfsw_param_value value;
	int result;

	if (name == NULL || text == NULL) {
		return -EINVAL;
	}
	if (!initialized) {
		return -EACCES;
	}
	kfsw_param_table_lock();
	entry = kfsw_param_find_name(name);
	if (entry == NULL) {
		result = -ENOENT;
	} else if (entry->info.read_only || (entry->info.flags & KFSW_PARAM_FLAG_PIN) == 0U) {
		result = -EACCES;
	} else {
		value = (struct kfsw_param_value){.type = entry->info.type,
						  .size = entry_capacity(entry)};
		result = kfsw_param_parse_text(text, &value);
		if (result == 0) {
			result = kfsw_param_validate_entry(entry, &value);
		}
		if (result == 0) {
			result = kfsw_param_wire_apply(entry, &value);
		}
	}
	kfsw_param_table_unlock();
#if CONFIG_KFSW_PARAM_PERSISTENCE
	if (result == 0 && kfsw_param_autosave_enabled() &&
	    (entry->info.flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U) {
		(void)kfsw_param_persist_save();
	}
#endif
	return result;
}

int kfsw_param_set(const char *name, const struct kfsw_param_value *value)
{
	const struct kfsw_param_entry *entry;
	int result;

	if ((name == NULL) || (value == NULL)) {
		return -EINVAL;
	}
	if (!initialized) {
		return -EACCES;
	}

	kfsw_param_table_lock();
	entry = kfsw_param_find_name(name);
	if (entry == NULL) {
		result = -ENOENT;
	} else if (entry->info.read_only) {
		result = -EACCES;
	} else {
		result = kfsw_param_validate_entry(entry, value);
		if (result == 0) {
			result = kfsw_param_wire_apply(entry, value);
		}
	}
	kfsw_param_table_unlock();

	/* Log accepted and refused changes. */
	if (result == 0) {
		kfsw_log_info("PARAM: %s set (%s)", name, kfsw_param_mode_name(entry->info.flags));
#if CONFIG_KFSW_PARAM_PERSISTENCE
		/* Save after releasing the lock, and only for persistent values. */
		if (kfsw_param_autosave_enabled() &&
		    ((entry->info.flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U)) {
			(void)kfsw_param_persist_save();
		}
#endif
	} else {
		kfsw_log_warning("PARAM: %s refused: %d", name, result);
	}
	return result;
}

#if CONFIG_KFSW_PARAM_PERSISTENCE
int kfsw_param_restore_defaults(void)
{
	int result = 0;
	struct kfsw_param_value value;

	if (!initialized) {
		return -EACCES;
	}

	kfsw_param_table_lock();
	for (size_t index = 0U; index < parameter_count; index++) {
		const struct kfsw_param_entry *entry = &parameter_table[index];

		if (((entry->info.flags & KFSW_PARAM_FLAG_PERSISTENT) == 0U) ||
		    ((entry->info.flags & KFSW_PARAM_FLAG_OWNER_STORE) != 0U)) {
			continue;
		}
		read_default(entry, &value);
		result = kfsw_param_validate_entry(entry, &value);
		if (result != 0) {
			goto out;
		}
	}
	for (size_t index = 0U; index < parameter_count; index++) {
		const struct kfsw_param_entry *entry = &parameter_table[index];

		if (((entry->info.flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U) &&
		    ((entry->info.flags & KFSW_PARAM_FLAG_OWNER_STORE) == 0U)) {
			read_default(entry, &value);
			result = kfsw_param_wire_apply(entry, &value);
			if (result != 0) {
				break;
			}
		}
	}
out:
	kfsw_param_table_unlock();
	return result;
}
#endif

int kfsw_param_visit(kfsw_param_visitor_t visitor, void *context)
{
	if (visitor == NULL) {
		return -EINVAL;
	}
	if (!initialized) {
		return -EACCES;
	}

	kfsw_param_table_lock();
	for (size_t index = 0U; index < parameter_count; index++) {
		if (!visitor(&parameter_table[index].info, context)) {
			break;
		}
	}
	kfsw_param_table_unlock();
	return 0;
}

static atomic_t param_saves;
static atomic_t param_load_failures;
static atomic_t param_save_failures;

void kfsw_param_count_save(void)
{
	(void)atomic_inc(&param_saves);
}

void kfsw_param_count_load_failure(void)
{
	(void)atomic_inc(&param_load_failures);
}

void kfsw_param_count_save_failure(void)
{
	(void)atomic_inc(&param_save_failures);
}

int kfsw_param_get_stats(struct kfsw_param_stats *stats)
{
	if (stats == NULL) {
		return -EINVAL;
	}

	kfsw_param_table_lock();
	stats->count = (uint16_t)parameter_count;
	stats->tables = (uint16_t)table_count;
	stats->persistent = 0U;
	for (size_t index = 0U; index < parameter_count; index++) {
		if ((parameter_table[index].info.flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U) {
			stats->persistent++;
		}
	}
	kfsw_param_table_unlock();

	stats->saves = (uint32_t)atomic_get(&param_saves);
	stats->load_failures = (uint32_t)atomic_get(&param_load_failures);
	stats->save_failures = (uint32_t)atomic_get(&param_save_failures);
	stats->requests_dropped = 0U;
	stats->read_resends = 0U;
#if CONFIG_KFSW_PARAM_CSP
	stats->requests_dropped = kfsw_param_csp_dropped_requests();
	stats->read_resends = kfsw_param_csp_read_resends();
#endif
	return 0;
}

void kfsw_param_sample_all(void)
{
	/* The CSP server gives libparam the storage directly, so sampled values
	 * are refreshed first. Caller holds the table lock.
	 */
	for (size_t index = 0U; index < parameter_count; index++) {
		const struct kfsw_param_entry *entry = &parameter_table[index];

		if (entry->definition->sample != NULL) {
			entry->definition->sample(entry->definition->value);
		}
	}
}

int kfsw_param_get_info(const char *name, struct kfsw_param_info *info)
{
	const struct kfsw_param_entry *entry;
	int result;

	if ((name == NULL) || (info == NULL)) {
		return -EINVAL;
	}
	if (!initialized) {
		return -EACCES;
	}

	kfsw_param_table_lock();
	entry = kfsw_param_find_name(name);
	if (entry == NULL) {
		result = -ENOENT;
	} else {
		*info = entry->info;
		result = 0;
	}
	kfsw_param_table_unlock();
	return result;
}

int kfsw_param_visit_tables(kfsw_param_table_visitor_t visitor, void *context)
{
	if (visitor == NULL) {
		return -EINVAL;
	}
	if (!initialized) {
		return -EACCES;
	}

	kfsw_param_table_lock();
	for (size_t index = 0U; index < table_count; index++) {
		if (!visitor(&parameter_tables[index], context)) {
			break;
		}
	}
	kfsw_param_table_unlock();
	return 0;
}

size_t kfsw_param_table_count(void)
{
	return table_count;
}

const char *kfsw_param_band_name(uint8_t table)
{
	if ((table >= KFSW_PARAM_TABLE_CORE_FIRST) && (table <= KFSW_PARAM_TABLE_CORE_LAST)) {
		return "core";
	}
	if ((table >= KFSW_PARAM_TABLE_SERVICE_FIRST) && (table <= KFSW_PARAM_TABLE_SERVICE_LAST)) {
		return "service";
	}
	if ((table >= KFSW_PARAM_TABLE_MODULE_FIRST) && (table <= KFSW_PARAM_TABLE_MODULE_LAST)) {
		return "module";
	}
	return "invalid";
}

/*
 * One letter per property, like libparam's mask:
 *
 *   r  read-only
 *   w  writable
 *   p  persistent, so it survives a reset
 *   b  boot: the write is read when the node next starts
 *
 * Without "b" a value applies as soon as it is set.
 */
const char *kfsw_param_mode_name(uint32_t flags)
{
	const bool persistent = (flags & KFSW_PARAM_FLAG_PERSISTENT) != 0U;

	/* String literals, so the shell and the CSP server can both call this. */
	if ((flags & KFSW_PARAM_FLAG_READ_ONLY) != 0U) {
		/* A read-only value is never applied, so "b" would say nothing. */
		return persistent ? "rp" : "r";
	}
	if ((flags & KFSW_PARAM_FLAG_LIVE) != 0U) {
		return persistent ? "wp" : "w";
	}
	return persistent ? "wpb" : "wb";
}

const char *kfsw_param_type_name(enum kfsw_param_type type)
{
	switch (type) {
	case KFSW_PARAM_U8:
		return "u8";
	case KFSW_PARAM_U16:
		return "u16";
	case KFSW_PARAM_U32:
		return "u32";
	case KFSW_PARAM_U64:
		return "u64";
	case KFSW_PARAM_I8:
		return "i8";
	case KFSW_PARAM_I16:
		return "i16";
	case KFSW_PARAM_I32:
		return "i32";
	case KFSW_PARAM_I64:
		return "i64";
	case KFSW_PARAM_X8:
		return "x8";
	case KFSW_PARAM_X16:
		return "x16";
	case KFSW_PARAM_X32:
		return "x32";
	case KFSW_PARAM_X64:
		return "x64";
	case KFSW_PARAM_FLOAT:
		return "float";
	case KFSW_PARAM_DOUBLE:
		return "double";
	case KFSW_PARAM_STRING:
		return "string";
	case KFSW_PARAM_DATA:
		return "data";
	case KFSW_PARAM_INVALID:
	default:
		return "invalid";
	}
}
