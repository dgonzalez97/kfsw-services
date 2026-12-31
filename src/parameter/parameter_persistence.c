#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include <kfsw/platform/storage.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_PARAM
#include <kfsw/services/log.h>
#include <kfsw/services/snapshot.h>
#include <kfsw/services/parameter.h>

#include "../snapshot_file.h"
#include "parameter_budget.h"
#include "param_wire.h"
#include "parameter_internal.h"

#define KFSW_PARAM_PERSIST_DIRECTORY KFSW_STORAGE_MOUNT_POINT "/params"
#define KFSW_PARAM_PERSIST_PATH KFSW_PARAM_PERSIST_DIRECTORY "/parameters.dat"
#define KFSW_PARAM_PERSIST_TEMP_PATH KFSW_PARAM_PERSIST_DIRECTORY "/parameters.tmp"
#define KFSW_PARAM_PERSIST_MAGIC "KPAR"
#define KFSW_PARAM_PERSIST_MAGIC_SIZE 4U
#define KFSW_PARAM_PERSIST_VERSION 1U
#define KFSW_PARAM_PERSIST_HEADER_SIZE 20U
#define KFSW_PARAM_PERSIST_CRC_OFFSET 16U
#define KFSW_PARAM_PERSIST_ENTRY_HEADER_SIZE 4U
#define KFSW_PARAM_PERSIST_MAX_NAME_SIZE KFSW_PARAM_NAME_MAX

struct persist_entry {
	const uint8_t *name;
	const uint8_t *value;
	uint16_t value_size;
	uint8_t name_size;
	uint8_t type;
};

K_MUTEX_DEFINE(kfsw_param_persist_lock);

BUILD_ASSERT(KFSW_PARAM_PERSIST_MAX_BYTES > KFSW_PARAM_PERSIST_HEADER_SIZE,
	     "the budget has to leave room for the header before any value fits");

static uint8_t snapshot[KFSW_PARAM_PERSIST_MAX_BYTES];
static struct kfsw_param_selection restored;

static size_t registry_index(const struct kfsw_param_entry *entry)
{
	return (size_t)(entry - kfsw_param_entry_at(0U));
}

/* Sampled under the table lock. Taking the persistence lock here would
 * reverse the save path's lock order. */
static atomic_t snapshot_bytes;

static size_t bounded_string_length(const char *text, size_t maximum)
{
	size_t length = 0U;

	while ((length < maximum) && (text[length] != '\0')) {
		length++;
	}
	return length;
}

static int build_snapshot(size_t *snapshot_size, uint16_t entry_count,
			  const struct kfsw_param_selection *selection)
{
	size_t offset = *snapshot_size;
	int result = 0;

	kfsw_param_table_lock();
	for (size_t index = 0U; index < kfsw_param_entry_count(); index++) {
		const struct kfsw_param_entry *entry = kfsw_param_entry_at(index);
		size_t name_size;
		size_t header_offset;
		uint16_t value_size;
		uint8_t type;

		/* Read-only values can still be saved, like the boot counter. */
		if ((entry->info.node != 0U) || !kfsw_param_uses_snapshot(entry->info.flags) ||
		    (selection != NULL && !kfsw_param_selected(selection, index))) {
			continue;
		}

		name_size = bounded_string_length(entry->info.name,
						  KFSW_PARAM_PERSIST_MAX_NAME_SIZE + 1U);
		if ((name_size == 0U) || (name_size > KFSW_PARAM_PERSIST_MAX_NAME_SIZE)) {
			result = -ENAMETOOLONG;
			break;
		}
		result = kfsw_param_wire_type_of(entry, &type, &value_size);
		if (result != 0) {
			kfsw_log_warning("PARAM: '%s' cannot be saved (%d); snapshot continues",
					 entry->info.name, result);
			result = 0;
			continue;
		}
		/* Check against the capacity, not the current length. */
		if ((entry->info.type == KFSW_PARAM_STRING) ||
		    (entry->info.type == KFSW_PARAM_DATA)) {
			value_size = entry->info.array_size;
		}
		if ((entry_count >= KFSW_PARAM_PERSIST_MAX_ENTRY_COUNT) ||
		    (offset + KFSW_PARAM_PERSIST_ENTRY_HEADER_SIZE + name_size + value_size >
		     sizeof(snapshot))) {
			result = -E2BIG;
			break;
		}

		snapshot[offset] = (uint8_t)name_size;
		snapshot[offset + 1U] = type;
		header_offset = offset;
		offset += KFSW_PARAM_PERSIST_ENTRY_HEADER_SIZE;
		memcpy(&snapshot[offset], entry->info.name, name_size);
		offset += name_size;
		result = kfsw_param_wire_encode(entry, &snapshot[offset], sizeof(snapshot) - offset,
						&value_size);
		if (result != 0) {
			break;
		}
		/* Written once the value is encoded: only then is a string's
		 * length known. */
		sys_put_be16(value_size, &snapshot[header_offset + 2U]);
		offset += value_size;
		entry_count++;
	}
	kfsw_param_table_unlock();
	if (result != 0) {
		return result;
	}

	/* codechecker_intentional [bugprone-not-null-terminated-result] a binary magic */
	memcpy(snapshot, KFSW_PARAM_PERSIST_MAGIC, KFSW_PARAM_PERSIST_MAGIC_SIZE);
	sys_put_be16(KFSW_PARAM_PERSIST_VERSION, &snapshot[4]);
	sys_put_be16(KFSW_PARAM_PERSIST_HEADER_SIZE, &snapshot[6]);
	sys_put_be32((uint32_t)(offset - KFSW_PARAM_PERSIST_HEADER_SIZE), &snapshot[8]);
	sys_put_be16(entry_count, &snapshot[12]);
	sys_put_be16(0U, &snapshot[14]);
	sys_put_be32(0U, &snapshot[KFSW_PARAM_PERSIST_CRC_OFFSET]);
	sys_put_be32(crc32_ieee(snapshot, offset), &snapshot[KFSW_PARAM_PERSIST_CRC_OFFSET]);
	*snapshot_size = offset;
	return 0;
}

uint32_t kfsw_param_persist_bytes(void)
{
	return (uint32_t)atomic_get(&snapshot_bytes);
}

uint32_t kfsw_param_persist_max_bytes(void)
{
	return KFSW_PARAM_PERSIST_MAX_BYTES;
}

/*
 * Refuse a snapshot larger than the budget or the free space.
 */
static int check_budget(size_t snapshot_size)
{
	struct kfsw_storage_info storage;
	int result;

	if (snapshot_size > KFSW_PARAM_PERSIST_MAX_BYTES) {
		/* Unreachable while the snapshot fits its buffer; kept for a streaming writer. */
		kfsw_log_error("PARAM: a snapshot of %u bytes is over the %u byte budget",
			       (unsigned int)snapshot_size,
			       (unsigned int)KFSW_PARAM_PERSIST_MAX_BYTES);
		return -EFBIG;
	}

	result = kfsw_storage_get_info(&storage);
	if (result != 0) {
		/* Not fatal: carry on if the partition can't report its free space. */
		return 0;
	}
	if ((uint64_t)snapshot_size > storage.free_bytes) {
		kfsw_log_error("PARAM: a snapshot needs %u bytes and %u are free",
			       (unsigned int)snapshot_size, (unsigned int)storage.free_bytes);
		return -ENOSPC;
	}
	return 0;
}

static int next_entry(const uint8_t *data, size_t size, size_t *offset, struct persist_entry *entry)
{
	size_t entry_size;

	if (*offset + KFSW_PARAM_PERSIST_ENTRY_HEADER_SIZE > size) {
		return -EBADMSG;
	}

	entry->name_size = data[*offset];
	entry->type = data[*offset + 1U];
	entry->value_size = sys_get_be16(&data[*offset + 2U]);
	*offset += KFSW_PARAM_PERSIST_ENTRY_HEADER_SIZE;
	entry_size = (size_t)entry->name_size + entry->value_size;
	if ((entry->name_size == 0U) || (entry->name_size > KFSW_PARAM_PERSIST_MAX_NAME_SIZE) ||
	    (entry->value_size == 0U) || (*offset + entry_size > size) ||
	    memchr(&data[*offset], '\0', entry->name_size) != NULL) {
		return -EBADMSG;
	}

	entry->name = &data[*offset];
	entry->value = &data[*offset + entry->name_size];
	*offset += entry_size;
	return 0;
}

static const struct kfsw_param_entry *lookup(const struct persist_entry *entry)
{
	char name[KFSW_PARAM_PERSIST_MAX_NAME_SIZE + 1U];

	memcpy(name, entry->name, entry->name_size);
	name[entry->name_size] = '\0';
	return kfsw_param_find_name(name);
}

/* Bounded by the 64-entry file limit. The entries before end must be valid. */
static bool has_name(const void *name, size_t name_size, size_t end)
{
	size_t offset = KFSW_PARAM_PERSIST_HEADER_SIZE;

	while (offset < end) {
		uint8_t length = snapshot[offset];
		uint16_t bytes = sys_get_be16(&snapshot[offset + 2U]);

		offset += KFSW_PARAM_PERSIST_ENTRY_HEADER_SIZE;
		if (length == name_size && memcmp(name, snapshot + offset, length) == 0) {
			return true;
		}
		offset += length + bytes;
	}
	return false;
}

/* An image that did not know the new name yet can leave a parameter in the
 * file under both names. The entry with the current name counts. */
static const struct kfsw_param_entry *lookup_current(const struct persist_entry *entry, size_t size)
{
	const struct kfsw_param_entry *param = lookup(entry);

	if (param == NULL) {
		return NULL;
	}
	size_t length = strlen(param->info.name);

	if (length == entry->name_size && memcmp(param->info.name, entry->name, length) == 0) {
		return param;
	}
	return has_name(param->info.name, length, size) ? NULL : param;
}

static int validate_snapshot(size_t size, uint16_t *entry_count)
{
	uint32_t expected_crc;
	uint32_t actual_crc;
	uint32_t payload_size;
	size_t offset = KFSW_PARAM_PERSIST_HEADER_SIZE;

	if (size < KFSW_PARAM_PERSIST_HEADER_SIZE) {
		return -EMSGSIZE;
	}
	if (memcmp(snapshot, KFSW_PARAM_PERSIST_MAGIC, KFSW_PARAM_PERSIST_MAGIC_SIZE) != 0) {
		return -EBADMSG;
	}
	if (sys_get_be16(&snapshot[4]) != KFSW_PARAM_PERSIST_VERSION) {
		return -EPROTONOSUPPORT;
	}
	if ((sys_get_be16(&snapshot[6]) != KFSW_PARAM_PERSIST_HEADER_SIZE) ||
	    (sys_get_be16(&snapshot[14]) != 0U)) {
		return -EBADMSG;
	}

	payload_size = sys_get_be32(&snapshot[8]);
	*entry_count = sys_get_be16(&snapshot[12]);
	if ((payload_size != size - KFSW_PARAM_PERSIST_HEADER_SIZE) ||
	    (*entry_count > KFSW_PARAM_PERSIST_MAX_ENTRY_COUNT)) {
		return -EMSGSIZE;
	}

	expected_crc = sys_get_be32(&snapshot[KFSW_PARAM_PERSIST_CRC_OFFSET]);
	sys_put_be32(0U, &snapshot[KFSW_PARAM_PERSIST_CRC_OFFSET]);
	actual_crc = crc32_ieee(snapshot, size);
	if (actual_crc != expected_crc) {
		return -EBADMSG;
	}

	/* Raw names must differ even when this image does not own them. */
	for (uint16_t index = 0U; index < *entry_count; index++) {
		struct persist_entry entry;
		size_t start = offset;
		int result = next_entry(snapshot, size, &offset, &entry);

		if (result != 0 || has_name(entry.name, entry.name_size, start)) {
			return -EBADMSG;
		}
	}
	if (offset != size) {
		return -EBADMSG;
	}

	struct kfsw_param_selection seen = {0};

	offset = KFSW_PARAM_PERSIST_HEADER_SIZE;
	for (uint16_t index = 0U; index < *entry_count; index++) {
		struct persist_entry entry;

		(void)next_entry(snapshot, size, &offset, &entry);
		const struct kfsw_param_entry *param = lookup_current(&entry, size);

		if (param != NULL) {
			size_t slot = registry_index(param);

			if (kfsw_param_selected(&seen, slot)) {
				return -EBADMSG;
			}
			kfsw_param_select(&seen, slot);
		}
	}
	return 0;
}

/* The registry is immutable after initialization. The persistence mutex
 * protects the shared buffer and serializes all file operations. */
static int read_snapshot(size_t *size, uint16_t *count)
{
	int result = kfsw_snapshot_read(KFSW_PARAM_PERSIST_PATH, snapshot, sizeof(snapshot), size);

	if (result == -EFBIG || result == -EISDIR) {
		return -EMSGSIZE;
	}
	return result == 0 ? validate_snapshot(*size, count) : result;
}

/* Compact the existing file in place, retaining even unknown entries. */
static int retain_others(const struct kfsw_param_selection *selection, size_t *size,
			 uint16_t *count)
{
	size_t offset = KFSW_PARAM_PERSIST_HEADER_SIZE;
	size_t retained = offset;
	uint16_t kept = 0U;
	int result = read_snapshot(size, count);

	if (result == -ENOENT) {
		*size = offset;
		*count = 0U;
		return 0;
	}
	if (result != 0) {
		return result;
	}
	for (uint16_t i = 0U; i < *count; i++) {
		struct persist_entry entry;
		size_t start = offset;

		result = next_entry(snapshot, *size, &offset, &entry);
		if (result != 0) {
			return result;
		}
		const struct kfsw_param_entry *param = lookup(&entry);

		if (param == NULL || !kfsw_param_selected(selection, registry_index(param))) {
			memmove(snapshot + retained, snapshot + start, offset - start);
			retained += offset - start;
			kept++;
		}
	}
	*size = retained;
	*count = kept;
	return 0;
}

static bool entry_matches(const struct kfsw_param_entry *param_entry,
			  const struct persist_entry *persist_entry)
{
	uint16_t value_size;
	uint8_t type;

	if ((kfsw_param_wire_type_of(param_entry, &type, &value_size) != 0) ||
	    (type != persist_entry->type)) {
		return false;
	}
	if (type == KFSW_PARAM_WIRE_STRING) {
		return persist_entry->value_size <= param_entry->info.array_size;
	}
	return value_size == persist_entry->value_size;
}

static int walk_snapshot(size_t size, uint16_t entry_count, bool apply)
{
	size_t offset = KFSW_PARAM_PERSIST_HEADER_SIZE;

	for (uint16_t index = 0U; index < entry_count; index++) {
		struct persist_entry entry;
		const struct kfsw_param_entry *param_entry;
		int result = next_entry(snapshot, size, &offset, &entry);

		if (result != 0) {
			return result;
		}
		param_entry = lookup_current(&entry, size);
		if ((param_entry == NULL) || !kfsw_param_uses_snapshot(param_entry->info.flags)) {
			kfsw_log_warning("Ignoring unknown or owner-managed snapshot entry");
			continue;
		}
		if (!entry_matches(param_entry, &entry)) {
			kfsw_log_warning("Ignoring incompatible persistent parameter '%s'",
					 param_entry->info.name);
			continue;
		}
		struct kfsw_param_value value;

		if (kfsw_param_wire_decode(param_entry, entry.type, entry.value, entry.value_size,
					   &value) != 0) {
			kfsw_log_warning("Ignoring invalid persistent parameter '%s'",
					 param_entry->info.name);
			continue;
		}
		if (apply) {
			result = kfsw_param_wire_apply(param_entry, &value);
			if (result != 0) {
				return result;
			}
			kfsw_param_select(&restored, registry_index(param_entry));
		}
	}
	return 0;
}

static int apply_snapshot(size_t size, uint16_t entry_count)
{
	int result;

	kfsw_param_table_lock();
	result = walk_snapshot(size, entry_count, false);
	if (result == 0) {
		result = walk_snapshot(size, entry_count, true);
	}
	kfsw_param_table_unlock();
	return result;
}

static int persist_save(const struct kfsw_param_selection *selection)
{
	size_t snapshot_size = KFSW_PARAM_PERSIST_HEADER_SIZE;
	uint16_t count = 0U;
	int result;

	if (!kfsw_param_is_initialized() || !kfsw_storage_is_ready()) {
		return -EACCES;
	}

	k_mutex_lock(&kfsw_param_persist_lock, K_FOREVER);
	if (selection != NULL) {
		result = retain_others(selection, &snapshot_size, &count);
		if (result != 0) {
			goto out;
		}
	}
	result = build_snapshot(&snapshot_size, count, selection);
	if (result != 0) {
		goto out;
	}

	result = fs_mkdir(KFSW_PARAM_PERSIST_DIRECTORY);
	if ((result != 0) && (result != -EEXIST)) {
		goto out;
	}
	result = check_budget(snapshot_size);
	if (result != 0) {
		goto out;
	}
	result = kfsw_snapshot_write(KFSW_PARAM_PERSIST_PATH, KFSW_PARAM_PERSIST_TEMP_PATH,
				     snapshot, snapshot_size);
	if (result == 0) {
		atomic_set(&snapshot_bytes, (atomic_val_t)snapshot_size);
	}

out:
	k_mutex_unlock(&kfsw_param_persist_lock);
	return result;
}

static int persist_load(void)
{
	size_t size;
	uint16_t entry_count;
	int result;

	if (!kfsw_param_is_initialized() || !kfsw_storage_is_ready()) {
		return -EACCES;
	}

	k_mutex_lock(&kfsw_param_persist_lock, K_FOREVER);
	memset(&restored, 0, sizeof(restored));
	(void)fs_unlink(KFSW_PARAM_PERSIST_TEMP_PATH);
	result = read_snapshot(&size, &entry_count);
	if (result == 0) {
		result = apply_snapshot(size, entry_count);
	}
	if (result == 0) {
		/* Also recorded on load, so the size is known right after boot. */
		atomic_set(&snapshot_bytes, (atomic_val_t)size);
	}
	k_mutex_unlock(&kfsw_param_persist_lock);
	return result;
}

bool kfsw_param_persist_restored(const char *name)
{
	if (!kfsw_param_is_initialized() || name == NULL) {
		return false;
	}
	const struct kfsw_param_entry *entry = kfsw_param_find_name(name);

	k_mutex_lock(&kfsw_param_persist_lock, K_FOREVER);
	bool found = entry != NULL && kfsw_param_selected(&restored, registry_index(entry));

	k_mutex_unlock(&kfsw_param_persist_lock);
	return found;
}

static int compare_entry(const struct kfsw_param_entry *param, const struct persist_entry *entry)
{
	uint8_t value[KFSW_PARAM_WIRE_MAX_VALUE_SIZE];
	uint16_t size;

	if (!entry_matches(param, entry)) {
		return -ESTALE;
	}
	kfsw_param_table_lock();
	int result = kfsw_param_wire_encode(param, value, sizeof(value), &size);
	kfsw_param_table_unlock();
	if (result != 0) {
		return result;
	}
	return size == entry->value_size && memcmp(value, entry->value, size) == 0 ? 0 : -ESTALE;
}

int kfsw_param_persist_verify(const char *name)
{
	size_t size;
	size_t offset = KFSW_PARAM_PERSIST_HEADER_SIZE;
	uint16_t count;

	if (!kfsw_param_is_initialized() || !kfsw_storage_is_ready()) {
		return -EACCES;
	}
	const struct kfsw_param_entry *param = name != NULL ? kfsw_param_find_name(name) : NULL;

	if (param == NULL || !kfsw_param_uses_snapshot(param->info.flags)) {
		return -ENOENT;
	}
	k_mutex_lock(&kfsw_param_persist_lock, K_FOREVER);
	int result = read_snapshot(&size, &count);

	if (result == 0) {
		result = -ENOENT;
		for (uint16_t i = 0U; i < count; i++) {
			struct persist_entry entry;
			int status = next_entry(snapshot, size, &offset, &entry);

			if (status != 0) {
				result = status;
				break;
			}
			if (lookup_current(&entry, size) == param) {
				result = compare_entry(param, &entry);
				break;
			}
		}
	}
	k_mutex_unlock(&kfsw_param_persist_lock);
	return result;
}

int kfsw_param_persist_clear(void)
{
	int active_result;
	int temp_result;

	if (!kfsw_param_is_initialized() || !kfsw_storage_is_ready()) {
		return -EACCES;
	}

	k_mutex_lock(&kfsw_param_persist_lock, K_FOREVER);
	active_result = fs_unlink(KFSW_PARAM_PERSIST_PATH);
	temp_result = fs_unlink(KFSW_PARAM_PERSIST_TEMP_PATH);
	k_mutex_unlock(&kfsw_param_persist_lock);

	if ((active_result != 0) && (active_result != -ENOENT)) {
		return active_result;
	}
	return ((temp_result == 0) || (temp_result == -ENOENT)) ? 0 : temp_result;
}

/*
 * Count saves and the failures at one exit each.
 *
 * The failure needs its own counter and its own log line because one caller,
 * the autosave in kfsw_param_set, cannot pass the error on: the value is
 * already applied and live, so failing the set would be wrong. Without this the
 * node would report a persistent parameter as set and lose it at the next
 * reset, with nothing said anywhere.
 */
int kfsw_param_persist_selected(const struct kfsw_param_selection *selection)
{
	int result = persist_save(selection);

	if (result == 0) {
		/* Only the writer that crosses the threshold emits the warning. */
		uint32_t saves = kfsw_param_count_save();

		if ((CONFIG_KFSW_PARAM_PERSIST_SAVE_WARN > 0) &&
		    (saves == CONFIG_KFSW_PARAM_PERSIST_SAVE_WARN)) {
			kfsw_log_warning("PARAM: snapshots written since boot: %u. To reduce flash "
					 "wear, disable param_autosave and use 'param save'",
					 saves);
		}
	} else {
		kfsw_param_count_save_failure();
		kfsw_log_warning("PARAM: the snapshot was not written: %d; "
				 "persistent values will not survive a reset",
				 result);
	}
	return result;
}

int kfsw_param_persist_save(void)
{
	return kfsw_param_persist_selected(NULL);
}

int kfsw_param_persist_save_one(const char *name)
{
	struct kfsw_param_selection selection = {0};

	if (!kfsw_param_is_initialized()) {
		return -EACCES;
	}
	const struct kfsw_param_entry *entry = name != NULL ? kfsw_param_find_name(name) : NULL;

	if (entry == NULL || !kfsw_param_uses_snapshot(entry->info.flags)) {
		return -ENOENT;
	}
	kfsw_param_select(&selection, registry_index(entry));
	return kfsw_param_persist_selected(&selection);
}

int kfsw_param_persist_table_count(uint8_t table, uint16_t *count)
{
	uint16_t found = 0U;
	bool table_seen = false;

	if (count == NULL) {
		return -EINVAL;
	}

	/* Derive table existence from the entries, taking only one lock. */
	kfsw_param_table_lock();
	for (size_t index = 0U; index < kfsw_param_entry_count(); index++) {
		const struct kfsw_param_entry *entry = kfsw_param_entry_at(index);

		if ((entry == NULL) || ((uint8_t)(entry->info.id >> 8) != table)) {
			continue;
		}
		table_seen = true;
		if (kfsw_param_uses_snapshot(entry->info.flags)) {
			found++;
		}
	}
	kfsw_param_table_unlock();

	if (!table_seen) {
		return -ENOENT;
	}
	*count = found;
	return 0;
}

int kfsw_param_persist_load(void)
{
	int result = persist_load();

	/* A missing snapshot is the ordinary first boot, not a failure. */
	if ((result != 0) && (result != -ENOENT)) {
		kfsw_param_count_load_failure();
	}
	return result;
}
