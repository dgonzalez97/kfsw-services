#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include <kfsw/platform/storage.h>
#include <kfsw/services/ftp.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_FTP
#include <kfsw/services/log.h>

#include "ftp_link.h"

#define KFSW_FTP_SERVER_POLL_MS 100U

static bool initialized;
static bool threads_started;
static struct kfsw_ftp_listener server_listener;
static atomic_t server_started;
static atomic_t server_busy;
static struct kfsw_ftp_workspace server_workspace;

K_MSGQ_DEFINE(kfsw_ftp_connection_queue, sizeof(struct kfsw_ftp_link), 1, sizeof(void *));

static uint8_t response_opcode(uint8_t request_opcode)
{
	switch (request_opcode) {
	case KFSW_FTP_OP_MKDIR_REQUEST:
		return KFSW_FTP_OP_MKDIR_RESPONSE;
	case KFSW_FTP_OP_REMOVE_REQUEST:
		return KFSW_FTP_OP_REMOVE_RESPONSE;
	case KFSW_FTP_OP_LIST_REQUEST:
		return KFSW_FTP_OP_LIST_END;
	case KFSW_FTP_OP_STAT_REQUEST:
		return KFSW_FTP_OP_STAT_RESPONSE;
	case KFSW_FTP_OP_PUT_EXT_REQUEST:
	case KFSW_FTP_OP_PUT_REQUEST:
		return KFSW_FTP_OP_PUT_RESULT;
	case KFSW_FTP_OP_GET_REQUEST:
		return KFSW_FTP_OP_GET_RESULT;
	default:
		return KFSW_FTP_OP_GET_RESULT;
	}
}

static uint8_t wire_status(int result)
{
	return (result == -EBADMSG) ? KFSW_FTP_STATUS_INVALID_REQUEST
				    : kfsw_ftp_errno_to_wire_status(result);
}

static int send_status(struct kfsw_ftp_link *link, uint8_t opcode, uint32_t request_id,
		       uint8_t status, uint32_t total_size, uint32_t crc32)
{
	const struct kfsw_ftp_message response = {
		.opcode = opcode,
		.status = status,
		.request_id = request_id,
		.total_size = total_size,
		.crc32 = crc32,
	};

	return kfsw_ftp_link_send(link, &response);
}

/*
 * PUT_READY and GET_INFO differ from a plain status by carrying where the
 * transfer starts: what the receiving side already holds, as agreed by the
 * side that holds it.
 */
static int send_ready(struct kfsw_ftp_link *link, uint8_t opcode, uint32_t request_id,
		      uint32_t offset, uint32_t total_size, uint32_t crc32)
{
	const struct kfsw_ftp_message response = {
		.opcode = opcode,
		.status = KFSW_FTP_STATUS_OK,
		.request_id = request_id,
		.offset = offset,
		.total_size = total_size,
		.crc32 = crc32,
	};

	return kfsw_ftp_link_send(link, &response);
}

/** A path-only request carries a path and leaves every payload field zero. */
static bool path_request_is_valid(const struct kfsw_ftp_message *request)
{
	return (request->data_size == 0U) && (request->status == 0U) && (request->flags == 0U) &&
	       (request->offset == 0U) && (request->total_size == 0U) && (request->crc32 == 0U);
}

static int copy_request_path(const struct kfsw_ftp_message *request, char *virtual_path,
			     size_t virtual_path_size)
{
	if (!path_request_is_valid(request)) {
		return -EBADMSG;
	}
	return kfsw_ftp_copy_message_path(request, virtual_path, virtual_path_size);
}

static int resolve_message_path(const struct kfsw_ftp_message *request, bool allow_root)
{
	char virtual_path[KFSW_FTP_MAX_PATH_SIZE + 1U];
	int result;

	result = kfsw_ftp_copy_message_path(request, virtual_path, sizeof(virtual_path));
	if (result != 0) {
		return result;
	}
	return kfsw_ftp_resolve_path(virtual_path, allow_root, server_workspace.path,
				     sizeof(server_workspace.path));
}

static int serve_mkdir(struct kfsw_ftp_link *link, const struct kfsw_ftp_message *request)
{
	char virtual_path[KFSW_FTP_MAX_PATH_SIZE + 1U];
	int result = copy_request_path(request, virtual_path, sizeof(virtual_path));

	if (result == 0) {
		result = kfsw_ftp_local_mkdir(virtual_path, &server_workspace);
	}
	return send_status(link, KFSW_FTP_OP_MKDIR_RESPONSE, request->request_id,
			   wire_status(result), 0U, 0U);
}

static int serve_remove(struct kfsw_ftp_link *link, const struct kfsw_ftp_message *request)
{
	char virtual_path[KFSW_FTP_MAX_PATH_SIZE + 1U];
	int result = copy_request_path(request, virtual_path, sizeof(virtual_path));

	if (result == 0) {
		result = kfsw_ftp_local_remove(virtual_path, &server_workspace);
	}
	return send_status(link, KFSW_FTP_OP_REMOVE_RESPONSE, request->request_id,
			   wire_status(result), 0U, 0U);
}

static int serve_stat(struct kfsw_ftp_link *link, const struct kfsw_ftp_message *request)
{
	char virtual_path[KFSW_FTP_MAX_PATH_SIZE + 1U];
	struct kfsw_ftp_stat info = {0};
	int result = copy_request_path(request, virtual_path, sizeof(virtual_path));

	if (result == 0) {
#if CONFIG_KFSW_FTP_PROTECTED_READ
		result = kfsw_ftp_resolve_path(virtual_path, true, server_workspace.path,
					       sizeof(server_workspace.path));
		if (result == 0 && !kfsw_ftp_read_allowed(link->peer, server_workspace.path)) {
			result = -EACCES;
		}
		if (result == 0)
#endif
		{
			result = kfsw_ftp_local_stat(virtual_path, &server_workspace, &info);
		}
	}

#if CONFIG_KFSW_FTP_PROTECTED_READ
	if (result == 0 && !kfsw_ftp_read_allowed(link->peer, server_workspace.path)) {
		result = -EACCES;
		memset(&info, 0, sizeof(info));
	}
#endif
	const struct kfsw_ftp_message response = {
		.opcode = KFSW_FTP_OP_STAT_RESPONSE,
		.flags = (result == 0) ? (uint8_t)info.type : 0U,
		.status = wire_status(result),
		.request_id = request->request_id,
		.total_size = info.size,
		.crc32 = info.crc32,
	};
	return kfsw_ftp_link_send(link, &response);
}

struct list_entry_sender {
	struct kfsw_ftp_link *link;
	uint32_t request_id;
	int result;
};

static bool send_list_entry(const struct kfsw_ftp_entry *entry, void *context)
{
	struct list_entry_sender *sender = context;
	struct kfsw_ftp_message response;

	memset(&response, 0, sizeof(response));
	response.opcode = KFSW_FTP_OP_LIST_ENTRY;
	response.flags = (uint8_t)entry->type;
	response.request_id = sender->request_id;
	response.total_size = entry->size;
	response.path = (const uint8_t *)entry->name;
	response.path_size = (uint16_t)strnlen(entry->name, KFSW_FTP_MAX_PATH_SIZE);
	sender->result = kfsw_ftp_link_send(sender->link, &response);
	return sender->result == 0;
}

static int serve_list(struct kfsw_ftp_link *link, const struct kfsw_ftp_message *request)
{
	struct list_entry_sender sender = {
		.link = link,
		.request_id = request->request_id,
	};
	char virtual_path[KFSW_FTP_MAX_PATH_SIZE + 1U];
	int result = copy_request_path(request, virtual_path, sizeof(virtual_path));

	if (result == 0) {
		result = kfsw_ftp_local_list(virtual_path, &server_workspace, send_list_entry,
					     &sender);
	}
	if (sender.result != 0) {
		/* A failed entry send stops the walk; report it over any close error. */
		result = sender.result;
	}
	return send_status(link, KFSW_FTP_OP_LIST_END, request->request_id, wire_status(result), 0U,
			   0U);
}

static int prepare_upload_target(struct kfsw_ftp_transfer *transfer, bool may_resume)
{
	struct fs_dirent entry;
	int result;

	result =
		kfsw_ftp_make_temporary_path(server_workspace.path, server_workspace.temporary_path,
					     sizeof(server_workspace.temporary_path));
	if (result != 0) {
		return result;
	}
	result = fs_stat(server_workspace.path, &entry);
	if ((result == 0) && (entry.type == FS_DIR_ENTRY_DIR)) {
		return -EISDIR;
	}
	if ((result != 0) && (result != -ENOENT)) {
		return result;
	}

	if (may_resume) {
		result = kfsw_ftp_partial_resume_point(server_workspace.path, &server_workspace,
						       transfer->total_size, transfer->crc32,
						       &transfer->offset, &transfer->actual_crc32);
		if (result != 0) {
			return result;
		}
	}
	/* Refused before the note, so a refused upload leaves nothing behind. */
	result = kfsw_ftp_check_space(server_workspace.path,
				      transfer->total_size - transfer->offset);
	if (result != 0) {
		return result;
	}
	if (transfer->offset == 0U) {
		/* A fresh partial needs its note before any data can be kept. */
		return kfsw_ftp_partial_note_write(server_workspace.path, transfer->total_size,
						   transfer->crc32);
	}
	kfsw_log_info("FTP: continuing %s at %u of %u bytes", server_workspace.path,
		      transfer->offset, transfer->total_size);
	return 0;
}

/* Check the request and open where the upload goes: the firmware slot for
 * the reserved path, otherwise a temporary file beside the target.
 */
static int open_upload(struct kfsw_ftp_transfer *transfer, const struct kfsw_ftp_message *request)
{
	int result;

	if ((request->data_size != 0U) || (request->status != 0U) ||
	    ((request->flags & (uint8_t)~KFSW_FTP_FLAG_RESUME) != 0U) || (request->offset != 0U)) {
		return -EBADMSG;
	}
	result = resolve_message_path(request, false);
	if (result != 0) {
		return result;
	}
#if CONFIG_KFSW_FWU_STANDARD
	/* A put to the reserved path is a firmware upload. */
	if (kfsw_ftp_path_is_firmware(request->path, request->path_size)) {
		result = kfsw_ftp_transfer_open_firmware_sink(transfer);
		if (result != 0) {
			return result;
		}
	}
	if (transfer->firmware) {
		return 0;
	}
#endif
	result = prepare_upload_target(transfer, (request->flags & KFSW_FTP_FLAG_RESUME) != 0U);
	if (result != 0) {
		return result;
	}
	return kfsw_ftp_transfer_open_sink(transfer, server_workspace.temporary_path);
}

static int serve_put(struct kfsw_ftp_link *link, const struct kfsw_ftp_message *request,
		     const struct kfsw_ftp_options *options)
{
	struct kfsw_ftp_transfer transfer = {
		.link = link,
		.workspace = &server_workspace,
		.server = true,
		.gap_ms = options->gap_ms,
		.request_id = request->request_id,
		.total_size = request->total_size,
		.crc32 = request->crc32,
		.data_opcode = KFSW_FTP_OP_PUT_DATA,
	};
	int result = open_upload(&transfer, request);

	if (result != 0) {
		kfsw_ftp_status_end(true, result);
		return send_status(link, KFSW_FTP_OP_PUT_RESULT, request->request_id,
				   wire_status(result), 0U, 0U);
	}

	/* The temporary file exists from here on, so the client may start sending.
	 * The offset tells the client where to pick up; zero means from the start.
	 */
	result = send_ready(link, KFSW_FTP_OP_PUT_READY, request->request_id, transfer.offset,
			    request->total_size, request->crc32);
	if (result == 0) {
		result = kfsw_ftp_transfer_receive(&transfer);
	}
	result = kfsw_ftp_transfer_finish(&transfer, server_workspace.path,
					  server_workspace.temporary_path, result);
	kfsw_ftp_status_end(true, result);
	return send_status(link, KFSW_FTP_OP_PUT_RESULT, request->request_id, wire_status(result),
			   transfer.offset, transfer.actual_crc32);
}

/*
 * What a download may skip. The client states how much it already holds and
 * which file that was, and the claim is only good when it describes the file
 * this node holds now: a file rewritten between two passes is sent whole
 * rather than stitched together from two versions of itself.
 */
static uint32_t accepted_resume_offset(const struct kfsw_ftp_message *request,
				       const struct kfsw_ftp_transfer *transfer)
{
	if (((request->flags & KFSW_FTP_FLAG_RESUME) == 0U) || (request->offset == 0U)) {
		return 0U;
	}
	if ((request->total_size != transfer->total_size) || (request->crc32 != transfer->crc32)) {
		return 0U;
	}
	/* A claim to the whole file leaves nothing to send, and a claim past its
	 * end is nonsense. Either way the file goes out from the start.
	 */
	if (request->offset >= transfer->total_size) {
		return 0U;
	}
	return request->offset;
}

static int serve_get(struct kfsw_ftp_link *link, const struct kfsw_ftp_message *request,
		     const struct kfsw_ftp_options *options)
{
	struct kfsw_ftp_transfer transfer = {
		.link = link,
		.workspace = &server_workspace,
		.server = true,
		.gap_ms = options->gap_ms,
		.request_id = request->request_id,
		.data_opcode = KFSW_FTP_OP_GET_DATA,
	};
	struct fs_dirent entry;
	int result;

	if ((request->data_size != 0U) || (request->status != 0U) ||
	    ((request->flags & (uint8_t)~(KFSW_FTP_FLAG_RESUME | KFSW_FTP_FLAG_RANGE)) != 0U)) {
		result = -EBADMSG;
	} else {
		result = resolve_message_path(request, false);
	}
#if CONFIG_KFSW_FTP_PROTECTED_READ
	transfer.protected_read = true;
	if (result == 0 && !kfsw_ftp_read_allowed(link->peer, server_workspace.path)) {
		result = -EACCES;
	}
#endif
	if (result == 0) {
		result = fs_stat(server_workspace.path, &entry);
	}
	if ((result == 0) && (entry.type != FS_DIR_ENTRY_FILE)) {
		result = -EISDIR;
	}
	if (result == 0) {
		if (options->range) {
			if (options->offset > entry.size ||
			    options->length > entry.size - options->offset) {
				result = -EINVAL;
			} else {
				transfer.source_offset = options->offset;
				transfer.total_size = options->length;
				result = kfsw_ftp_range_crc(server_workspace.path,
							    &server_workspace, options->offset,
							    options->length, &transfer.crc32);
			}
		} else {
			result = kfsw_ftp_file_crc(server_workspace.path, &server_workspace,
						   &transfer.total_size, &transfer.crc32);
		}
	}
	if (result == 0) {
		/* Set before the open, which positions the file at it. */
		transfer.offset = accepted_resume_offset(request, &transfer);
		result = kfsw_ftp_transfer_open_source(&transfer, server_workspace.path);
	}
	if (result != 0) {
		kfsw_ftp_status_end(true, result);
		return send_status(link, KFSW_FTP_OP_GET_RESULT, request->request_id,
				   wire_status(result), 0U, 0U);
	}
	if (transfer.offset != 0U) {
		kfsw_log_info("FTP: sending %s from %u of %u bytes", server_workspace.path,
			      transfer.offset, transfer.total_size);
	}

	/* The offset names what this node is not going to send again; zero means
	 * the claim was refused and the file comes whole.
	 */
#if CONFIG_KFSW_FTP_PROTECTED_READ
	if (!kfsw_ftp_read_allowed(link->peer, server_workspace.path)) {
		(void)fs_close(&transfer.file);
		kfsw_ftp_status_end(true, -EACCES);
		return send_status(link, KFSW_FTP_OP_GET_RESULT, request->request_id,
				   wire_status(-EACCES), 0U, 0U);
	}
#endif
	result = send_ready(link, KFSW_FTP_OP_GET_INFO, request->request_id, transfer.offset,
			    transfer.total_size, transfer.crc32);
	if (result == 0) {
		result = kfsw_ftp_transfer_send(&transfer);
	} else {
		(void)fs_close(&transfer.file);
	}
#if CONFIG_KFSW_FTP_PROTECTED_READ
	if (!kfsw_ftp_read_allowed(link->peer, server_workspace.path)) {
		result = -EACCES;
	}
#endif
	kfsw_ftp_status_end(true, result);
	return send_status(link, KFSW_FTP_OP_GET_RESULT, request->request_id,
			   kfsw_ftp_errno_to_wire_status(result),
			   result == -EACCES ? 0U : transfer.offset,
			   result == -EACCES ? 0U : transfer.crc32);
}

static int serve_transfer_status(struct kfsw_ftp_link *link, const struct kfsw_ftp_message *request)
{
	struct kfsw_ftp_status status;
	uint8_t payload[8];
	if (request->flags > 1U || request->path_size != 0U || request->data_size != 0U ||
	    request->status != 0U || request->offset != 0U || request->total_size != 0U ||
	    request->crc32 != 0U) {
		return send_status(link, KFSW_FTP_OP_STATUS_RESPONSE, request->request_id,
				   KFSW_FTP_STATUS_INVALID_REQUEST, 0, 0);
	}
	kfsw_ftp_status_local(request->flags != 0U, &status);
	sys_put_be32(status.request_id, payload);
	sys_put_be32((uint32_t)status.last_error, payload + 4);
	struct kfsw_ftp_message response = {
		.opcode = KFSW_FTP_OP_STATUS_RESPONSE,
		.request_id = request->request_id,
		.flags = status.active ? 1U : 0U,
		.offset = status.bytes_done,
		.total_size = status.bytes_total,
		.crc32 = status.rate_Bps,
		.data = payload,
		.data_size = sizeof(payload),
	};
	return kfsw_ftp_link_send(link, &response);
}

/* Extended opcodes reuse replies/data only after validating their entire payload.
 * Legacy GET/PUT layouts remain unchanged. A range uses relative data offsets.
 */
static int decode_options(struct kfsw_ftp_message *request, struct kfsw_ftp_options *options)
{
	bool upload = request->opcode == KFSW_FTP_OP_PUT_EXT_REQUEST;
	if (request->data_size != KFSW_FTP_OPTIONS_SIZE || request->data == NULL ||
	    (request->flags & ~(KFSW_FTP_FLAG_RESUME | KFSW_FTP_FLAG_RANGE)) != 0U ||
	    ((request->flags & KFSW_FTP_FLAG_RANGE) != 0U &&
	     (request->flags & KFSW_FTP_FLAG_RESUME) != 0U)) {
		return -EBADMSG;
	}
	options->gap_ms = sys_get_be32(request->data);
	options->offset = sys_get_be32(request->data + 4);
	options->length = sys_get_be32(request->data + 8);
	options->range = (request->flags & KFSW_FTP_FLAG_RANGE) != 0U;
	if (kfsw_ftp_options_check(options, upload) != 0 ||
	    (options->range &&
	     (request->offset != 0U || request->total_size != 0U || request->crc32 != 0U))) {
		return -EBADMSG;
	}
	request->opcode = upload ? KFSW_FTP_OP_PUT_REQUEST : KFSW_FTP_OP_GET_REQUEST;
	request->data_size = 0;
	return 0;
}

void kfsw_ftp_serve_connection(struct kfsw_ftp_link *link)
{
	struct kfsw_ftp_options options = {0};
	struct kfsw_ftp_link_frame frame;
	int result = kfsw_ftp_link_receive(link, &frame);

	if (result != 0) {
		(void)send_status(link, KFSW_FTP_OP_GET_RESULT, 0U,
				  ((result == -EPROTONOSUPPORT) || (result == -ENOTSUP))
					  ? KFSW_FTP_STATUS_UNSUPPORTED
					  : KFSW_FTP_STATUS_INVALID_REQUEST,
				  0U, 0U);
		return;
	}
	if (frame.message.opcode == KFSW_FTP_OP_GET_REQUEST ||
	    frame.message.opcode == KFSW_FTP_OP_PUT_REQUEST ||
	    frame.message.opcode == KFSW_FTP_OP_GET_EXT_REQUEST ||
	    frame.message.opcode == KFSW_FTP_OP_PUT_EXT_REQUEST) {
		kfsw_ftp_status_begin(true, frame.message.request_id);
	}
	if (frame.message.opcode == KFSW_FTP_OP_STATUS_REQUEST) {
		(void)serve_transfer_status(link, &frame.message);
		kfsw_ftp_link_release(&frame);
		return;
	}
	if (frame.message.opcode == KFSW_FTP_OP_GET_EXT_REQUEST ||
	    frame.message.opcode == KFSW_FTP_OP_PUT_EXT_REQUEST) {
		uint8_t reply = frame.message.opcode == KFSW_FTP_OP_GET_EXT_REQUEST
					? KFSW_FTP_OP_GET_RESULT
					: KFSW_FTP_OP_PUT_RESULT;
		if (decode_options(&frame.message, &options) != 0) {
			kfsw_ftp_status_end(true, -EBADMSG);
			(void)send_status(link, reply, frame.message.request_id,
					  KFSW_FTP_STATUS_INVALID_REQUEST, 0, 0);
			kfsw_ftp_link_release(&frame);
			return;
		}
	} else if (frame.message.opcode == KFSW_FTP_OP_GET_REQUEST &&
		   (frame.message.flags & KFSW_FTP_FLAG_RANGE) != 0U) {
		kfsw_ftp_status_end(true, -EBADMSG);
		(void)send_status(link, KFSW_FTP_OP_GET_RESULT, frame.message.request_id,
				  KFSW_FTP_STATUS_INVALID_REQUEST, 0, 0);
		kfsw_ftp_link_release(&frame);
		return;
	}
	/* The read-only root is checked before anything opens a file. */
	if ((frame.message.opcode == KFSW_FTP_OP_MKDIR_REQUEST) ||
	    (frame.message.opcode == KFSW_FTP_OP_REMOVE_REQUEST) ||
	    (frame.message.opcode == KFSW_FTP_OP_PUT_REQUEST)) {
		char path[KFSW_FTP_MAX_PATH_SIZE + 1U];

		if ((kfsw_ftp_copy_message_path(&frame.message, path, sizeof(path)) == 0) &&
		    kfsw_ftp_path_is_read_only(path)) {
			if (frame.message.opcode == KFSW_FTP_OP_PUT_REQUEST) {
				kfsw_ftp_status_end(true, -EROFS);
			}
			(void)send_status(link, response_opcode(frame.message.opcode),
					  frame.message.request_id,
					  kfsw_ftp_errno_to_wire_status(-EROFS), 0U, 0U);
			kfsw_ftp_link_release(&frame);
			return;
		}
	}

	switch (frame.message.opcode) {
	case KFSW_FTP_OP_MKDIR_REQUEST:
		(void)serve_mkdir(link, &frame.message);
		break;
	case KFSW_FTP_OP_REMOVE_REQUEST:
		(void)serve_remove(link, &frame.message);
		break;
	case KFSW_FTP_OP_LIST_REQUEST:
		(void)serve_list(link, &frame.message);
		break;
	case KFSW_FTP_OP_STAT_REQUEST:
		(void)serve_stat(link, &frame.message);
		break;
	case KFSW_FTP_OP_PUT_REQUEST:
		(void)serve_put(link, &frame.message, &options);
		break;
	case KFSW_FTP_OP_GET_REQUEST:
		(void)serve_get(link, &frame.message, &options);
		break;
	default:
		(void)send_status(link, response_opcode(frame.message.opcode),
				  frame.message.request_id, KFSW_FTP_STATUS_INVALID_REQUEST, 0U,
				  0U);
		break;
	}
	kfsw_ftp_link_release(&frame);
}

static void ftp_worker(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		struct kfsw_ftp_link link;

		if (k_msgq_get(&kfsw_ftp_connection_queue, &link,
			       K_MSEC(KFSW_FTP_SERVER_POLL_MS)) != 0) {
			continue;
		}
		if (kfsw_ftp_link_is_open(&link)) {
			kfsw_ftp_serve_connection(&link);
			kfsw_ftp_link_close(&link);
		}
		atomic_clear(&server_busy);
	}
}

void kfsw_ftp_serve_busy_connection(struct kfsw_ftp_link *link)
{
	struct kfsw_ftp_link_frame frame;

	if (kfsw_ftp_link_receive(link, &frame) == 0) {
		if (frame.message.opcode == KFSW_FTP_OP_STATUS_REQUEST) {
			(void)serve_transfer_status(link, &frame.message);
		} else {
			(void)send_status(link, response_opcode(frame.message.opcode),
					  frame.message.request_id, KFSW_FTP_STATUS_BUSY, 0U, 0U);
		}
		kfsw_ftp_link_release(&frame);
	}
	kfsw_ftp_link_close(link);
}

static void ftp_acceptor(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		struct kfsw_ftp_link link;

		if (atomic_get(&server_started) == 0) {
			k_sleep(K_MSEC(KFSW_FTP_SERVER_POLL_MS));
			continue;
		}
		if (kfsw_ftp_link_accept(&server_listener, &link, KFSW_FTP_SERVER_POLL_MS) != 0) {
			continue;
		}
		if (!atomic_cas(&server_busy, 0, 1)) {
			kfsw_ftp_serve_busy_connection(&link);
			continue;
		}
		/* A successful put transfers the connection to the worker. */
		if (k_msgq_put(&kfsw_ftp_connection_queue, &link, K_NO_WAIT) != 0) {
			atomic_clear(&server_busy);
			kfsw_ftp_serve_busy_connection(&link);
		}
	}
}

K_THREAD_DEFINE(kfsw_ftp_worker_thread, CONFIG_KFSW_FTP_WORKER_STACK_SIZE, ftp_worker, NULL, NULL,
		NULL, CONFIG_KFSW_FTP_WORKER_PRIORITY, 0, SYS_FOREVER_MS);
K_THREAD_DEFINE(kfsw_ftp_acceptor_thread, CONFIG_KFSW_FTP_ACCEPTOR_STACK_SIZE, ftp_acceptor, NULL,
		NULL, NULL, CONFIG_KFSW_FTP_ACCEPTOR_PRIORITY, 0, SYS_FOREVER_MS);

bool kfsw_ftp_server_is_busy(void)
{
	return atomic_get(&server_busy) != 0;
}

int kfsw_ftp_init(void)
{
	int result;

	if (initialized) {
		return 0;
	}
	if (!kfsw_storage_is_ready()) {
		return -EACCES;
	}
	result = fs_mkdir(KFSW_FTP_ROOT_PATH);
	if ((result != 0) && (result != -EEXIST)) {
		return result;
	}
	result = fs_mkdir(KFSW_FTP_EXCHANGE_PATH);
	if ((result != 0) && (result != -EEXIST)) {
		return result;
	}
	initialized = true;
	return 0;
}

int kfsw_ftp_start(void)
{
	int result;

	if (!initialized) {
		return -EACCES;
	}
	if (atomic_get(&server_started) != 0) {
		return 0;
	}
	if (!kfsw_ftp_link_is_ready()) {
		return -EACCES;
	}
	result = kfsw_ftp_link_listen(&server_listener);
	if (result != 0) {
		return result;
	}
	atomic_set(&server_started, 1);
	if (!threads_started) {
		k_thread_start(kfsw_ftp_worker_thread);
		k_thread_start(kfsw_ftp_acceptor_thread);
		threads_started = true;
	}
	return 0;
}

bool kfsw_ftp_is_started(void)
{
	return initialized && (atomic_get(&server_started) != 0);
}
