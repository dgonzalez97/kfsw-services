#include <errno.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <kfsw/platform/storage.h>

#include "journal_store.h"

static int close_file(struct fs_file_t *file, int result)
{
	int closed = fs_close(file);

	return result ? result : closed;
}

static int write_all(struct fs_file_t *file, const uint8_t *bytes, size_t size)
{
	while (size != 0U) {
		ssize_t written = fs_write(file, bytes, size);

		if (written <= 0) {
			return written < 0 ? (int)written : -EIO;
		}
		bytes += written;
		size -= (size_t)written;
	}
	return 0;
}

static void encode(const struct kfsw_journal_record *record, uint8_t *bytes)
{
	memset(bytes, 0, KFSW_JOURNAL_RECORD_SIZE);
	/* codechecker_intentional [bugprone-not-null-terminated-result] a binary magic */
	memcpy(bytes, "KFE1", 4);
	bytes[4] = 1;
	bytes[5] = record->utc_valid;
	sys_put_be16(KFSW_JOURNAL_RECORD_SIZE, bytes + 6);
	sys_put_be64(record->sequence, bytes + 8);
	sys_put_be64(record->boot, bytes + 16);
	sys_put_be64(record->event.monotonic_us, bytes + 24);
	sys_put_be64((uint64_t)record->utc_seconds, bytes + 32);
	sys_put_be32(record->event.sequence, bytes + 40);
	sys_put_be16(record->event.source, bytes + 44);
	sys_put_be16(record->event.id, bytes + 46);
	bytes[48] = record->event.severity;
	bytes[49] = record->event.payload_size;
	memcpy(bytes + 52, record->event.payload, record->event.payload_size);
	sys_put_be32(crc32_ieee(bytes, 68), bytes + 68);
}

static int decode(const uint8_t *bytes, struct kfsw_journal_record *record)
{
	if ((memcmp(bytes, "KFE1", 4) != 0) || (bytes[4] != 1U) || (bytes[5] > 1U) ||
	    (sys_get_be16(bytes + 6) != KFSW_JOURNAL_RECORD_SIZE) ||
	    (sys_get_be32(bytes + 68) != crc32_ieee(bytes, 68)) ||
	    (sys_get_be16(bytes + 44) < KFSW_EVENT_SOURCE_BOOT) ||
	    (sys_get_be16(bytes + 44) > KFSW_EVENT_SOURCE_LIMITS) ||
	    (bytes[48] > KFSW_EVENT_CRITICAL) || (bytes[49] > KFSW_EVENT_MAX_PAYLOAD_SIZE) ||
	    (bytes[50] != 0U) || (bytes[51] != 0U)) {
		return -EBADMSG;
	}
	memset(record, 0, sizeof(*record));
	record->sequence = sys_get_be64(bytes + 8);
	record->boot = sys_get_be64(bytes + 16);
	if ((record->sequence == 0U) || (record->sequence == UINT64_MAX) || (record->boot == 0U) ||
	    (record->boot == UINT64_MAX)) {
		return -EBADMSG;
	}
	record->utc_valid = bytes[5] != 0U;
	record->utc_seconds = (int64_t)sys_get_be64(bytes + 32);
	record->event.monotonic_us = sys_get_be64(bytes + 24);
	record->event.sequence = sys_get_be32(bytes + 40);
	record->event.source = sys_get_be16(bytes + 44);
	record->event.id = sys_get_be16(bytes + 46);
	record->event.severity = bytes[48];
	record->event.payload_size = bytes[49];
	memcpy(record->event.payload, bytes + 52, record->event.payload_size);
	return 0;
}

int kfsw_journal_store_open(struct kfsw_journal_store *store)
{
	uint8_t header[KFSW_JOURNAL_HEADER_SIZE] = {0};
	uint8_t bytes[KFSW_JOURNAL_RECORD_SIZE];
	struct kfsw_journal_record record;
	struct fs_dirent info;
	struct fs_file_t file;
	int result;

	memset(store, 0, sizeof(*store));
	store->next_sequence = 1U;
	if (!kfsw_storage_is_ready()) {
		return -ENODEV;
	}
	result = fs_stat(KFSW_JOURNAL_PATH, &info);
	if ((result != 0) && (result != -ENOENT)) {
		return result;
	}
	fs_file_t_init(&file);
	/* A power cut while creating the file leaves it empty, before its header. */
	if ((result == -ENOENT) || ((info.type == FS_DIR_ENTRY_FILE) && (info.size == 0U))) {
		memcpy(header, "KFJ1", 4);
		header[4] = 2U;
		sys_put_be16(KFSW_JOURNAL_RECORD_SIZE, header + 6);
		sys_put_be32(KFSW_JOURNAL_TOTAL_CAPACITY, header + 8);
		sys_put_be32(crc32_ieee(header, 12), header + 12);
		result = fs_open(&file, KFSW_JOURNAL_PATH, FS_O_CREATE | FS_O_WRITE);
		if (result != 0) {
			return result;
		}
		result = write_all(&file, header, sizeof(header));
		if (result == 0) {
			result = fs_sync(&file);
		}
		result = close_file(&file, result);
		if (result != 0) {
			(void)fs_unlink(KFSW_JOURNAL_PATH);
		}
		store->ready = result == 0;
		return result;
	}
	if ((info.type != FS_DIR_ENTRY_FILE) ||
	    (info.size >
	     KFSW_JOURNAL_HEADER_SIZE + KFSW_JOURNAL_TOTAL_CAPACITY * KFSW_JOURNAL_RECORD_SIZE)) {
		return -EFBIG;
	}
	result = fs_open(&file, KFSW_JOURNAL_PATH, FS_O_READ);
	if (result != 0) {
		return result;
	}
	ssize_t read = fs_read(&file, header, sizeof(header));

	if ((read != sizeof(header)) || (memcmp(header, "KFJ1", 4) != 0) ||
	    ((header[4] != 1U) && (header[4] != 2U)) || (header[5] != 0U) ||
	    (sys_get_be16(header + 6) != KFSW_JOURNAL_RECORD_SIZE) ||
	    ((sys_get_be32(header + 8) != KFSW_JOURNAL_TOTAL_CAPACITY) &&
	     !((header[4] == 1U) && (sys_get_be32(header + 8) == CONFIG_KFSW_JOURNAL_CAPACITY))) ||
	    (sys_get_be32(header + 12) != crc32_ieee(header, 12))) {
		return close_file(&file, read < 0 ? (int)read : -EBADMSG);
	}
	for (size_t i = 0; i < ARRAY_SIZE(store->sequences); i++) {
		read = fs_read(&file, bytes, sizeof(bytes));
		if (read < 0) {
			return close_file(&file, (int)read);
		}
		if (read == 0) {
			break;
		}
		if (read != sizeof(bytes)) {
			store->corrupt++;
			break;
		}
		if (decode(bytes, &record) != 0) {
			store->corrupt++;
			continue;
		}
		bool duplicate = false;
		for (size_t previous = 0; previous < i; previous++) {
			if (store->sequences[previous] == record.sequence) {
				duplicate = true;
				break;
			}
		}
		if (duplicate) {
			store->corrupt++;
			continue;
		}
		store->sequences[i] = record.sequence;
		store->classes[i] = kfsw_event_retention(record.event.source, record.event.id);
		store->next_sequence = MAX(store->next_sequence, record.sequence + 1U);
		store->highest_boot = MAX(store->highest_boot, record.boot);
		store->held++;
	}
	result = close_file(&file, 0);
	store->ready = result == 0;
	return result;
}

static size_t retention_limit(enum kfsw_event_retention kind)
{
	if (kind == KFSW_EVENT_ROUTINE) {
		return CONFIG_KFSW_JOURNAL_CAPACITY;
	}
	if (kind == KFSW_EVENT_FAULT) {
		return CONFIG_KFSW_JOURNAL_EVIDENCE_DEPTH;
	}
	return 1U;
}

static int select_slot(const struct kfsw_journal_store *store,
		       const struct kfsw_journal_record *record)
{
	const size_t capacity = ARRAY_SIZE(store->sequences);
	size_t counts[KFSW_EVENT_FAULT + 1U] = {0};
	size_t oldest[KFSW_EVENT_FAULT + 1U];
	size_t free_slot = capacity;
	enum kfsw_event_retention kind =
		kfsw_event_retention(record->event.source, record->event.id);
	for (size_t i = 0; i < ARRAY_SIZE(oldest); i++) {
		oldest[i] = capacity;
	}
	for (size_t i = 0; i < capacity; i++) {
		if (store->sequences[i] == record->sequence) {
			return (int)i;
		}
		if (store->sequences[i] == 0U) {
			if (free_slot == capacity) {
				free_slot = i;
			}
			continue;
		}
		uint8_t held_kind = store->classes[i];
		counts[held_kind]++;
		if (oldest[held_kind] == capacity ||
		    store->sequences[i] < store->sequences[oldest[held_kind]]) {
			oldest[held_kind] = i;
		}
	}
	if (record->sequence < store->next_sequence) {
		return -ESTALE;
	}
	if (counts[kind] >= retention_limit(kind)) {
		return (int)oldest[kind];
	}
	if (free_slot != capacity) {
		return (int)free_slot;
	}
	/* Legacy files can contain more boot reports than the new reservations. */
	size_t victim = capacity;
	for (size_t i = 0; i < ARRAY_SIZE(counts); i++) {
		if (counts[i] > retention_limit(i) &&
		    (victim == capacity ||
		     store->sequences[oldest[i]] < store->sequences[victim])) {
			victim = oldest[i];
		}
	}
	return victim == capacity ? -ENOSPC : (int)victim;
}

int kfsw_journal_store_append(struct kfsw_journal_store *store, struct kfsw_journal_record *record)
{
	uint8_t bytes[KFSW_JOURNAL_RECORD_SIZE];
	struct fs_file_t file;
	size_t slot;
	int result;

	if (!store->ready || !kfsw_storage_is_ready()) {
		return -ENODEV;
	}
	if ((record->boot == 0U) || (record->boot == UINT64_MAX) ||
	    (record->event.payload_size > KFSW_EVENT_MAX_PAYLOAD_SIZE) ||
	    (record->event.severity > KFSW_EVENT_CRITICAL)) {
		return -EINVAL;
	}
	if (record->sequence == 0U) {
		record->sequence = store->next_sequence;
	}
	if ((record->sequence == UINT64_MAX) || (record->sequence > store->next_sequence)) {
		return -EOVERFLOW;
	}
	enum kfsw_event_retention kind =
		kfsw_event_retention(record->event.source, record->event.id);
	result = select_slot(store, record);
	if (result < 0) {
		return result;
	}
	slot = (size_t)result;

	if (store->sequences[slot] != 0U && store->sequences[slot] != record->sequence &&
	    store->replacement_sequence == 0U) {
		store->replacement_sequence = record->sequence;
		store->replacement_class = store->classes[slot];
	}
	encode(record, bytes);
	fs_file_t_init(&file);
	result = fs_open(&file, KFSW_JOURNAL_PATH, FS_O_WRITE);
	if (result != 0) {
		store->ready = false;
		return result;
	}
	result = fs_seek(&file, KFSW_JOURNAL_HEADER_SIZE + slot * sizeof(bytes), FS_SEEK_SET);
	if (result == 0) {
		result = write_all(&file, bytes, sizeof(bytes));
	}
	if (result == 0) {
		result = fs_sync(&file);
	}
	result = close_file(&file, result);
	if (result != 0) {
		store->ready = false;
		return result;
	}
	if (store->sequences[slot] == 0U) {
		store->held++;
	}
	if (store->replacement_sequence == record->sequence) {
		uint32_t *loss = store->replacement_class == KFSW_EVENT_ROUTINE
					 ? &store->overwritten
					 : &store->protected_overwritten;
		if (*loss != UINT32_MAX) {
			(*loss)++;
		}
		store->replacement_sequence = 0U;
	}
	store->sequences[slot] = record->sequence;
	store->classes[slot] = kind;
	store->next_sequence = MAX(store->next_sequence, record->sequence + 1U);
	store->highest_boot = MAX(store->highest_boot, record->boot);
	return 0;
}

static int read_slot(size_t slot, uint64_t sequence, struct kfsw_journal_record *record)
{
	uint8_t bytes[KFSW_JOURNAL_RECORD_SIZE];
	struct fs_file_t file;
	int result;

	fs_file_t_init(&file);
	result = fs_open(&file, KFSW_JOURNAL_PATH, FS_O_READ);
	if (result != 0) {
		return result;
	}
	result = fs_seek(&file, KFSW_JOURNAL_HEADER_SIZE + slot * sizeof(bytes), FS_SEEK_SET);
	if (result == 0) {
		ssize_t read = fs_read(&file, bytes, sizeof(bytes));

		result = (read < 0) ? (int)read
				    : ((read == sizeof(bytes)) ? decode(bytes, record) : -EBADMSG);
		if ((result == 0) && (record->sequence != sequence)) {
			result = -EBADMSG;
		}
	}
	return close_file(&file, result);
}

int kfsw_journal_store_get(struct kfsw_journal_store *store, uint16_t age,
			   struct kfsw_journal_record *record)
{
	uint64_t ceiling = UINT64_MAX;
	size_t slot = 0;

	if (!store->ready) {
		return -ENODEV;
	}
	if (age >= store->held) {
		return -ENOENT;
	}
	for (unsigned int rank = 0; rank <= age; rank++) {
		uint64_t sequence = 0;

		for (size_t i = 0; i < ARRAY_SIZE(store->sequences); i++) {
			if ((store->sequences[i] > sequence) && (store->sequences[i] < ceiling)) {
				sequence = store->sequences[i];
				slot = i;
			}
		}
		ceiling = sequence;
	}
	return read_slot(slot, ceiling, record);
}

int kfsw_journal_store_get_after(struct kfsw_journal_store *store, uint64_t sequence,
				 struct kfsw_journal_record *record)
{
	uint64_t next = UINT64_MAX;
	size_t slot = 0;

	if (!store->ready) {
		return -ENODEV;
	}
	for (size_t i = 0; i < ARRAY_SIZE(store->sequences); i++) {
		if ((store->sequences[i] > sequence) && (store->sequences[i] < next)) {
			next = store->sequences[i];
			slot = i;
		}
	}
	return (next == UINT64_MAX) ? -ENOENT : read_slot(slot, next, record);
}
