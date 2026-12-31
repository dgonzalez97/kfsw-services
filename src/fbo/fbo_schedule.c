#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#if CONFIG_KFSW_COMMAND_CSP
#include <kfsw/comms/csp.h>
#endif
#include <kfsw/platform/time.h>
#include <kfsw/services/command.h>
#include <kfsw/services/fbo.h>
#if CONFIG_KFSW_FBO_SCHEDULE_PERSIST
#include <zephyr/fs/fs.h>
#include <kfsw/platform/storage.h>
#include <kfsw/services/snapshot.h>
#endif
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_FBO
#include <kfsw/services/log.h>

#include "../command/command_admission.h"
#include "fbo_internal.h"

/*
 * Time-tagged releases. The queue lives in RAM, and with
 * CONFIG_KFSW_FBO_SCHEDULE_PERSIST every change is also saved before it takes
 * effect, so a reset leaves a record of what was asked for and what already
 * ran.
 *
 * A relative entry is due against the monotonic clock, so it is right on a
 * node that was never told the time and a wall clock step does not move it. An
 * absolute entry is due against the wall clock and needs it to have been set.
 */

/** Longest a relative entry may be put off: a week. */
#define KFSW_FBO_SCHEDULE_DELAY_MAX_S 604800
/** Matches the Kconfig range, so a value accepted here is one it could be built with. */
#define KFSW_FBO_SCHEDULE_LATENCY_MAX_S 3600U

struct slot {
	struct kfsw_fbo_schedule_entry entry;
	/** Relative entry: monotonic millisecond it is due. */
	int64_t due_uptime_ms;
	/** Which finished entry is older; zero for one read back at boot. */
	uint32_t finished;
	bool used;
};

static struct slot slots[CONFIG_KFSW_FBO_SCHEDULE_ENTRIES];
/* The finished entry an add replaces, kept until the add is saved. */
static struct slot replaced;
static uint32_t finished_count;
static K_MUTEX_DEFINE(queue_lock);
static K_SEM_DEFINE(wake, 0, 1);

/* Applying the latency parameter need not wait for a queue save. */
static atomic_t latency_s = ATOMIC_INIT(CONFIG_KFSW_FBO_SCHEDULE_LATENCY_S);

/* The queue lock protects the per-boot counters and the slots they describe. */
static uint32_t releases;
static uint32_t refusals;
static uint32_t overdues;
static uint32_t clock_steps;
static int last_error;

/* One add at a time under the queue lock, and one release at a time on the
 * release thread, so each parse has its own storage instead of a stack copy.
 */
static char add_text[KFSW_COMMAND_MAX_ARGS][KFSW_COMMAND_MAX_TEXT_SIZE + 1U];
static char release_text[KFSW_COMMAND_MAX_ARGS][KFSW_COMMAND_MAX_TEXT_SIZE + 1U];

#if CONFIG_KFSW_FBO_SCHEDULE_PERSIST
/*
 * The saved queue: a header, one fixed-size record per absolute entry, then a
 * CRC32 of everything before it. Big-endian throughout. It is written one
 * entry at a time, so the queue is never copied whole into RAM.
 */
#define RECORD_PATH KFSW_STORAGE_MOUNT_POINT KFSW_FBO_SCHEDULE_FILE
#define RECORD_TEMPORARY_PATH KFSW_STORAGE_MOUNT_POINT "/fbo-schedule.tmp"
#define RECORD_VERSION 1U
#define RECORD_CRC_SIZE 4U

static const uint8_t record_magic[4] = {'K', 'F', 'S', 'Q'};

enum record_header_field {
	HEADER_VERSION = 4,
	HEADER_COUNT = 5,
	HEADER_ENTRY_SIZE = 6,
	HEADER_SIZE = 8,
};

enum record_entry_field {
	FIELD_SLOT = 0,
	FIELD_KIND = 1,
	FIELD_STATUS = 2,
	FIELD_COMMAND_STATUS = 3,
	FIELD_NODE = 4,
	FIELD_COMMAND_ID = 6,
	FIELD_DUE_UTC = 8,
	FIELD_RELEASED_UTC = 16,
	FIELD_DELAY_S = 24,
	FIELD_CONTENT_HASH = 28,
	FIELD_RESULT = 32,
	FIELD_LINE = 36,
};

#define RECORD_ENTRY_SIZE (FIELD_LINE + KFSW_FBO_SCHEDULE_LINE_MAX)

BUILD_ASSERT(CONFIG_KFSW_FBO_SCHEDULE_ENTRIES <= UINT8_MAX, "a slot is one byte in the record");

/* Used under the queue lock only. */
static uint8_t record_entry[RECORD_ENTRY_SIZE];
static uint32_t save_failures;
#endif

static void increment(uint32_t *counter)
{
	if (*counter < UINT32_MAX) {
		(*counter)++;
	}
}

static size_t tokenise(char *text, char **tokens, size_t max)
{
	size_t count = 0U;
	char *cursor = text;

	while ((count < max) && (*cursor != '\0')) {
		while ((*cursor == ' ') || (*cursor == '\t')) {
			cursor++;
		}
		if (*cursor == '\0') {
			break;
		}
		tokens[count++] = cursor;
		while ((*cursor != '\0') && (*cursor != ' ') && (*cursor != '\t')) {
			cursor++;
		}
		if (*cursor != '\0') {
			*cursor = '\0';
			cursor++;
		}
	}
	return count;
}

/*
 * Resolve an entry's text into a command and its arguments. Used at add, so a
 * bad entry is refused while an operator is listening, and again at release,
 * where the text is the record of what was asked for.
 */
static int build(char *text, char storage[][KFSW_COMMAND_MAX_TEXT_SIZE + 1U],
		 struct kfsw_command_info *info, struct kfsw_command_arg *args, size_t *count)
{
	char *tokens[KFSW_COMMAND_MAX_ARGS + 2U];
	size_t words = tokenise(text, tokens, ARRAY_SIZE(tokens));
	int outcome;

	if (words == 0U) {
		return -EINVAL;
	}
	if (words > (KFSW_COMMAND_MAX_ARGS + 1U)) {
		return -E2BIG;
	}
	outcome = kfsw_command_find(tokens[0], info);
	if (outcome != 0) {
		return outcome;
	}
	if ((words - 1U) != info->arg_count) {
		return -EINVAL;
	}
	for (size_t index = 0U; index < info->arg_count; index++) {
		if (strlen(tokens[index + 1U]) > KFSW_COMMAND_MAX_TEXT_SIZE) {
			return -EINVAL;
		}
		strcpy(storage[index], tokens[index + 1U]);
		outcome = kfsw_command_parse_arg(storage[index], info->arg_types[index],
						 &args[index]);
		if (outcome != 0) {
			return outcome;
		}
	}
	*count = info->arg_count;
	return 0;
}

/*
 * CRC32 over what an upload asked for: the kind, the time, the node and the
 * text. Two adds of the same content give the same hash, which is what makes
 * an upload idempotent and a partial one visible.
 */
static uint32_t content_hash(uint8_t kind, int64_t when, uint16_t node, const char *line)
{
	uint8_t header[13];

	header[0] = kind;
	sys_put_be64((uint64_t)when, &header[1]);
	sys_put_be16(node, &header[9]);
	sys_put_be16(0U, &header[11]);
	return crc32_ieee_update(crc32_ieee(header, sizeof(header)), (const uint8_t *)line,
				 strlen(line));
}

/* Hash of the queue content, slot order, so the ground can address it. */
static uint32_t queue_hash(void)
{
	uint32_t hash = 0U;
	uint8_t word[4];

	for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
		if (!slots[index].used) {
			continue;
		}
		sys_put_be32(slots[index].entry.content_hash, word);
		hash = crc32_ieee_update(hash, word, sizeof(word));
	}
	return hash;
}

static bool live(const struct slot *slot)
{
	return slot->used && ((slot->entry.status == KFSW_FBO_ENTRY_SCHEDULED) ||
			      (slot->entry.status == KFSW_FBO_ENTRY_RUNNING));
}

/* Record the end of an entry, so the oldest result is the first to give way. */
static void finish(struct slot *slot, enum kfsw_fbo_entry_status status)
{
	slot->entry.status = status;
	slot->finished = ++finished_count;
}

/*
 * A free slot, or the oldest finished one: a result nobody has cleared must not
 * keep the node from acting. ARRAY_SIZE(slots) when every entry is still live.
 */
static size_t slot_for_add(void)
{
	size_t oldest = ARRAY_SIZE(slots);

	for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
		if (!slots[index].used) {
			return index;
		}
		if (!live(&slots[index]) && ((oldest == ARRAY_SIZE(slots)) ||
					     (slots[index].finished < slots[oldest].finished))) {
			oldest = index;
		}
	}
	return oldest;
}

#if CONFIG_KFSW_FBO_SCHEDULE_PERSIST
static void encode(const struct slot *slot, uint8_t *out)
{
	const struct kfsw_fbo_schedule_entry *entry = &slot->entry;

	memset(out, 0, RECORD_ENTRY_SIZE);
	out[FIELD_SLOT] = (uint8_t)entry->index;
	out[FIELD_KIND] = entry->kind;
	out[FIELD_STATUS] = entry->status;
	out[FIELD_COMMAND_STATUS] = entry->command_status;
	sys_put_be16(entry->node, &out[FIELD_NODE]);
	sys_put_be16(entry->command_id, &out[FIELD_COMMAND_ID]);
	sys_put_be64((uint64_t)entry->due_utc, &out[FIELD_DUE_UTC]);
	sys_put_be64((uint64_t)entry->released_utc, &out[FIELD_RELEASED_UTC]);
	sys_put_be32(entry->delay_s, &out[FIELD_DELAY_S]);
	sys_put_be32(entry->content_hash, &out[FIELD_CONTENT_HASH]);
	sys_put_be32((uint32_t)entry->result, &out[FIELD_RESULT]);
	strcpy((char *)&out[FIELD_LINE], entry->line);
}

/* Restore one entry into its slot. The whole record is checked by the caller. */
static int decode(const uint8_t *in)
{
	const char *line = (const char *)&in[FIELD_LINE];
	size_t index = in[FIELD_SLOT];
	struct slot *slot;

	if ((index >= ARRAY_SIZE(slots)) || slots[index].used) {
		return -EBADMSG;
	}
	if ((in[FIELD_KIND] > KFSW_FBO_TIME_ABSOLUTE) ||
	    (in[FIELD_STATUS] > KFSW_FBO_ENTRY_DROPPED)) {
		return -EBADMSG;
	}
	if ((line[0] == '\0') || (memchr(line, '\0', KFSW_FBO_SCHEDULE_LINE_MAX) == NULL)) {
		return -EBADMSG;
	}
	slot = &slots[index];
	memset(slot, 0, sizeof(*slot));
	strcpy(slot->entry.line, line);
	slot->entry.index = (uint16_t)index;
	slot->entry.kind = in[FIELD_KIND];
	slot->entry.status = in[FIELD_STATUS];
	slot->entry.command_status = in[FIELD_COMMAND_STATUS];
	slot->entry.node = sys_get_be16(&in[FIELD_NODE]);
	slot->entry.command_id = sys_get_be16(&in[FIELD_COMMAND_ID]);
	slot->entry.due_utc = (int64_t)sys_get_be64(&in[FIELD_DUE_UTC]);
	slot->entry.released_utc = (int64_t)sys_get_be64(&in[FIELD_RELEASED_UTC]);
	slot->entry.delay_s = sys_get_be32(&in[FIELD_DELAY_S]);
	slot->entry.content_hash = sys_get_be32(&in[FIELD_CONTENT_HASH]);
	slot->entry.result = (int)(int32_t)sys_get_be32(&in[FIELD_RESULT]);
	slot->used = true;
	return 0;
}

/* A reset ends a relative entry, so only absolute ones are worth a flash write. */
static bool belongs_in_record(const struct slot *slot)
{
	return slot->used && (slot->entry.kind == KFSW_FBO_TIME_ABSOLUTE);
}

/* Save the absolute entries as they stand, with the queue lock held. */
static int save(void)
{
	uint8_t header[HEADER_SIZE] = {0};
	uint8_t trailer[RECORD_CRC_SIZE];
	struct fs_file_t file;
	uint32_t crc;
	int result;

	memcpy(header, record_magic, sizeof(record_magic));
	header[HEADER_VERSION] = RECORD_VERSION;
	for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
		header[HEADER_COUNT] += belongs_in_record(&slots[index]) ? 1U : 0U;
	}
	sys_put_be16(RECORD_ENTRY_SIZE, &header[HEADER_ENTRY_SIZE]);

	result = kfsw_snapshot_begin(&file, RECORD_TEMPORARY_PATH);
	if (result == 0) {
		crc = crc32_ieee(header, sizeof(header));
		result = kfsw_snapshot_append(&file, header, sizeof(header));
		for (size_t index = 0U; (result == 0) && (index < ARRAY_SIZE(slots)); index++) {
			if (!belongs_in_record(&slots[index])) {
				continue;
			}
			encode(&slots[index], record_entry);
			crc = crc32_ieee_update(crc, record_entry, sizeof(record_entry));
			result = kfsw_snapshot_append(&file, record_entry, sizeof(record_entry));
		}
		if (result == 0) {
			sys_put_be32(crc, trailer);
			result = kfsw_snapshot_append(&file, trailer, sizeof(trailer));
		}
		result = kfsw_snapshot_finish(&file, RECORD_PATH, RECORD_TEMPORARY_PATH, result);
	}
	if (result != 0) {
		increment(&save_failures);
		kfsw_log_error("FBO: the queue was not saved (%d)", result);
	}
	return result;
}

static int read_exact(struct fs_file_t *file, uint8_t *data, size_t size)
{
	ssize_t read = fs_read(file, data, size);

	if (read < 0) {
		return (int)read;
	}
	return ((size_t)read == size) ? 0 : -EBADMSG;
}

static bool header_is_good(const uint8_t *header)
{
	return (memcmp(header, record_magic, sizeof(record_magic)) == 0) &&
	       (header[HEADER_VERSION] == RECORD_VERSION) &&
	       (header[HEADER_COUNT] <= ARRAY_SIZE(slots)) &&
	       (sys_get_be16(&header[HEADER_ENTRY_SIZE]) == RECORD_ENTRY_SIZE);
}

/* Fill the empty queue from the record; on any fault, leave it empty. */
static int load(void)
{
	uint8_t header[HEADER_SIZE];
	/* One byte past the CRC, so anything after it shows as damage too. */
	uint8_t trailer[RECORD_CRC_SIZE + 1U];
	struct fs_file_t file;
	ssize_t read;
	uint32_t crc;
	int result;

	fs_file_t_init(&file);
	result = fs_open(&file, RECORD_PATH, FS_O_READ);
	if (result == -ENOENT) {
		return 0;
	}
	if (result != 0) {
		return result;
	}
	result = read_exact(&file, header, sizeof(header));
	if ((result == 0) && !header_is_good(header)) {
		result = -EBADMSG;
	}
	crc = crc32_ieee(header, sizeof(header));
	for (uint8_t entry = 0U; (result == 0) && (entry < header[HEADER_COUNT]); entry++) {
		result = read_exact(&file, record_entry, sizeof(record_entry));
		if (result == 0) {
			crc = crc32_ieee_update(crc, record_entry, sizeof(record_entry));
			result = decode(record_entry);
		}
	}
	if (result == 0) {
		read = fs_read(&file, trailer, sizeof(trailer));
		if (read < 0) {
			result = (int)read;
		} else if ((read != RECORD_CRC_SIZE) || (sys_get_be32(trailer) != crc)) {
			result = -EBADMSG;
		}
	}
	(void)fs_close(&file);
	if (result != 0) {
		memset(slots, 0, sizeof(slots));
	}
	return result;
}

/*
 * What a reset did to each entry. PROVISIONAL policy, see the Kconfig help.
 * Absolute entries are left alone: the sweep runs them once the clock is set,
 * or reports them overdue past the latency buffer, the same as without a reset.
 */
static bool settle_after_reset(void)
{
	bool changed = false;

	for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
		struct kfsw_fbo_schedule_entry *entry = &slots[index].entry;

		if (!slots[index].used) {
			continue;
		}
		if (entry->status == KFSW_FBO_ENTRY_RUNNING) {
			/* Its command may have taken effect, so it is never released again. */
			entry->status = KFSW_FBO_ENTRY_FAILED;
			entry->command_status = KFSW_COMMAND_OUTCOME_UNKNOWN;
			entry->result = -EINTR;
			kfsw_log_error("FBO: entry %u was running at reset; not released again",
				       (unsigned int)index);
			kfsw_fbo_note(KFSW_FBO_EVENT_INTERRUPTED, KFSW_EVENT_ERROR,
				      (uint16_t)index);
			changed = true;
		} else if ((entry->status == KFSW_FBO_ENTRY_SCHEDULED) &&
			   (entry->kind == KFSW_FBO_TIME_RELATIVE)) {
			/* Older firmware saved these too. The deadline was on the
			 * monotonic clock the reset started again.
			 */
			entry->status = KFSW_FBO_ENTRY_DROPPED;
			entry->result = -EINTR;
			kfsw_log_warning("FBO: relative entry %u dropped at reset",
					 (unsigned int)index);
			kfsw_fbo_note(KFSW_FBO_EVENT_DROPPED, KFSW_EVENT_WARNING, (uint16_t)index);
			changed = true;
		}
	}
	return changed;
}

int kfsw_fbo_schedule_reload(void)
{
	int result;

	k_mutex_lock(&queue_lock, K_FOREVER);
	memset(slots, 0, sizeof(slots));
	result = load();
	if (result != 0) {
		kfsw_log_warning("FBO: the saved queue was ignored (%d)", result);
		kfsw_fbo_note(KFSW_FBO_EVENT_RECORD_IGNORED, KFSW_EVENT_WARNING, 0U);
	} else if (settle_after_reset()) {
		(void)save();
	}
	k_mutex_unlock(&queue_lock);
	return result;
}
#else
static int save(void)
{
	return 0;
}
#endif

/*
 * Only an absolute entry is ever released from a saved record, so only a
 * change to one is saved, before it takes effect. A relative entry lives in
 * RAM: it needs no storage, and one that repeats does not wear it.
 */
static int save_for(const struct slot *slot)
{
	return (slot->entry.kind == KFSW_FBO_TIME_ABSOLUTE) ? save() : 0;
}

static uint32_t latency_floor_s(void)
{
#if CONFIG_KFSW_COMMAND_CSP
	/* A release waits its turn behind a command in flight; a buffer shorter
	 * than that reply timeout would report an overdue that never happened.
	 */
	return DIV_ROUND_UP(kfsw_command_get_timeout_ms(), 1000U);
#else
	return 1U;
#endif
}

uint32_t kfsw_fbo_schedule_get_latency_s(void)
{
	return (uint32_t)atomic_get(&latency_s);
}

int kfsw_fbo_schedule_check_latency_s(uint32_t seconds)
{
	if ((seconds < latency_floor_s()) || (seconds > KFSW_FBO_SCHEDULE_LATENCY_MAX_S)) {
		return -ERANGE;
	}
	return 0;
}

int kfsw_fbo_schedule_set_latency_s(uint32_t seconds)
{
	int result = kfsw_fbo_schedule_check_latency_s(seconds);

	if (result != 0) {
		return result;
	}
	atomic_set(&latency_s, (atomic_val_t)seconds);
	return 0;
}

/* Zero is this node, and so is its own address: neither goes over a link. */
static bool is_this_node(uint16_t node)
{
#if CONFIG_KFSW_COMMAND_CSP
	struct kfsw_csp_info csp;

	if ((kfsw_csp_get_info(&csp) == 0) && (node == csp.address)) {
		return true;
	}
#endif
	return node == 0U;
}

int kfsw_fbo_schedule_add(enum kfsw_fbo_time_kind kind, int64_t when, uint16_t node,
			  const char *line, uint16_t *index)
{
	struct kfsw_command_arg args[KFSW_COMMAND_MAX_ARGS];
	struct kfsw_command_info info;
	char text[KFSW_FBO_SCHEDULE_LINE_MAX];
	size_t count = 0U;
	size_t free_slot;
	int64_t now_utc = 0;
	uint32_t hash;
	uint32_t added_hash;
	int outcome;

	if ((line == NULL) || (index == NULL) || (line[0] == '\0') ||
	    (memchr(line, '\0', sizeof(text)) == NULL)) {
		return -EINVAL;
	}
	if ((kind != KFSW_FBO_TIME_RELATIVE) && (kind != KFSW_FBO_TIME_ABSOLUTE)) {
		return -EINVAL;
	}
	if ((when <= 0) ||
	    ((kind == KFSW_FBO_TIME_RELATIVE) && (when > KFSW_FBO_SCHEDULE_DELAY_MAX_S))) {
		return -EINVAL;
	}
	strcpy(text, line);
	k_mutex_lock(&queue_lock, K_FOREVER);
	if (kind == KFSW_FBO_TIME_ABSOLUTE) {
		/* The gate: with nothing having set the clock this power cycle,
		 * an absolute entry has no time to be due against.
		 */
		if (kfsw_fbo_schedule_clock_seconds(&now_utc) != 0) {
			kfsw_log_warning("FBO: absolute entry refused, the clock is not set");
			outcome = -ENODATA;
			goto refused;
		}
		if ((now_utc - when) > (int64_t)kfsw_fbo_schedule_get_latency_s()) {
			outcome = -ETIME;
			goto refused;
		}
	}
#if CONFIG_KFSW_COMMAND_CSP
	if (node >= KFSW_CSP_BROADCAST_ADDRESS) {
		outcome = -EINVAL;
		goto refused;
	}
#else
	if (node != 0U) {
		k_mutex_unlock(&queue_lock);
		return -ENOTSUP;
	}
#endif

	outcome = build(text, add_text, &info, args, &count);
	/* A release here has no sender, so authority would refuse it when it came due. */
	if ((outcome == 0) && is_this_node(node) &&
	    ((info.flags & KFSW_COMMAND_FLAG_IRREVERSIBLE) != 0U)) {
		outcome = -EPERM;
	}
	if (outcome != 0) {
		goto refused;
	}
	hash = content_hash((uint8_t)kind, when, node, line);
	for (size_t slot = 0U; slot < ARRAY_SIZE(slots); slot++) {
		const struct kfsw_fbo_schedule_entry *entry = &slots[slot].entry;

		if (live(&slots[slot]) && (entry->content_hash == hash) &&
		    (entry->kind == (uint8_t)kind) && (entry->node == node) &&
		    ((kind == KFSW_FBO_TIME_RELATIVE) ? ((int64_t)entry->delay_s == when)
						      : (entry->due_utc == when)) &&
		    (strcmp(entry->line, line) == 0)) {
			*index = (uint16_t)slot;
			k_mutex_unlock(&queue_lock);
			return -EEXIST;
		}
	}
	free_slot = slot_for_add();
	if (free_slot == ARRAY_SIZE(slots)) {
		outcome = -ENOSPC;
		goto refused;
	}

	struct slot *target = &slots[free_slot];

	replaced = *target;
	memset(target, 0, sizeof(*target));
	strcpy(target->entry.line, line);
	target->entry.index = (uint16_t)free_slot;
	target->entry.node = node;
	target->entry.command_id = info.id;
	target->entry.kind = (uint8_t)kind;
	target->entry.status = KFSW_FBO_ENTRY_SCHEDULED;
	target->entry.content_hash = hash;
	if (kind == KFSW_FBO_TIME_RELATIVE) {
		target->entry.delay_s = (uint32_t)when;
		target->due_uptime_ms = (int64_t)kfsw_time_monotonic_ms() + (when * 1000);
	} else {
		target->entry.due_utc = when;
	}
	target->used = true;
	outcome = save_for(target);
	if ((kind == KFSW_FBO_TIME_RELATIVE) && replaced.used &&
	    (replaced.entry.kind == KFSW_FBO_TIME_ABSOLUTE)) {
		/* Best effort: only a finished result would come back. */
		(void)save();
	}
	if (outcome != 0) {
		*target = replaced;
		goto refused;
	}
	*index = (uint16_t)free_slot;
	added_hash = queue_hash();
	k_mutex_unlock(&queue_lock);

	k_sem_give(&wake);
	kfsw_log_info("FBO: entry %u scheduled, %.*s, queue 0x%08x", *index,
		      kfsw_command_log_length(line), line, added_hash);
	return 0;

refused:
	increment(&refusals);
	k_mutex_unlock(&queue_lock);
	return outcome;
}

int kfsw_fbo_schedule_cancel(uint16_t index)
{
	int outcome = 0;

	if (index >= ARRAY_SIZE(slots)) {
		return -ENOENT;
	}
	k_mutex_lock(&queue_lock, K_FOREVER);
	if (!slots[index].used) {
		outcome = -ENOENT;
	} else if (slots[index].entry.status != KFSW_FBO_ENTRY_SCHEDULED) {
		/* Never claim to have stopped something that already fired. */
		outcome = -EALREADY;
	} else {
		finish(&slots[index], KFSW_FBO_ENTRY_CANCELLED);
		outcome = save_for(&slots[index]);
		if (outcome != 0) {
			slots[index].entry.status = KFSW_FBO_ENTRY_SCHEDULED;
		}
	}
	k_mutex_unlock(&queue_lock);
	return outcome;
}

int kfsw_fbo_schedule_clear(void)
{
	bool dropping[ARRAY_SIZE(slots)] = {false};
	bool absolute = false;
	bool absolute_waiting = false;
	int dropped = 0;
	int outcome;

	k_mutex_lock(&queue_lock, K_FOREVER);
	for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
		/* A release in flight keeps its slot until it reports. */
		if (!slots[index].used || (slots[index].entry.status == KFSW_FBO_ENTRY_RUNNING)) {
			continue;
		}
		absolute |= slots[index].entry.kind == KFSW_FBO_TIME_ABSOLUTE;
		absolute_waiting |= (slots[index].entry.kind == KFSW_FBO_TIME_ABSOLUTE) &&
				    (slots[index].entry.status == KFSW_FBO_ENTRY_SCHEDULED);
		slots[index].used = false;
		dropping[index] = true;
		dropped++;
	}
	outcome = absolute ? save() : 0;
	if (!absolute_waiting) {
		outcome = 0;
	}
	for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
		if (!dropping[index]) {
			continue;
		}
		if (outcome != 0) {
			slots[index].used = true;
		} else {
			memset(&slots[index], 0, sizeof(slots[index]));
		}
	}
	k_mutex_unlock(&queue_lock);
	return (outcome != 0) ? outcome : dropped;
}

/* Seconds still to wait, 0 once due or once the entry is no longer waiting. */
static uint32_t remaining(const struct slot *slot, int64_t mono_ms, bool utc_ok, int64_t utc)
{
	int64_t left;

	if (slot->entry.status != KFSW_FBO_ENTRY_SCHEDULED) {
		return 0U;
	}
	if (slot->entry.kind == KFSW_FBO_TIME_RELATIVE) {
		left = DIV_ROUND_UP(slot->due_uptime_ms - mono_ms, 1000);
	} else if (utc_ok) {
		left = slot->entry.due_utc - utc;
	} else {
		return 0U;
	}
	if (left <= 0) {
		return 0U;
	}
	return (uint32_t)MIN(left, (int64_t)UINT32_MAX);
}

int kfsw_fbo_schedule_get_entry(uint16_t index, struct kfsw_fbo_schedule_entry *entry)
{
	int64_t utc = 0;
	bool utc_ok;

	if (entry == NULL) {
		return -EINVAL;
	}
	if (index >= ARRAY_SIZE(slots)) {
		return -ENOENT;
	}
	k_mutex_lock(&queue_lock, K_FOREVER);
	if (!slots[index].used) {
		k_mutex_unlock(&queue_lock);
		return -ENOENT;
	}
	*entry = slots[index].entry;
	utc_ok = kfsw_fbo_schedule_clock_seconds(&utc) == 0;
	entry->remaining_s =
		remaining(&slots[index], (int64_t)kfsw_time_monotonic_ms(), utc_ok, utc);
	k_mutex_unlock(&queue_lock);
	return 0;
}

int kfsw_fbo_schedule_get_status(struct kfsw_fbo_schedule_status *status)
{
	int64_t utc = 0;
	int64_t mono;
	bool have_relative = false;
	bool utc_ok;

	if (status == NULL) {
		return -EINVAL;
	}
	memset(status, 0, sizeof(*status));
	k_mutex_lock(&queue_lock, K_FOREVER);
	utc_ok = kfsw_fbo_schedule_clock_seconds(&utc) == 0;
	mono = (int64_t)kfsw_time_monotonic_ms();
	status->capacity = (uint16_t)ARRAY_SIZE(slots);
	status->latency_s = kfsw_fbo_schedule_get_latency_s();
	status->releases = releases;
	status->refusals = refusals;
	status->overdues = overdues;
	status->clock_steps = clock_steps;
	status->last_error = last_error;
	status->clock_set = utc_ok;
#if CONFIG_KFSW_FBO_SCHEDULE_PERSIST
	status->save_failures = save_failures;
#endif
	status->hash = queue_hash();
	for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
		const struct slot *slot = &slots[index];

		if (!slot->used) {
			continue;
		}
		status->entries++;
		switch (slot->entry.status) {
		case KFSW_FBO_ENTRY_SCHEDULED:
			status->scheduled++;
			if (slot->entry.kind == KFSW_FBO_TIME_ABSOLUTE) {
				if ((status->next_due_utc == 0) ||
				    (slot->entry.due_utc < status->next_due_utc)) {
					status->next_due_utc = slot->entry.due_utc;
				}
			} else {
				uint32_t left = remaining(slot, mono, utc_ok, utc);

				/* Zero also means due now while the release thread is busy. */
				if (!have_relative || (left < status->next_due_s)) {
					status->next_due_s = left;
					have_relative = true;
				}
			}
			break;
		case KFSW_FBO_ENTRY_RUNNING:
			status->running++;
			break;
		case KFSW_FBO_ENTRY_COMPLETED:
			status->completed++;
			break;
		case KFSW_FBO_ENTRY_FAILED:
			status->failed++;
			break;
		case KFSW_FBO_ENTRY_OVERDUE:
			status->overdue++;
			break;
		case KFSW_FBO_ENTRY_DROPPED:
			status->dropped++;
			break;
		default:
			status->cancelled++;
			break;
		}
	}
	k_mutex_unlock(&queue_lock);
	return 0;
}

/* Run one entry's command. The queue lock is not held: a handler may block. */
static int invoke(const struct kfsw_fbo_schedule_entry *entry, struct kfsw_command_result *result,
		  struct kfsw_command_window *window)
{
	struct kfsw_command_arg args[KFSW_COMMAND_MAX_ARGS];
	struct kfsw_command_info info;
	char text[KFSW_FBO_SCHEDULE_LINE_MAX];
	size_t count = 0U;
	int outcome;

	strcpy(text, entry->line);
	outcome = build(text, release_text, &info, args, &count);
	if (outcome != 0) {
		return outcome;
	}
	if (entry->node == 0U) {
		return kfsw_command_invoke_window(info.name, args, count, result, window);
	}
#if CONFIG_KFSW_COMMAND_CSP
	return kfsw_command_invoke_remote_window(entry->node, info.name, args, count,
						 IS_ENABLED(CONFIG_KFSW_COMMAND_RETRY), result,
						 window);
#else
	return -ENOTSUP;
#endif
}

/* Compare relative and UTC deadlines in milliseconds, including ties within one second. */
static bool due_now(const struct slot *slot, int64_t mono_ms, bool utc_ok, int64_t utc,
		    int64_t *lateness_ms)
{
	if (slot->entry.kind == KFSW_FBO_TIME_RELATIVE) {
		if (mono_ms < slot->due_uptime_ms) {
			return false;
		}
		*lateness_ms = mono_ms - slot->due_uptime_ms;
		return true;
	}
	if (!utc_ok || (utc < slot->entry.due_utc)) {
		return false;
	}
	uint64_t elapsed_s = (uint64_t)utc - (uint64_t)slot->entry.due_utc;

	*lateness_ms = (int64_t)MIN(elapsed_s, (uint64_t)(INT64_MAX / MSEC_PER_SEC)) * MSEC_PER_SEC;
	return true;
}

struct release_window {
	struct kfsw_command_window command;
	const struct slot *selected;
	int64_t utc;
	int64_t lateness_ms;
	bool due;
	bool stopped;
};

/* Use the reserved copy, never the queue lock, during command admission.
 * A late retry must not change the release time or undo an earlier send.
 */
static int32_t release_budget_ms(struct kfsw_command_window *command, bool execution_sent)
{
	struct release_window *window = CONTAINER_OF(command, struct release_window, command);
	const struct slot *slot = window->selected;
	int64_t utc = 0;
	int64_t lateness = 0;
	bool utc_ok = kfsw_fbo_schedule_clock_seconds(&utc) == 0;
	int64_t mono = (int64_t)kfsw_time_monotonic_ms();
	bool due = due_now(slot, mono, utc_ok, utc, &lateness);
	int64_t latency_ms = (int64_t)kfsw_fbo_schedule_get_latency_s() * MSEC_PER_SEC;
	bool stopped = !due || (lateness > latency_ms);

	if (!execution_sent) {
		window->utc = utc_ok ? utc : 0;
		window->lateness_ms = lateness;
		window->due = due;
		window->stopped = stopped;
	}
	if (stopped) {
		return -ETIME;
	}
	/* At the UTC limit only immediate entry is possible. */
	return (int32_t)(latency_ms - lateness);
}

static void mark_overdue(struct slot *slot, int64_t lateness)
{
	finish(slot, KFSW_FBO_ENTRY_OVERDUE);
	slot->entry.released_utc = 0;
	slot->entry.command_status = KFSW_COMMAND_UNAVAILABLE;
	slot->entry.result = -ETIME;
	increment(&overdues);
	kfsw_log_warning("FBO: entry %u is %lld ms late and will not run",
			 (unsigned int)slot->entry.index, (long long)lateness);
	kfsw_fbo_note(KFSW_FBO_EVENT_OVERDUE, KFSW_EVENT_ERROR, slot->entry.index);
}

/* A failed deferral leaves RUNNING on disk. A reset then reports the interrupted
 * release without ever repeating it. Keep the entry failed in RAM as well.
 */
static bool save_release(struct slot *slot, enum kfsw_fbo_entry_status status, int64_t utc)
{
	slot->entry.status = status;
	slot->entry.released_utc = utc;
	int outcome = save_for(slot);

	if (outcome != 0) {
		finish(slot, KFSW_FBO_ENTRY_FAILED);
		slot->entry.released_utc = 0;
		slot->entry.command_status = KFSW_COMMAND_UNAVAILABLE;
		slot->entry.result = outcome;
		last_error = outcome;
		kfsw_log_error("FBO: entry %u not released, state not saved (%d)",
			       (unsigned int)slot->entry.index, outcome);
		return false;
	}
	return true;
}

static void release(const struct slot *selected)
{
	const struct kfsw_fbo_schedule_entry *entry = &selected->entry;
	struct release_window window = {
		.command.remaining_ms = release_budget_ms,
		.selected = selected,
	};
	/* What is recorded when the command cannot even be sent. */
	struct kfsw_command_result result = {.status = KFSW_COMMAND_UNAVAILABLE};
	size_t index = entry->index;
	bool failed;
	int outcome;

	/* Saving RUNNING or yielding at unlock can outlast the latency buffer.
	 * Only this thread can finish or reschedule the reserved slot.
	 */
	outcome = release_budget_ms(&window.command, false);
	if (outcome >= 0) {
		/* Recorded first, so a command that never returns leaves a trace.
		 * If the window closes during admission, no command ran: an overdue
		 * event follows, or the entry waits and is released again.
		 */
		kfsw_fbo_note(KFSW_FBO_EVENT_RELEASED, KFSW_EVENT_INFO, (uint16_t)index);
		outcome = invoke(entry, &result, &window.command);
	}
	/* A handler can itself return -ETIME. Only a pre-dispatch check can
	 * prove that no command ran and that deferring is safe.
	 */
	if (window.stopped) {
		k_mutex_lock(&queue_lock, K_FOREVER);
		if (window.due) {
			mark_overdue(&slots[index], window.lateness_ms);
			(void)save_for(&slots[index]);
		} else {
			/* No command ran. Wait again if UTC was lost or stepped back. */
			(void)save_release(&slots[index], KFSW_FBO_ENTRY_SCHEDULED, 0);
		}
		k_mutex_unlock(&queue_lock);
		return;
	}

	k_mutex_lock(&queue_lock, K_FOREVER);
	slots[index].entry.released_utc = window.utc;
	slots[index].entry.result = outcome;
	slots[index].entry.command_status = (uint8_t)result.status;
	/* ACCEPTED is how reboot and golden_enter report success: the effect
	 * was scheduled (B041). Marking it failed would invite a second add and
	 * a second reboot. Outcome-unknown and every error stay FAILED, and a
	 * failed entry is never released again by the scheduler itself. */
	failed = (outcome != 0) ||
		 ((result.status != KFSW_COMMAND_OK) && (result.status != KFSW_COMMAND_ACCEPTED));
	if (failed) {
		finish(&slots[index], KFSW_FBO_ENTRY_FAILED);
		last_error = outcome;
	} else {
		finish(&slots[index], KFSW_FBO_ENTRY_COMPLETED);
	}
	/* Best effort: if this is lost, a reset reports the entry as cut short. */
	(void)save_for(&slots[index]);
	k_mutex_unlock(&queue_lock);
	if (failed) {
		kfsw_log_error("FBO: entry %u released %.*s and failed (%d)", (unsigned int)index,
			       kfsw_command_log_length(entry->line), entry->line, outcome);
	} else {
		kfsw_log_info("FBO: entry %u released %.*s", (unsigned int)index,
			      kfsw_command_log_length(entry->line), entry->line);
	}
}

/*
 * A step is the wall clock disagreeing with the monotonic clock. It is counted
 * and reported; it changes no entry's status by itself, and relative entries
 * cannot be affected by one at all.
 */
static void check_step(bool utc_ok, int64_t utc, int64_t mono)
{
	static int64_t last_utc;
	static int64_t last_mono;
	static bool have_last;
	int64_t drift;

	if (!utc_ok) {
		have_last = false;
		return;
	}
	if (have_last) {
		drift = ((utc - last_utc) * 1000) - (mono - last_mono);
		if ((drift > CONFIG_KFSW_FBO_SCHEDULE_STEP_MS) ||
		    (drift < -CONFIG_KFSW_FBO_SCHEDULE_STEP_MS)) {
			increment(&clock_steps);
			kfsw_log_warning("FBO: wall clock stepped %lld ms", (long long)drift);
			kfsw_fbo_note(KFSW_FBO_EVENT_CLOCK_STEP, KFSW_EVENT_WARNING,
				      (uint16_t)clock_steps);
		}
	}
	last_utc = utc;
	last_mono = mono;
	have_last = true;
}

static void sweep(void)
{
	unsigned int released = 0U;
#if CONFIG_KFSW_COMMAND_CSP
	struct kfsw_csp_info csp = {0};

	/* Sample once per sweep, outside the queue lock. Startup can still be
	 * opening interfaces when the command registry becomes available.
	 */
	(void)kfsw_csp_get_info(&csp);
#endif

	while (released < CONFIG_KFSW_FBO_SCHEDULE_BURST) {
		size_t candidate = ARRAY_SIZE(slots);
		int64_t earliest = 0;
		int64_t utc = 0;
		int64_t mono;
		uint32_t latency;
		bool utc_ok;
		bool marked = false;

		/* A queue save or the preceding handler can outlast the latency buffer. */
		k_mutex_lock(&queue_lock, K_FOREVER);
		utc_ok = kfsw_fbo_schedule_clock_seconds(&utc) == 0;
		mono = (int64_t)kfsw_time_monotonic_ms();
		check_step(utc_ok, utc, mono);
		/* Expiry still applies if startup cannot publish the registry. */
		bool commands_ready = kfsw_command_is_initialized();

		latency = kfsw_fbo_schedule_get_latency_s();
		for (size_t index = 0U; index < ARRAY_SIZE(slots); index++) {
			struct slot *slot = &slots[index];
			int64_t lateness = 0;

			if (!slot->used || (slot->entry.status != KFSW_FBO_ENTRY_SCHEDULED)) {
				continue;
			}
			if (!due_now(slot, mono, utc_ok, utc, &lateness)) {
				continue;
			}
			if (lateness > (int64_t)latency * MSEC_PER_SEC) {
				mark_overdue(slot, lateness);
				marked |= slot->entry.kind == KFSW_FBO_TIME_ABSOLUTE;
				continue;
			}
			if (!commands_ready) {
				continue;
			}
#if CONFIG_KFSW_COMMAND_CSP
			/* Leave remote entries scheduled until routing starts. Local
			 * commands, including our own CSP address, can run already.
			 */
			if ((slot->entry.node != 0U) && (slot->entry.node != csp.address) &&
			    (!csp.initialized || !csp.router_running)) {
				continue;
			}
#endif
			/* Earliest due first, so release order follows time order. */
			if ((candidate == ARRAY_SIZE(slots)) || (lateness > earliest)) {
				candidate = index;
				earliest = lateness;
			}
		}
		/* The RUNNING record of an absolute entry saves the overdue marks too. */
		if (marked && ((candidate == ARRAY_SIZE(slots)) ||
			       (slots[candidate].entry.kind == KFSW_FBO_TIME_RELATIVE))) {
			(void)save();
		}
		if (candidate == ARRAY_SIZE(slots)) {
			k_mutex_unlock(&queue_lock);
			return;
		}
		increment(&releases);
		bool saved =
			save_release(&slots[candidate], KFSW_FBO_ENTRY_RUNNING, utc_ok ? utc : 0);
		struct slot selected = slots[candidate];

		k_mutex_unlock(&queue_lock);
		if (saved) {
			release(&selected);
		}
		released++;
	}
}

static void schedule_thread(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		(void)k_sem_take(&wake, K_MSEC(CONFIG_KFSW_FBO_SCHEDULE_TICK_MS));
		sweep();
	}
}

BUILD_ASSERT(CONFIG_KFSW_FBO_SCHEDULE_PRIORITY <= K_LOWEST_APPLICATION_THREAD_PRIO,
	     "KFSW_FBO_SCHEDULE_PRIORITY must be an application priority");
K_THREAD_DEFINE(kfsw_fbo_schedule_thread, CONFIG_KFSW_FBO_SCHEDULE_STACK_SIZE, schedule_thread,
		NULL, NULL, NULL, CONFIG_KFSW_FBO_SCHEDULE_PRIORITY, 0, SYS_FOREVER_MS);

void kfsw_fbo_schedule_init(void)
{
#if CONFIG_KFSW_FBO_SCHEDULE_PERSIST
	if (kfsw_storage_is_ready()) {
		(void)kfsw_fbo_schedule_reload();
	}
#endif
	k_thread_start(kfsw_fbo_schedule_thread);
}
