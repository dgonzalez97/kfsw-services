#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>

#include <kfsw/platform/time.h>
#include <kfsw/services/ftp.h>

#include "ftp_internal.h"

/*
 * Counters and settings that can be changed from the ground.
 */

static atomic_t ftp_transfers;
static atomic_t ftp_failures;
static atomic_t ftp_bytes;

static uint32_t ftp_timeout_ms = CONFIG_KFSW_FTP_TIMEOUT_MS;
static uint16_t ftp_chunk_size = KFSW_FTP_CHUNK_SIZE;

void kfsw_ftp_count_transfer(uint32_t bytes, bool failed)
{
	if (failed) {
		(void)atomic_inc(&ftp_failures);
		return;
	}
	(void)atomic_inc(&ftp_transfers);
	(void)atomic_add(&ftp_bytes, (atomic_val_t)bytes);
}

int kfsw_ftp_get_stats(struct kfsw_ftp_stats *stats)
{
	if (stats == NULL) {
		return -EINVAL;
	}

	stats->transfers = (uint32_t)atomic_get(&ftp_transfers);
	stats->failures = (uint32_t)atomic_get(&ftp_failures);
	stats->bytes = (uint32_t)atomic_get(&ftp_bytes);
	stats->busy = kfsw_ftp_server_is_busy();
	return 0;
}

uint32_t kfsw_ftp_get_timeout_ms(void)
{
	return ftp_timeout_ms;
}

int kfsw_ftp_check_timeout_ms(uint32_t timeout_ms)
{
	/* Same range as Kconfig. Checked separately because a change callback
	 * can't refuse a value.
	 */
	if ((timeout_ms < KFSW_FTP_TIMEOUT_MIN_MS) || (timeout_ms > KFSW_FTP_TIMEOUT_MAX_MS)) {
		return -ERANGE;
	}
	return 0;
}

int kfsw_ftp_set_timeout_ms(uint32_t timeout_ms)
{
	int result = kfsw_ftp_check_timeout_ms(timeout_ms);

	if (result != 0) {
		return result;
	}
	ftp_timeout_ms = timeout_ms;
	return 0;
}

uint16_t kfsw_ftp_get_chunk_size(void)
{
	return ftp_chunk_size;
}

int kfsw_ftp_check_chunk_size(uint16_t chunk_size)
{
	/* The buffer is sized at build time, so a larger chunk is refused here. */
	if ((chunk_size == 0U) || (chunk_size > KFSW_FTP_CHUNK_SIZE)) {
		return -ERANGE;
	}
	return 0;
}

int kfsw_ftp_set_chunk_size(uint16_t chunk_size)
{
	int result = kfsw_ftp_check_chunk_size(chunk_size);

	if (result != 0) {
		return result;
	}
	ftp_chunk_size = chunk_size;
	return 0;
}

/* Two small snapshots; queries never take the client workspace mutex. */
static struct k_spinlock status_lock;
static struct {
	struct kfsw_ftp_status value;
	uint32_t started_ms;
	uint32_t initial_bytes;
	bool progressed;
} status_slots[2];

void kfsw_ftp_status_begin(bool server, uint32_t request_id)
{
	k_spinlock_key_t key = k_spin_lock(&status_lock);
	memset(&status_slots[server], 0, sizeof(status_slots[server]));
	status_slots[server].value.request_id = request_id;
	status_slots[server].value.active = true;
	status_slots[server].started_ms = (uint32_t)kfsw_time_monotonic_ms();
	k_spin_unlock(&status_lock, key);
}

void kfsw_ftp_status_progress(bool server, uint32_t done, uint32_t total)
{
	k_spinlock_key_t key = k_spin_lock(&status_lock);
	if (!status_slots[server].progressed) {
		status_slots[server].initial_bytes = done;
		status_slots[server].progressed = true;
	}
	status_slots[server].value.bytes_done = done;
	status_slots[server].value.bytes_total = total;
	k_spin_unlock(&status_lock, key);
}

static void update_rate(bool server)
{
	uint32_t elapsed = (uint32_t)kfsw_time_monotonic_ms() - status_slots[server].started_ms;
	uint32_t moved = status_slots[server].value.bytes_done - status_slots[server].initial_bytes;
	status_slots[server].value.rate_Bps =
		elapsed == 0 ? 0 : (uint32_t)(((uint64_t)moved * 1000U) / elapsed);
}

void kfsw_ftp_status_end(bool server, int error)
{
	k_spinlock_key_t key = k_spin_lock(&status_lock);
	update_rate(server);
	status_slots[server].value.last_error = error;
	status_slots[server].value.active = false;
	k_spin_unlock(&status_lock, key);
}

int kfsw_ftp_status_local(bool server, struct kfsw_ftp_status *status)
{
	if (status == NULL) {
		return -EINVAL;
	}
	k_spinlock_key_t key = k_spin_lock(&status_lock);
	if (status_slots[server].value.active) {
		update_rate(server);
	}
	*status = status_slots[server].value;
	k_spin_unlock(&status_lock, key);
	return 0;
}

int kfsw_ftp_options_check(const struct kfsw_ftp_options *options, bool upload)
{
	if (options == NULL) {
		return 0;
	}
	if (options->gap_ms > CONFIG_KFSW_FTP_MAX_GAP_MS ||
	    (options->range && (upload || options->length > CONFIG_KFSW_FTP_MAX_RANGE_BYTES ||
				options->offset > UINT32_MAX - options->length)) ||
	    (!options->range && (options->offset != 0U || options->length != 0U))) {
		return -EINVAL;
	}
	return 0;
}

#if CONFIG_KFSW_FTP_PROTECTED_READ
static struct k_spinlock grant_lock;
static uint16_t grant_node;
static uint64_t grant_until;

void kfsw_ftp_unlock(uint16_t node)
{
	uint64_t until = kfsw_time_monotonic_ms() + 300000U;
	k_spinlock_key_t key = k_spin_lock(&grant_lock);
	grant_node = node;
	grant_until = until;
	k_spin_unlock(&grant_lock, key);
}

bool kfsw_ftp_read_allowed(uint16_t node, const char *path)
{
	const char *procedures = KFSW_FTP_STORAGE_ROOT "/procedures";
	/* Rules can be loaded by name, including files other than the boot default. */
	const char *limits = KFSW_FTP_STORAGE_ROOT "/limits";
	size_t length = strlen(procedures);
	bool protected =
		strncmp(path, "/kfsw/boot/firmware_", sizeof("/kfsw/boot/firmware_") - 1U) == 0 ||
		(strncmp(path, procedures, length) == 0 &&
		 (path[length] == '/' || path[length] == '.' || path[length] == '\0'));
	length = strlen(limits);
	protected |= strncmp(path, limits, length) == 0 &&
		     (path[length] == '/' || path[length] == '\0' || path[length] == '.');
	if (!protected) {
		return true;
	}
	uint64_t now = kfsw_time_monotonic_ms();
	k_spinlock_key_t key = k_spin_lock(&grant_lock);
	bool allowed = node == grant_node && now < grant_until;
	k_spin_unlock(&grant_lock, key);
	return allowed;
}
#endif
