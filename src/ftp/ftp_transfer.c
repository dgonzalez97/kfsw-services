#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#if CONFIG_KFSW_FWU_STANDARD
#include <kfsw/services/fwu.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_FTP
#include <kfsw/services/log.h>
#endif

#include "ftp_link.h"

/*
 * The send and receive loops, shared by the client and the server.
 */

static int write_all(struct fs_file_t *file, const uint8_t *data, size_t size)
{
	size_t offset = 0U;

	while (offset < size) {
		ssize_t written = fs_write(file, &data[offset], size - offset);

		if (written < 0) {
			return (int)written;
		}
		if (written == 0) {
			return -EIO;
		}
		offset += (size_t)written;
	}
	return 0;
}

/*
 * Check transfer ID, offset, size and CRC before advancing the write.
 */
static bool data_message_is_valid(const struct kfsw_ftp_transfer *transfer,
				  const struct kfsw_ftp_message *message)
{
	return (message->opcode == transfer->data_opcode) &&
	       (message->request_id == transfer->request_id) && (message->status == 0U) &&
	       (message->flags == 0U) && (message->path_size == 0U) && (message->data_size != 0U) &&
	       (message->offset == transfer->offset) &&
	       (message->total_size == transfer->total_size) &&
	       (message->crc32 == transfer->crc32) &&
	       (message->data_size <= transfer->total_size - transfer->offset);
}

int kfsw_ftp_transfer_open_source(struct kfsw_ftp_transfer *transfer, const char *source_path)
{
	int result;

	if ((transfer == NULL) || (source_path == NULL)) {
		return -EINVAL;
	}
	fs_file_t_init(&transfer->file);
	result = fs_open(&transfer->file, source_path, FS_O_READ);
	if ((result != 0) || ((transfer->offset == 0U) && (transfer->source_offset == 0U))) {
		return result;
	}

	/* Continuing a transfer: skip what the far side already holds. */
	result =
		fs_seek(&transfer->file,
			(off_t)((uint64_t)transfer->source_offset + transfer->offset), FS_SEEK_SET);
	if (result != 0) {
		(void)fs_close(&transfer->file);
	}
	return result;
}

int kfsw_ftp_transfer_send(struct kfsw_ftp_transfer *transfer)
{
	int close_result;
	int result = 0;

	if ((transfer == NULL) || (transfer->workspace == NULL)) {
		return -EINVAL;
	}
	kfsw_ftp_status_progress(transfer->server, transfer->offset, transfer->total_size);
	while ((result == 0) && (transfer->offset < transfer->total_size)) {
		/* The runtime chunk size can only be smaller than the buffer. */
		ssize_t bytes_read = fs_read(&transfer->file, transfer->workspace->chunk,
					     MIN(transfer->total_size - transfer->offset,
						 MIN((size_t)kfsw_ftp_get_chunk_size(),
						     sizeof(transfer->workspace->chunk))));
		struct kfsw_ftp_message data_message = {
			.opcode = transfer->data_opcode,
			.request_id = transfer->request_id,
			.offset = transfer->offset,
			.total_size = transfer->total_size,
			.crc32 = transfer->crc32,
			.data = transfer->workspace->chunk,
		};

		if (bytes_read <= 0) {
			result = (bytes_read < 0) ? (int)bytes_read : -EIO;
			break;
		}
		data_message.data_size = (uint16_t)bytes_read;
		if (transfer->gap_ms != 0U) {
			k_sleep(K_MSEC(transfer->gap_ms));
		}
		result = kfsw_ftp_link_send(transfer->link, &data_message);
		transfer->offset += (result == 0) ? (uint32_t)bytes_read : 0U;
		kfsw_ftp_status_progress(transfer->server, transfer->offset, transfer->total_size);
	}
	close_result = fs_close(&transfer->file);
	return (result != 0) ? result : close_result;
}

int kfsw_ftp_transfer_open_sink(struct kfsw_ftp_transfer *transfer, const char *temporary_path)
{
	int result;

	if ((transfer == NULL) || (temporary_path == NULL)) {
		return -EINVAL;
	}
	if (transfer->offset == 0U) {
		(void)fs_unlink(temporary_path);
		fs_file_t_init(&transfer->file);
		return fs_open(&transfer->file, temporary_path,
			       FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
	}

	/* Continuing a partial: keep what is there and write past it. */
	fs_file_t_init(&transfer->file);
	result = fs_open(&transfer->file, temporary_path, FS_O_WRITE);
	if (result != 0) {
		return result;
	}
	result = fs_seek(&transfer->file, (off_t)transfer->offset, FS_SEEK_SET);
	if (result != 0) {
		(void)fs_close(&transfer->file);
	}
	return result;
}

#if CONFIG_KFSW_FWU_STANDARD
/* The single FTP server keeps failed cleanup alive after its connection ends. */
static struct kfsw_fwu_handle pending_firmware_cleanup;

static int abort_firmware(const struct kfsw_fwu_handle *handle, struct kfsw_fwu_status *status)
{
	int result = kfsw_fwu_session_abort(handle, status);

	if (result == 0 || result == -ESTALE || result == -EACCES) {
		if (pending_firmware_cleanup.generation == handle->generation) {
			pending_firmware_cleanup.generation = 0U;
		}
	} else {
		pending_firmware_cleanup = *handle;
	}
	return result;
}

static int retry_firmware_cleanup(uint16_t peer)
{
	struct kfsw_fwu_status status;
	const struct kfsw_fwu_handle handle = pending_firmware_cleanup;
	int result;

	if (handle.generation == 0U || handle.owner.peer != peer) {
		return 0;
	}
	result = abort_firmware(&handle, &status);
	return result == -ESTALE || result == -EACCES ? 0 : result;
}

bool kfsw_ftp_path_is_firmware(const uint8_t *path, uint16_t path_size)
{
	static const char reserved[] = CONFIG_KFSW_FTP_FIRMWARE_PATH;
	const size_t reserved_size = sizeof(reserved) - 1U;

	/* The path on the wire is not terminated, so compare it by length. */
	if ((path == NULL) || (path_size == 0U)) {
		return false;
	}

	/* A leading separator is how the same path is often written, and the
	 * transfer root makes both mean the same file. */
	if (path[0] == (uint8_t)'/') {
		path++;
		path_size--;
	}

	if (path_size != reserved_size) {
		return false;
	}

	return memcmp(path, reserved, reserved_size) == 0;
}

static int check_firmware_pin(const struct kfsw_ftp_transfer *transfer)
{
	return kfsw_authority_check_pin(KFSW_AUTHORITY_ACTIVATION, 0U, &transfer->link->source,
					transfer->pin, KFSW_AUTHORITY_PIN_SIZE);
}

int kfsw_ftp_transfer_open_firmware_sink(struct kfsw_ftp_transfer *transfer)
{
	struct kfsw_fwu_status status;
	struct kfsw_fwu_handle acquired = {0};
	struct kfsw_fwu_image image = {0};
	struct kfsw_fwu_owner owner = {.kind = KFSW_FWU_OWNER_FTP};
	int result;

	if (transfer == NULL) {
		return -EINVAL;
	}

	if (transfer->link == NULL) {
		return -EINVAL;
	}
	result = check_firmware_pin(transfer);
	if (result != 0) {
		return result;
	}
	owner.peer = transfer->link->peer;
	result = retry_firmware_cleanup(owner.peer);
	if (result != 0) {
		return result;
	}
	image.size = transfer->total_size;
	image.crc32 = transfer->crc32;
	result = kfsw_fwu_session_begin(&owner, &image, 0U, &acquired, &status);
	if (result != 0) {
		if (acquired.generation != 0U) {
			int cleanup = abort_firmware(&acquired, &status);

			if (cleanup != 0) {
				kfsw_log_error("Firmware upload cleanup failed (%d)", cleanup);
			}
		}
		return result;
	}

	transfer->firmware_handle = acquired;
	transfer->firmware = true;
	return 0;
}
#endif /* CONFIG_KFSW_FWU_STANDARD */

int kfsw_ftp_transfer_receive(struct kfsw_ftp_transfer *transfer)
{
	int result = 0;

	if (transfer == NULL) {
		return -EINVAL;
	}
	kfsw_ftp_status_progress(transfer->server, transfer->offset, transfer->total_size);
	while ((result == 0) && (transfer->offset < transfer->total_size)) {
		struct kfsw_ftp_link_frame frame;

		result = kfsw_ftp_link_receive(transfer->link, &frame);
		if (result != 0) {
			break;
		}
		if (!data_message_is_valid(transfer, &frame.message)) {
			result = -EBADMSG;
#if CONFIG_KFSW_FWU_STANDARD
		} else if (transfer->firmware) {
			struct kfsw_fwu_status status;

			result = kfsw_fwu_session_write(&transfer->firmware_handle,
							transfer->offset, frame.message.data,
							frame.message.data_size, &status);
#endif
		} else {
			result = write_all(&transfer->file, frame.message.data,
					   frame.message.data_size);
		}
		if (result == 0) {
			transfer->actual_crc32 =
				crc32_ieee_update(transfer->actual_crc32, frame.message.data,
						  frame.message.data_size);
			transfer->offset += frame.message.data_size;
			kfsw_ftp_status_progress(transfer->server, transfer->offset,
						 transfer->total_size);
		}
		kfsw_ftp_link_release(&frame);
	}
	return result;
}

int kfsw_ftp_transfer_finish(struct kfsw_ftp_transfer *transfer, const char *target_path,
			     const char *temporary_path, int result)
{
	int close_result;
	int sync_result;

	if ((transfer == NULL) || (target_path == NULL) || (temporary_path == NULL)) {
		return -EINVAL;
	}

#if CONFIG_KFSW_FWU_STANDARD
	if (transfer->firmware) {
		struct kfsw_fwu_status status;

		/* No file was opened; the update service handles a rejected image. */
		if (result == 0) {
			result = check_firmware_pin(transfer);
			if (result == 0) {
				result = kfsw_fwu_session_verify(&transfer->firmware_handle,
								 &status);
			}
			if (result == 0) {
				result = kfsw_fwu_session_activate(&transfer->firmware_handle,
								   &status);
			}
		}
		if (result != 0) {
			int cleanup = abort_firmware(&transfer->firmware_handle, &status);

			if (cleanup != 0) {
				kfsw_log_error("Firmware upload cleanup failed (%d)", cleanup);
			}
		}
		return result;
	}
#endif

	/* Synced even after a failure, so an interrupted upload leaves on disk
	 * exactly what the next attempt can continue from.
	 */
	sync_result = fs_sync(&transfer->file);
	if (result == 0) {
		result = sync_result;
	}
	close_result = fs_close(&transfer->file);
	if (result == 0) {
		result = close_result;
	}
	if (result == 0) {
		/* Removes the partial itself when the content does not match. */
		result = kfsw_ftp_commit_temporary(target_path, temporary_path, transfer->offset,
						   transfer->actual_crc32, transfer->total_size,
						   transfer->crc32);
	}
	return result;
}
