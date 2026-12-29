#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/cbprintf.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include <kfsw/platform/time.h>

#include "log_history_internal.h"

#if CONFIG_KFSW_LOG_HISTORY_RETAINED
/* Out of .bss, so start-up does not clear it. */
#define KFSW_LOG_RETAINED __noinit
#else
#define KFSW_LOG_RETAINED
#endif

BUILD_ASSERT(CBPRINTF_PACKAGE_ALIGNMENT <= 8, "a held package must be aligned for cbprintf");
BUILD_ASSERT(CONFIG_KFSW_LOG_HISTORY_EVIDENCE_DEPTH + 2 <= KFSW_LOG_HISTORY_MAX_READ,
	     "a full history read must include every protected slot");

static KFSW_LOG_RETAINED struct kfsw_log_encoded
	records[CONFIG_KFSW_LOG_HISTORY_DEPTH + 2 + CONFIG_KFSW_LOG_HISTORY_EVIDENCE_DEPTH];
static KFSW_LOG_RETAINED struct kfsw_log_retained_header header;
static struct k_spinlock history_lock;
/* In .bss either way, so it is false once per boot. */
static bool restored;

static uint32_t header_crc(const struct kfsw_log_retained_header *value)
{
	/* Over everything except the CRC itself. */
	return crc32_ieee((const uint8_t *)value, offsetof(struct kfsw_log_retained_header, crc));
}

static uint32_t record_crc(const struct kfsw_log_encoded *record)
{
	return crc32_ieee_update(
		crc32_ieee((const uint8_t *)record, offsetof(struct kfsw_log_encoded, crc)),
		record->data, record->size);
}

/*
 * A package holds addresses, so a damaged one must never be formatted. A
 * sequence the header does not cover is a record the reset interrupted.
 */
static bool record_intact(const struct kfsw_log_encoded *record)
{
	return (record->sequence < header.next_sequence) &&
	       (record->size <= sizeof(record->data)) && (record->crc == record_crc(record));
}

/*
 * Changes with the revisions and with where the image keeps its read-only
 * data, which is where package format strings point.
 */
static uint32_t image_identity(void)
{
	static const char revisions[] = KFSW_BUILD_REVISIONS;
	const uintptr_t anchor = (uintptr_t)revisions;

	return crc32_ieee_update(crc32_ieee((const uint8_t *)revisions, sizeof(revisions)),
				 (const uint8_t *)&anchor, sizeof(anchor));
}

/* Caller holds the lock. */
static void publish_header(void)
{
	header.crc = header_crc(&header);
}

/*
 * Decide once per boot whether the retained ring belongs to this image. A
 * mismatch starts clean, and a record that did not survive is dropped.
 * Caller holds the lock.
 */
static void restore_once(void)
{
	bool valid;

	if (restored) {
		return;
	}
	restored = true;

	valid = (header.magic == KFSW_LOG_RETAINED_MAGIC) &&
		(header.version == KFSW_LOG_RETAINED_VERSION) &&
		(header.depth == ARRAY_SIZE(records)) &&
		(header.record_size == sizeof(records[0])) && (header.image == image_identity()) &&
		(header.next_sequence > 0U) && (header.crc == header_crc(&header));

	if (!valid) {
		header = (struct kfsw_log_retained_header){
			.magic = KFSW_LOG_RETAINED_MAGIC,
			.version = KFSW_LOG_RETAINED_VERSION,
			.depth = ARRAY_SIZE(records),
			.record_size = sizeof(records[0]),
			.image = image_identity(),
			.next_sequence = 1U,
		};
		memset(records, 0, sizeof(records));
		publish_header();
		return;
	}
	for (size_t i = 0; i < ARRAY_SIZE(records); i++) {
		if ((records[i].sequence != 0U) && !record_intact(&records[i])) {
			memset(&records[i], 0, sizeof(records[i]));
		}
	}
}

void kfsw_log_history_append(uint8_t module, uint8_t severity, const char *format, va_list args,
			     const char *text, bool truncated, enum kfsw_log_evidence evidence)
{
	k_spinlock_key_t key = k_spin_lock(&history_lock);
	struct kfsw_log_encoded *record;
	va_list copy;
	int size;

	restore_once();
	size_t first = 0;
	size_t count = CONFIG_KFSW_LOG_HISTORY_DEPTH;
	if (evidence == KFSW_LOG_RESET) {
		first = count;
		count = 1;
	} else if (evidence == KFSW_LOG_LASTWORDS) {
		first = count + 1U;
		count = 1;
	} else if (evidence == KFSW_LOG_FAULT) {
		first = count + 2U;
		count = CONFIG_KFSW_LOG_HISTORY_EVIDENCE_DEPTH;
	}
	size_t slot = first;
	for (size_t i = first; i < first + count; i++) {
		if (records[i].sequence < records[slot].sequence) {
			slot = i;
		}
	}
	record = &records[slot];
	const bool replaces = record->sequence != 0U;

	*record = (struct kfsw_log_encoded){
		.sequence = header.next_sequence,
		.uptime_ms = kfsw_time_monotonic_ms(),
		.module = module,
		.severity = severity,
		.truncated = truncated,
		.evidence = evidence,
	};

	/* Packaged in place, so the record costs no stack in the caller. */
	va_copy(copy, args);
	size = cbvprintf_package(record->data, sizeof(record->data), 0U, format, copy);
	va_end(copy);
	if (size > 0) {
		record->package = true;
		record->size = (uint16_t)size;
	} else {
		size_t length = 0U;

		while (length < sizeof(record->data) && text[length] != '\0') {
			length++;
		}

		if (length == sizeof(record->data)) {
			length--;
			record->truncated = true;
		}
		memcpy(record->data, text, length);
		record->size = (uint16_t)length;
	}
	record->crc = record_crc(record);

	/* The header last, so a reset during a write costs that record, not the ring. */
	header.next_sequence++;
	if (replaces) {
		uint32_t *loss = evidence == KFSW_LOG_ORDINARY ? &header.overwritten
							       : &header.protected_overwritten;
		if (*loss != UINT32_MAX) {
			(*loss)++;
		}
	}
	publish_header();
	k_spin_unlock(&history_lock, key);
}

static int select_window(uint16_t count, uint64_t ceiling, bool reserve,
			 struct kfsw_log_history_window *window)
{
	k_spinlock_key_t key;

	if ((window == NULL) || (count == 0U) || (count > KFSW_LOG_HISTORY_MAX_READ)) {
		return -EINVAL;
	}
	key = k_spin_lock(&history_lock);
	restore_once();
	*window = (struct kfsw_log_history_window){
		.end = header.next_sequence,
		.first = header.next_sequence,
		.overwritten = header.overwritten,
		.protected_overwritten = header.protected_overwritten,
	};
	if (reserve) {
		for (size_t i = CONFIG_KFSW_LOG_HISTORY_DEPTH; i < ARRAY_SIZE(records); i++) {
			if (records[i].sequence != 0U && window->count < count) {
				window->sequences[window->count++] = records[i].sequence;
			}
		}
	}
	while (window->count < count) {
		uint64_t newest = 0;
		for (size_t i = 0; i < ARRAY_SIZE(records); i++) {
			if (reserve && i >= CONFIG_KFSW_LOG_HISTORY_DEPTH) {
				continue;
			}
			if (records[i].sequence > newest && records[i].sequence < ceiling) {
				newest = records[i].sequence;
			}
		}
		if (newest == 0U) {
			break;
		}
		window->sequences[window->count++] = newest;
		ceiling = newest;
	}
	for (size_t i = 1; i < window->count; i++) {
		uint64_t value = window->sequences[i];
		size_t j = i;
		while (j > 0U && window->sequences[j - 1U] > value) {
			window->sequences[j] = window->sequences[j - 1U];
			j--;
		}
		window->sequences[j] = value;
	}
	if (window->count != 0U) {
		window->first = window->sequences[0];
	}
	k_spin_unlock(&history_lock, key);
	return 0;
}

int kfsw_log_history_window(uint16_t count, struct kfsw_log_history_window *window)
{
	/* At the operator's full read limit, reserve read space for evidence too. */
	return select_window(count, UINT64_MAX, count == KFSW_LOG_HISTORY_MAX_READ, window);
}

int kfsw_log_history_window_before(uint16_t count, uint64_t before,
				   struct kfsw_log_history_window *window)
{
	return select_window(count, before, false, window);
}

int kfsw_log_history_get_encoded(uint64_t sequence, struct kfsw_log_encoded *record)
{
	k_spinlock_key_t key;
	if (record == NULL) {
		return -EINVAL;
	}
	key = k_spin_lock(&history_lock);
	restore_once();
	if (sequence != 0U && sequence < header.next_sequence) {
		for (size_t i = 0; i < ARRAY_SIZE(records); i++) {
			if (records[i].sequence == sequence &&
			    records[i].size <= sizeof(records[i].data)) {
				*record = records[i];
				k_spin_unlock(&history_lock, key);
				return 0;
			}
		}
	}
	k_spin_unlock(&history_lock, key);
	return -ENOENT;
}

struct text_sink {
	char *text;
	size_t length;
	bool full;
};

static int put_char(int c, void *context)
{
	struct text_sink *sink = context;

	if (sink->length + 1U >= KFSW_LOG_TEXT_SIZE) {
		sink->full = true;
		return c;
	}
	sink->text[sink->length++] = ((c == '\n') || (c == '\r')) ? ' ' : (char)c;
	return c;
}

void kfsw_log_history_format(const struct kfsw_log_encoded *encoded, struct kfsw_log_record *record)
{
	struct text_sink sink = {0};

	*record = (struct kfsw_log_record){
		.sequence = encoded->sequence,
		.uptime_ms = encoded->uptime_ms,
		.module = encoded->module,
		.severity = encoded->severity,
		.truncated = encoded->truncated,
	};
	sink.text = record->text;
	if (encoded->package) {
		(void)cbpprintf(put_char, &sink, (void *)encoded->data);
	} else {
		sink.length = MIN(encoded->size, sizeof(record->text) - 1U);
		memcpy(record->text, encoded->data, sink.length);
	}
	record->text[sink.length] = '\0';
	record->truncated = record->truncated || sink.full;
}

int kfsw_log_history_get(uint64_t sequence, struct kfsw_log_record *record)
{
	struct kfsw_log_encoded encoded;
	int result;

	if (record == NULL) {
		return -EINVAL;
	}
	result = kfsw_log_history_get_encoded(sequence, &encoded);
	if (result == 0) {
		kfsw_log_history_format(&encoded, record);
	}
	return result;
}

#if CONFIG_ZTEST
uint32_t kfsw_log_history_image(void)
{
	return image_identity();
}

struct kfsw_log_encoded *kfsw_log_history_slot(uint64_t sequence)
{
	for (size_t i = 0; i < ARRAY_SIZE(records); i++) {
		if (records[i].sequence == sequence) {
			return &records[i];
		}
	}
	return NULL;
}

uint32_t kfsw_log_history_header_crc(const struct kfsw_log_retained_header *retained)
{
	return header_crc(retained);
}

void kfsw_log_history_install_retained(const struct kfsw_log_retained_header *retained)
{
	k_spinlock_key_t key = k_spin_lock(&history_lock);

	header = *retained;
	restored = false;
	k_spin_unlock(&history_lock, key);
}
#endif
