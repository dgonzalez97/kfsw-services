#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include <kfsw/platform/time.h>

#include <csp/csp.h>

#include <mpack/mpack.h>
#include <param/param.h>
#include <param/param_list.h>
#include <param/param_queue.h>
#include <param/param_serializer.h>
#include <param/param_server.h>

#include <kfsw/comms/csp.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_PARAM
#include <kfsw/services/log.h>
#include <kfsw/services/parameter.h>
#include <kfsw/services/authority.h>

#include "parameter_internal.h"

/* Upstream's version 3 list wire structure; kept private to this adapter. */
#include "param_list.h"

#define KFSW_PARAM_PROTOCOL_VERSION 2
#define KFSW_PARAM_LIST_VERSION 3

/* v4: one indexed descriptor per CRC-protected request/reply. v3 remains
 * available to legacy clients, including their RDP handshake-only requests. */
#define KFSW_PARAM_LIST_INDEXED_VERSION 4U
#define KFSW_PARAM_LIST_REPLY_HEADER 10U
#define KFSW_PARAM_LIST_REQUEST_SIZE 7U
/* Ask for one named descriptor instead of the whole list. A node that doesn't
 * support it doesn't answer, and the caller falls back to the list. */
#define KFSW_PARAM_LIST_LOOKUP_VERSION 5U
#define KFSW_PARAM_LIST_LOOKUP_HEADER 2U
/* v6: the tables a node carries, with their names, instead of every descriptor
 * in them. A node that does not support it does not answer, and the caller
 * falls back to counting the list. */
#define KFSW_PARAM_TABLES_VERSION 6U
#define KFSW_PARAM_TABLES_HEADER 3U
/* v7: the descriptors of one table. A whole node does not fit the refresh
 * budget at 4800 baud, which is what asking per table is for. */
#define KFSW_PARAM_LIST_TABLE_VERSION 7U
#define KFSW_PARAM_LIST_TABLE_REQUEST_SIZE 8U
#define KFSW_PARAM_TABLES_ENTRY_HEADER 5U
#define KFSW_PARAM_LIST_ITEM 0U
#define KFSW_PARAM_LIST_END 1U
#define KFSW_PARAM_LIST_CHANGED 2U
#define KFSW_PARAM_REMOTE_BATCH_MAX 16U
#define KFSW_PARAM_READ_MAX_ATTEMPTS 3U
/* Shortest wait: one exchange at 4800 baud. Three fit in a one-second budget. */
#define KFSW_PARAM_READ_WAIT_MIN_MS 220U
#define KFSW_PARAM_REPLY_MAX_PACKETS 64U
#define KFSW_PARAM_HWID_ANY 1234U
#define KFSW_PARAM_LIST_SOCKET_OPTIONS CSP_SO_CRC32REQ

static param_t local_parameters[KFSW_PARAM_MAX_DEFINITIONS];
static bool local_parameters_registered;
static uint32_t local_list_crc;

static int decode_value(mpack_reader_t *reader, const param_t *param,
			struct kfsw_param_value *value);

static void parameter_changed_from_csp(const param_t *param, int offset)
{
	ARG_UNUSED(offset);

	kfsw_param_value_accepted(param->id);
}

static param_type_e to_libparam_type(enum kfsw_param_type type)
{
	switch (type) {
	case KFSW_PARAM_U8:
		return PARAM_TYPE_UINT8;
	case KFSW_PARAM_U16:
		return PARAM_TYPE_UINT16;
	case KFSW_PARAM_U32:
		return PARAM_TYPE_UINT32;
	case KFSW_PARAM_U64:
		return PARAM_TYPE_UINT64;
	case KFSW_PARAM_I8:
		return PARAM_TYPE_INT8;
	case KFSW_PARAM_I16:
		return PARAM_TYPE_INT16;
	case KFSW_PARAM_I32:
		return PARAM_TYPE_INT32;
	case KFSW_PARAM_I64:
		return PARAM_TYPE_INT64;
	case KFSW_PARAM_X8:
		return PARAM_TYPE_XINT8;
	case KFSW_PARAM_X16:
		return PARAM_TYPE_XINT16;
	case KFSW_PARAM_X32:
		return PARAM_TYPE_XINT32;
	case KFSW_PARAM_X64:
		return PARAM_TYPE_XINT64;
	case KFSW_PARAM_FLOAT:
		return PARAM_TYPE_FLOAT;
	case KFSW_PARAM_DOUBLE:
		return PARAM_TYPE_DOUBLE;
	case KFSW_PARAM_STRING:
		return PARAM_TYPE_STRING;
	case KFSW_PARAM_DATA:
		return PARAM_TYPE_DATA;
	case KFSW_PARAM_INVALID:
	default:
		return PARAM_TYPE_INVALID;
	}
}

static int register_local_parameters(void)
{
	if (local_parameters_registered) {
		return 0;
	}

	memset(local_parameters, 0, sizeof(local_parameters));
	for (size_t index = kfsw_param_entry_count(); index > 0U; index--) {
		const struct kfsw_param_entry *entry = kfsw_param_entry_at(index - 1U);
		param_t *descriptor = &local_parameters[index - 1U];

		descriptor->node = (uint16_t *)&node_self;
		descriptor->id = entry->info.id;
		descriptor->type = to_libparam_type(entry->info.type);
		descriptor->name = (char *)entry->info.name;
		descriptor->array_size = entry->info.array_size;
		/* libparam's width for the type; a string has no scalar width. */
		descriptor->array_step = param_typesize(descriptor->type);
		descriptor->mask = entry->info.flags;
		descriptor->unit = (char *)entry->info.unit;
		descriptor->callback = parameter_changed_from_csp;
		descriptor->addr = entry->definition->value;
		descriptor->docstr = (char *)entry->info.description;

		if ((descriptor->type == PARAM_TYPE_INVALID) || (param_list_add(descriptor) != 0)) {
			return -EEXIST;
		}
	}
	local_parameters_registered = true;
	return 0;
}

_Static_assert(sizeof(param_transfer3_t) + KFSW_PARAM_LIST_REPLY_HEADER <= CSP_BUFFER_SIZE,
	       "CSP buffers must fit an upstream parameter-list entry");

K_MUTEX_DEFINE(kfsw_param_remote_lock);

static bool server_started;
static K_MUTEX_DEFINE(server_start_lock);
static csp_socket_t list_socket;

static enum kfsw_param_type from_libparam_type(param_type_e type)
{
	switch (type) {
	case PARAM_TYPE_UINT8:
		return KFSW_PARAM_U8;
	case PARAM_TYPE_UINT16:
		return KFSW_PARAM_U16;
	case PARAM_TYPE_UINT32:
		return KFSW_PARAM_U32;
	case PARAM_TYPE_UINT64:
		return KFSW_PARAM_U64;
	case PARAM_TYPE_INT8:
		return KFSW_PARAM_I8;
	case PARAM_TYPE_INT16:
		return KFSW_PARAM_I16;
	case PARAM_TYPE_INT32:
		return KFSW_PARAM_I32;
	case PARAM_TYPE_INT64:
		return KFSW_PARAM_I64;
	case PARAM_TYPE_XINT8:
		return KFSW_PARAM_X8;
	case PARAM_TYPE_XINT16:
		return KFSW_PARAM_X16;
	case PARAM_TYPE_XINT32:
		return KFSW_PARAM_X32;
	case PARAM_TYPE_XINT64:
		return KFSW_PARAM_X64;
	case PARAM_TYPE_FLOAT:
		return KFSW_PARAM_FLOAT;
	case PARAM_TYPE_DOUBLE:
		return KFSW_PARAM_DOUBLE;
	case PARAM_TYPE_STRING:
		return KFSW_PARAM_STRING;
	case PARAM_TYPE_DATA:
		return KFSW_PARAM_DATA;
	case PARAM_TYPE_INVALID:
	default:
		return KFSW_PARAM_INVALID;
	}
}

static int read_scalar(const param_t *param, struct kfsw_param_value *value)
{
	enum kfsw_param_type type;
	size_t size;

	if ((param == NULL) || (value == NULL)) {
		return -EINVAL;
	}

	type = from_libparam_type((param_type_e)param->type);

	if (type == KFSW_PARAM_DATA) {
		if ((param->array_size == 0U) || (param->array_size > sizeof(value->bytes))) {
			return -ENOTSUP;
		}
		memset(value, 0, sizeof(*value));
		value->type = type;
		param_get_data(param, value->bytes, (int)param->array_size);
		value->size = param->array_size;
		return 0;
	}

	if (type == KFSW_PARAM_STRING) {
		size_t length;

		if ((param->array_size == 0U) || (param->array_size > sizeof(value->text))) {
			return -ENOTSUP;
		}
		memset(value, 0, sizeof(*value));
		value->type = type;
		param_get_data(param, value->text, (int)param->array_size);
		/* Terminate the copy; the remote value may not be. */
		value->text[param->array_size - 1U] = '\0';
		length = 0U;
		while (value->text[length] != '\0') {
			length++;
		}
		value->size = length + 1U;
		return 0;
	}

	size = kfsw_param_scalar_size(type);
	if ((size == 0U) || (param->array_size != 1U)) {
		return -ENOTSUP;
	}

	memset(value, 0, sizeof(*value));
	value->type = type;
	value->size = size;
	param_get(param, 0U, &value->scalar);
	return 0;
}

static void fill_info(const param_t *param, struct kfsw_param_info *info)
{
	info->node = *param->node;
	info->id = param->id;
	/* The wire ID has the table in the high byte and the offset in the low byte.
	 * Table names are not sent, so remote listings show the number.
	 */
	info->table = (uint8_t)(param->id >> 8);
	info->offset = (uint8_t)(param->id & 0xFFU);
	info->table_name = NULL;
	info->array_size = param->array_size;
	info->type = from_libparam_type((param_type_e)param->type);
	info->flags = param->mask;
	info->name = param->name;
	info->unit = param->unit;
	info->description = param->docstr;
	info->read_only = (param->mask & PM_READONLY) != 0U;
}

static bool is_push(uint8_t type)
{
	return type == PARAM_PUSH_REQUEST || type == PARAM_PUSH_REQUEST_V2 ||
	       type == PARAM_PUSH_REQUEST_V2_HWID;
}

static int push_allowed(csp_packet_t *packet)
{
	param_queue_t queue = {0};
	mpack_reader_t reader;
	size_t payload_length;
	int version;
	bool first = true;
	size_t count = 0U;
	const struct kfsw_param_entry *fallible = NULL;
	union kfsw_param_scalar proposed = {0};
	bool response;
	bool authorized = false;
	const char *pin = NULL;
	const struct kfsw_command_source source = {
		.node = packet->id.src,
		.via_csp = true,
		.authenticated = (packet->id.flags & CSP_FHMAC) != 0U,
		.interface = kfsw_csp_packet_ingress(packet),
	};

	if (packet->length < 2U) {
		return -EINVAL;
	}
	if (is_push(packet->data[0]) && (packet->data[1] & KFSW_PARAM_PUSH_PIN) != 0U) {
		if (packet->length >= 2U + KFSW_AUTHORITY_PIN_SIZE) {
			packet->length -= KFSW_AUTHORITY_PIN_SIZE;
			pin = (const char *)&packet->data[packet->length];
		}
		/* Checked first, so a short or wrong PIN is told apart from a bad queue. */
		if (kfsw_authority_check_pin(KFSW_AUTHORITY_ACTIVATION, 0U, &source, pin,
					     KFSW_AUTHORITY_PIN_SIZE) != 0) {
			return -EACCES;
		}
		authorized = true;
	}

	switch (packet->data[0]) {
	case PARAM_PULL_RESPONSE:
	case PARAM_PUSH_REQUEST:
		version = 1;
		break;
	case PARAM_PULL_RESPONSE_V2:
	case PARAM_PUSH_REQUEST_V2:
		version = 2;
		break;
	case PARAM_PUSH_REQUEST_V2_HWID:
		if (packet->length < (2U + sizeof(uint32_t))) {
			return -EINVAL;
		}
		uint32_t hwid;
		__attribute__((weak)) int serial_get(void);

		memcpy(&hwid, &packet->data[packet->length - sizeof(hwid)], sizeof(hwid));
		if ((serial_get != NULL) && (hwid != (uint32_t)serial_get()) &&
		    (hwid != KFSW_PARAM_HWID_ANY)) {
			return -EINVAL;
		}
		version = 2;
		break;
	default:
		return 0;
	}

	response =
		packet->data[0] == PARAM_PULL_RESPONSE || packet->data[0] == PARAM_PULL_RESPONSE_V2;
	payload_length = packet->length - 2U;
	if (packet->data[0] == PARAM_PUSH_REQUEST_V2_HWID) {
		payload_length -= sizeof(uint32_t);
	}
	param_queue_init(&queue, &packet->data[2], payload_length, payload_length,
			 PARAM_QUEUE_TYPE_SET, version);
	mpack_reader_init_data(&reader, queue.buffer, queue.used);
	while (reader.data < reader.end) {
		csp_timestamp_t timestamp = {0};
		const param_t *param;
		struct kfsw_param_value value;
		int offset = -1;
		int node = 0;
		int id = 0;

		if (version == 2) {
			mpack_reader_t peek = reader;
			uint16_t header = be16toh(mpack_expect_u16(&peek));

			/* param_queue_apply() does not initialize last_node. */
			if (mpack_reader_error(&peek) != mpack_ok ||
			    (first && (header & BIT(14)) == 0U) || (header & BIT(10)) != 0U ||
			    ((header & BIT(11)) != 0U && (header & BIT(13)) == 0U)) {
				return -EINVAL;
			}
		}
		param_deserialize_id(&reader, &id, &node, &timestamp, &offset, &queue);
		first = false;
		if (mpack_reader_error(&reader) != mpack_ok) {
			return -EINVAL;
		}

		/* Match param_queue_apply(), including cached responses from a peer. */
		param = param_list_find_id(node == 0 ? packet->id.src : node, id);
		if ((param == NULL) ||
		    ((param->mask & (PM_READONLY | KFSW_PARAM_FLAG_LOCAL_ONLY)) != 0U) ||
		    (offset < -1) || (offset > 0)) {
			return -EINVAL;
		}

		bool array = mpack_peek_tag(&reader).type == mpack_type_array;

		if (array && mpack_expect_array(&reader) != 1U) {
			return -EINVAL;
		}
		if (decode_value(&reader, param, &value) != 0) {
			return -EINVAL;
		}
		if (array) {
			mpack_done_array(&reader);
		}
		if (mpack_reader_error(&reader) != mpack_ok) {
			return -EINVAL;
		}
		count++;
		if (*param->node == node_self) {
			const struct kfsw_param_entry *entry = kfsw_param_find_id(param->id);

			if (response) {
				return -EINVAL;
			}
			if (!authorized && (entry->info.flags & KFSW_PARAM_FLAG_ACTIVATION) != 0U) {
				return kfsw_authority_check_pin(KFSW_AUTHORITY_ACTIVATION, 0U,
								&source, NULL, 0U);
			}
			if (kfsw_param_validate_entry(entry, &value) != 0) {
				kfsw_log_warning("Remote parameter '%s' refused", param->name);
				return -ERANGE;
			}
			if (entry->definition->apply != NULL) {
				fallible = entry;
				proposed = value.scalar;
			}
		}
	}

	if (fallible != NULL) {
		if (count != 1U) {
			kfsw_log_warning("Remote parameter '%s' requires a standalone write",
					 fallible->info.name);
			return -EINVAL;
		}
		int result = fallible->definition->apply(&proposed);

		if (result != 0) {
			kfsw_log_warning("Remote parameter '%s' application failed: %d",
					 fallible->info.name, result);
			return -ERANGE;
		}
	}
	return 0;
}

/* Read past one value that is a scalar or a flat array of scalars. */
static bool skip_flat_value(mpack_reader_t *reader)
{
	uint32_t left = 1U;
	bool in_array = false;

	while (left-- != 0U) {
		mpack_tag_t tag = mpack_read_tag(reader);

		if (mpack_reader_error(reader) != mpack_ok) {
			return false;
		}
		switch (tag.type) {
		case mpack_type_array:
			if (in_array) {
				return false;
			}
			in_array = true;
			left = tag.v.n;
			break;
		case mpack_type_str:
			mpack_skip_bytes(reader, tag.v.l);
			mpack_done_str(reader);
			break;
		case mpack_type_bin:
			mpack_skip_bytes(reader, tag.v.l);
			mpack_done_bin(reader);
			break;
		case mpack_type_map:
			return false;
		default:
			break;
		}
	}
	if (in_array) {
		mpack_done_array(reader);
	}
	return mpack_reader_error(reader) == mpack_ok;
}

/*
 * libparam trusts a pull request. A first identifier without a node, or a cut
 * one, makes it look up whatever was on the stack, and it skips the values of
 * an acknowledged pull with one call per nesting level: a packet of nested
 * arrays goes deeper than the worker's stack.
 */
static bool pull_allowed(csp_packet_t *packet)
{
	int version = (packet->data[0] == PARAM_PULL_REQUEST_V2) ? 2 : 1;
	param_queue_t queue = {0};
	mpack_reader_t reader;
	bool first = true;

	param_queue_init(&queue, &packet->data[2], packet->length - 2, packet->length - 2,
			 PARAM_QUEUE_TYPE_SET, version);
	mpack_reader_init_data(&reader, queue.buffer, queue.used);
	while (reader.data < reader.end) {
		csp_timestamp_t timestamp = {0};
		int offset = -1;
		int node = 0;
		int id = 0;

		if ((version == 2) && first) {
			mpack_reader_t peek = reader;
			uint16_t header = be16toh(mpack_expect_u16(&peek));

			if ((mpack_reader_error(&peek) != mpack_ok) || ((header & BIT(14)) == 0U)) {
				return false;
			}
		}
		first = false;
		param_deserialize_id(&reader, &id, &node, &timestamp, &offset, &queue);
		if (mpack_reader_error(&reader) != mpack_ok) {
			return false;
		}
		/* Only a parameter it finds has a value to skip. */
		if ((packet->data[1] == 1U) && (param_list_find_id(node, id) != NULL) &&
		    !skip_flat_value(&reader)) {
			return false;
		}
	}
	return true;
}

BUILD_ASSERT(CONFIG_KFSW_PARAM_VALUE_PRIORITY > CONFIG_KFSW_CSP_ROUTER_PRIORITY,
	     "PARAM value worker must run below the CSP router");
BUILD_ASSERT(CONFIG_KFSW_PARAM_VALUE_PRIORITY < CONFIG_NUM_PREEMPT_PRIORITIES,
	     "PARAM value worker priority is outside the preemptible range");
BUILD_ASSERT(CONFIG_KFSW_PARAM_VALUE_QUEUE_DEPTH + 4U <= CSP_BUFFER_COUNT,
	     "Reserve CSP buffers for the worker, its reply, routing and list traffic");

K_MSGQ_DEFINE(value_requests, sizeof(csp_packet_t *), CONFIG_KFSW_PARAM_VALUE_QUEUE_DEPTH,
	      sizeof(void *));
static atomic_t value_requests_dropped;

uint32_t kfsw_param_csp_dropped_requests(void)
{
	return (uint32_t)atomic_get(&value_requests_dropped);
}

static bool is_pull_request(uint8_t command)
{
	return command == PARAM_PULL_REQUEST || command == PARAM_PULL_REQUEST_V2 ||
	       command == PARAM_PULL_ALL_REQUEST || command == PARAM_PULL_ALL_REQUEST_V2;
}

static void serve_values(csp_packet_t *packet)
{
	if (!kfsw_param_is_initialized()) {
		csp_buffer_free(packet);
		return;
	}

	kfsw_param_table_lock();
	int result = push_allowed(packet);

	if ((result == 0) &&
	    (packet->data[0] == PARAM_PULL_REQUEST || packet->data[0] == PARAM_PULL_REQUEST_V2) &&
	    !pull_allowed(packet)) {
		result = -EINVAL;
	}
	/* libparam would read a version 1 push as version 2 to send its values back. */
	if (packet->data[0] == PARAM_PUSH_REQUEST) {
		packet->data[1] &= (uint8_t)~PARAM_FLAG_PULLWITHACK;
	}
	if (result == 0) {
		/* PUSH must apply against the state its validators inspected. */
		if (is_pull_request(packet->data[0])) {
			kfsw_param_sample_all();
		}
		param_serve(packet);
	} else if ((packet->data[1] & PARAM_FLAG_NOACK) == 0U &&
		   (result == -EACCES ||
		    (result == -ERANGE && (packet->data[1] & KFSW_PARAM_PUSH_TELL) != 0U))) {
		packet->data[0] = PARAM_PUSH_RESPONSE;
		packet->data[1] =
			result == -EACCES ? KFSW_PARAM_PUSH_DENIED : KFSW_PARAM_PUSH_REFUSED;
		packet->length = 2U;
		csp_sendto_reply(packet, packet, CSP_O_SAME);
	} else {
		csp_buffer_free(packet);
	}
#if CONFIG_KFSW_PARAM_PERSISTENCE
	struct kfsw_param_selection changes;
	bool save =
		kfsw_param_take_changes(&changes) && result == 0 && kfsw_param_autosave_enabled();
#endif
	kfsw_param_table_unlock();
#if CONFIG_KFSW_PARAM_PERSISTENCE
	if (save) {
		result = kfsw_param_persist_selected(&changes);
		if (result != 0) {
			kfsw_log_warning("PARAM: remote write not saved: %d", result);
		}
	}
#endif
}

static void param_server_callback(csp_packet_t *packet)
{
	/* libcsp verifies tagged payloads before callback delivery. Only PULL requests
	 * may arrive unsigned in strict mode. PULL responses update the peer cache.
	 */
	if (!kfsw_param_is_initialized() || packet->length < 2U ||
	    (IS_ENABLED(CONFIG_KFSW_CSP_HMAC_REQUIRE) && (packet->id.flags & CSP_FHMAC) == 0U &&
	     !is_pull_request(packet->data[0])) ||
	    (k_msgq_put(&value_requests, &packet, K_NO_WAIT) != 0)) {
		atomic_inc(&value_requests_dropped);
		csp_buffer_free(packet);
	}
}

static void value_server(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		csp_packet_t *packet;

		k_msgq_get(&value_requests, &packet, K_FOREVER);
		serve_values(packet);
	}
}

K_THREAD_DEFINE(kfsw_param_value_thread, CONFIG_KFSW_PARAM_VALUE_STACK_SIZE, value_server, NULL,
		NULL, NULL, CONFIG_KFSW_PARAM_VALUE_PRIORITY, 0, SYS_FOREVER_MS);

static uint32_t remaining_ms(int64_t deadline)
{
	return (uint32_t)CLAMP(deadline - (int64_t)kfsw_time_monotonic_ms(), 0, UINT32_MAX);
}

/* Table zero walks every parameter; any other walks that table alone. */
static const param_t *list_entry_in(uint8_t table, uint16_t wanted, uint16_t *total)
{
	const param_t *found = NULL;

	*total = 0;
	for (size_t i = 0; i < kfsw_param_entry_count(); i++) {
		const param_t *param = &local_parameters[i];

		if ((param->mask & PM_HIDDEN) != 0U) {
			continue;
		}
		if (table != 0U && (uint8_t)(param->id >> 8) != table) {
			continue;
		}
		if ((*total)++ == wanted) {
			found = param;
		}
	}
	return found;
}

/* Match the same entries list_entry_in() lists, so a lookup and a list agree.
 */
static const param_t *local_entry_by_name(const char *name)
{
	for (size_t i = 0; i < kfsw_param_entry_count(); i++) {
		const param_t *param = &local_parameters[i];

		if ((param->mask & PM_HIDDEN) != 0U) {
			continue;
		}
		if (strcmp(param->name, name) == 0) {
			return param;
		}
	}
	return NULL;
}

/* A renamed parameter, found by the name it had, among the same entries. */
static const param_t *local_entry_by_former_name(const char *name)
{
	for (size_t i = 0; i < kfsw_param_entry_count(); i++) {
		const param_t *param = &local_parameters[i];
		const char *former = kfsw_param_entry_at(i)->definition->former_name;

		if ((param->mask & PM_HIDDEN) != 0U) {
			continue;
		}
		if ((former != NULL) && (strcmp(former, name) == 0)) {
			return param;
		}
	}
	return NULL;
}

static size_t encode_descriptor(const param_t *param, uint8_t *data)
{
	param_transfer3_t *wire = (param_transfer3_t *)data;

	memset(wire, 0, sizeof(*wire));
	wire->id = htobe16(param->id);
	wire->type = param->type;
	wire->size = param->array_size;
	wire->mask = htobe32(param->mask);
	strncpy(wire->name, param->name, sizeof(wire->name) - 1U);
	if (param->vmem != NULL) {
		wire->storage_type = param->vmem->type;
	}
	if (param->unit != NULL) {
		strncpy(wire->unit, param->unit, sizeof(wire->unit) - 1U);
	}
	/* The help text stays on the node. */
	return offsetof(param_transfer3_t, help) + 1U;
}

/* The fingerprint covers the descriptors the request will carry, so a client
 * can check what it received. Table zero covers the whole node.
 */
static uint32_t list_fingerprint(uint8_t table)
{
	param_transfer3_t wire;
	uint32_t crc = 0;

	for (size_t i = 0; i < kfsw_param_entry_count(); i++) {
		const param_t *param = &local_parameters[i];

		if ((param->mask & PM_HIDDEN) != 0U) {
			continue;
		}
		if (table != 0U && (uint8_t)(param->id >> 8) != table) {
			continue;
		}
		crc = crc32_ieee_update(crc, (uint8_t *)&wire,
					encode_descriptor(param, (uint8_t *)&wire));
	}
	return crc;
}

static void serve_list(csp_conn_t *connection)
{
	int64_t deadline = (int64_t)kfsw_time_monotonic_ms() + CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS;
	uint16_t total;

	for (uint16_t index = 0;; index++) {
		const param_t *param = list_entry_in(0U, index, &total);
		csp_packet_t *packet = NULL;

		if (param == NULL) {
			return;
		}
		/* Retry this descriptor; allocation failure must not advance the index. */
		while (remaining_ms(deadline) != 0U && packet == NULL) {
			packet = csp_buffer_get(CSP_BUFFER_SIZE);
			if (packet == NULL) {
				k_sleep(K_MSEC(5));
			}
		}
		if (packet == NULL) {
			return;
		}
		packet->length = encode_descriptor(param, packet->data);
		/* Metadata is fixed after registration. No PARAM lock across a send. */
		csp_send(connection, packet);
		k_yield();
	}
}

static void serve_indexed_list(csp_conn_t *connection, const csp_packet_t *request)
{
	bool by_table = request->data[0] == KFSW_PARAM_LIST_TABLE_VERSION;
	uint8_t table = by_table ? request->data[1] : 0U;
	const uint8_t *fields = by_table ? &request->data[2] : &request->data[1];
	uint16_t index = sys_get_be16(fields);
	uint16_t total;
	uint32_t expected = sys_get_be32(&fields[2]);
	const param_t *param = list_entry_in(table, index, &total);
	uint32_t crc = by_table ? list_fingerprint(table) : local_list_crc;
	csp_packet_t *reply = csp_buffer_get(CSP_BUFFER_SIZE);

	if (reply == NULL) {
		return;
	}
	reply->data[0] = request->data[0];
	reply->data[1] = (index != 0U && expected != crc) || index > total
				 ? KFSW_PARAM_LIST_CHANGED
				 : (param == NULL ? KFSW_PARAM_LIST_END : KFSW_PARAM_LIST_ITEM);
	sys_put_be16(index, &reply->data[2]);
	sys_put_be16(total, &reply->data[4]);
	sys_put_be32(crc, &reply->data[6]);
	reply->length = KFSW_PARAM_LIST_REPLY_HEADER;
	if (reply->data[1] == KFSW_PARAM_LIST_ITEM) {
		reply->length +=
			encode_descriptor(param, &reply->data[KFSW_PARAM_LIST_REPLY_HEADER]);
	}
	csp_send(connection, reply);
}

struct table_reply {
	csp_packet_t *packet;
	uint8_t skip;
	uint8_t seen;
	uint8_t written;
	bool full;
};

static bool append_table(const struct kfsw_param_table_info *info, void *context)
{
	struct table_reply *reply = context;
	const char *description = info->description != NULL ? info->description : "";

	if (reply->seen++ < reply->skip) {
		return true;
	}

	size_t name_length = strnlen(info->name, UINT8_MAX);
	size_t description_length = strnlen(description, UINT8_MAX);
	size_t need = KFSW_PARAM_TABLES_ENTRY_HEADER + name_length + description_length;
	uint8_t *at;

	if ((size_t)reply->packet->length + need > CSP_BUFFER_SIZE) {
		reply->full = true;
		return false;
	}
	at = &reply->packet->data[reply->packet->length];
	at[0] = info->id;
	sys_put_be16(info->count, &at[1]);
	at[3] = (uint8_t)name_length;
	at[4] = (uint8_t)description_length;
	memcpy(&at[KFSW_PARAM_TABLES_ENTRY_HEADER], info->name, name_length);
	memcpy(&at[KFSW_PARAM_TABLES_ENTRY_HEADER + name_length], description, description_length);
	reply->packet->length += (uint16_t)need;
	reply->written++;
	return true;
}

static void serve_tables(csp_conn_t *connection, uint8_t from)
{
	struct table_reply reply = {.packet = csp_buffer_get(CSP_BUFFER_SIZE), .skip = from};

	if (reply.packet == NULL) {
		return;
	}
	reply.packet->data[0] = KFSW_PARAM_TABLES_VERSION;
	reply.packet->length = KFSW_PARAM_TABLES_HEADER;
	(void)kfsw_param_visit_tables(append_table, &reply);
	reply.packet->data[1] = reply.written;
	reply.packet->data[2] = reply.full ? 1U : 0U;
	csp_send(connection, reply.packet);
}

static void serve_lookup(csp_conn_t *connection, const csp_packet_t *request)
{
	char name[KFSW_PARAM_NAME_MAX + 1U];
	size_t length = request->length - 1U;
	const param_t *param;
	bool former = false;
	csp_packet_t *reply;

	if ((length == 0U) || (length > KFSW_PARAM_NAME_MAX)) {
		return;
	}
	memcpy(name, &request->data[1], length);
	name[length] = '\0';

	param = local_entry_by_name(name);
	if (param == NULL) {
		param = local_entry_by_former_name(name);
		former = (param != NULL);
	}
	reply = csp_buffer_get(CSP_BUFFER_SIZE);
	if (reply == NULL) {
		return;
	}
	reply->data[0] = KFSW_PARAM_LIST_LOOKUP_VERSION;
	reply->data[1] = (param == NULL) ? KFSW_PARAM_LIST_END : KFSW_PARAM_LIST_ITEM;
	reply->length = KFSW_PARAM_LIST_LOOKUP_HEADER;
	if (param != NULL) {
		param_transfer3_t *wire =
			(param_transfer3_t *)&reply->data[KFSW_PARAM_LIST_LOOKUP_HEADER];

		reply->length += encode_descriptor(param, (uint8_t *)wire);
		/* Answered under the name asked for, which the asking node checks;
		 * the wire ID it then uses is the same either way.
		 */
		if (former) {
			memset(wire->name, 0, sizeof(wire->name));
			memcpy(wire->name, name, MIN(length, sizeof(wire->name) - 1U));
		}
	}
	csp_send(connection, reply);
}

static void list_server(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		csp_conn_t *connection = csp_accept(&list_socket, CSP_MAX_DELAY);

		if (connection == NULL) {
			continue;
		}
		if ((csp_conn_flags(connection) & CSP_FRDP) != 0 &&
		    !IS_ENABLED(CONFIG_KFSW_PARAM_LIST_RDP)) {
			csp_close(connection);
			continue;
		}
		csp_packet_t *request = csp_read(connection, 0);

		if (request != NULL && request->length > 1U &&
		    request->data[0] == KFSW_PARAM_LIST_LOOKUP_VERSION) {
			serve_lookup(connection, request);
		} else if (request != NULL &&
			   ((request->length == KFSW_PARAM_LIST_REQUEST_SIZE &&
			     request->data[0] == KFSW_PARAM_LIST_INDEXED_VERSION) ||
			    (request->length == KFSW_PARAM_LIST_TABLE_REQUEST_SIZE &&
			     request->data[0] == KFSW_PARAM_LIST_TABLE_VERSION))) {
			serve_indexed_list(connection, request);
		} else if (request != NULL && request->length == 2U &&
			   request->data[0] == KFSW_PARAM_TABLES_VERSION) {
			serve_tables(connection, request->data[1]);
		} else if (request == NULL ||
			   (request->length == 1U && request->data[0] == KFSW_PARAM_LIST_VERSION)) {
			serve_list(connection);
		}
		if (request != NULL) {
			csp_buffer_free(request);
		}
		csp_close(connection);
	}
}

BUILD_ASSERT(IN_RANGE(CONFIG_KFSW_PARAM_LIST_PRIORITY, K_HIGHEST_APPLICATION_THREAD_PRIO,
		      K_LOWEST_APPLICATION_THREAD_PRIO),
	     "KFSW_PARAM_LIST_PRIORITY must be an application priority");
K_THREAD_DEFINE(kfsw_param_list_thread, CONFIG_KFSW_PARAM_LIST_STACK_SIZE, list_server, NULL, NULL,
		NULL, CONFIG_KFSW_PARAM_LIST_PRIORITY, 0, SYS_FOREVER_MS);

static int server_start(void)
{
	struct kfsw_csp_info csp_info;
	int result;

	if (!kfsw_param_is_initialized()) {
		return -EACCES;
	}
	if (server_started) {
		return 0;
	}
	if (CONFIG_KFSW_PARAM_PORT == CONFIG_KFSW_PARAM_LIST_PORT) {
		return -EINVAL;
	}

	(void)kfsw_csp_get_info(&csp_info);
	if (!csp_info.initialized) {
		return -EACCES;
	}
	result = register_local_parameters();
	if (result != 0) {
		return result;
	}

	local_list_crc = list_fingerprint(0U);
	memset(&list_socket, 0, sizeof(list_socket));
	list_socket.opts = KFSW_PARAM_LIST_SOCKET_OPTIONS;
	result = csp_listen(&list_socket, 4U);
	if (result != CSP_ERR_NONE) {
		(void)csp_socket_close(&list_socket);
		return -EIO;
	}
	result = csp_bind(&list_socket, CONFIG_KFSW_PARAM_LIST_PORT);
	if (result != CSP_ERR_NONE) {
		(void)csp_socket_close(&list_socket);
		return -EADDRINUSE;
	}
	result = csp_bind_callback(param_server_callback, CONFIG_KFSW_PARAM_PORT);
	if (result != CSP_ERR_NONE) {
		(void)csp_socket_close(&list_socket);
		return -EADDRINUSE;
	}

	k_thread_start(kfsw_param_list_thread);
	k_thread_start(kfsw_param_value_thread);
	server_started = true;
	return 0;
}

int kfsw_param_server_start(void)
{
	int result;

	k_mutex_lock(&server_start_lock, K_FOREVER);
	result = server_start();
	k_mutex_unlock(&server_start_lock);
	return result;
}

static int validate_remote_node(uint16_t node)
{
	struct kfsw_csp_info csp_info;

	(void)kfsw_csp_get_info(&csp_info);
	if (!kfsw_param_is_initialized() || !csp_info.initialized || !csp_info.router_running) {
		return -EACCES;
	}
	if (node == 0U || node == csp_info.address || node >= KFSW_CSP_BROADCAST_ADDRESS) {
		return -EINVAL;
	}
	return 0;
}

static atomic_t read_resends;

uint32_t kfsw_param_csp_read_resends(void)
{
	return (uint32_t)atomic_get(&read_resends);
}

static void count_read_resend(bool resend)
{
	atomic_val_t count = atomic_get(&read_resends);

	while (resend && (uint32_t)count != UINT32_MAX &&
	       !atomic_cas(&read_resends, count, count + 1)) {
		count = atomic_get(&read_resends);
	}
}

/*
 * How long one reply may take. Unless this is the last attempt, half of a short
 * budget is kept back: a wait as long as the budget leaves no time to ask again.
 */
static uint32_t reply_wait_ms(int64_t deadline, unsigned int attempt)
{
	uint32_t remaining = remaining_ms(deadline);
	uint32_t half = remaining / 2U;

	if (attempt + 1U < KFSW_PARAM_READ_MAX_ATTEMPTS && half >= KFSW_PARAM_READ_WAIT_MIN_MS) {
		remaining = half;
	}
	return MIN(remaining, (uint32_t)CONFIG_KFSW_PARAM_TIMEOUT_MS);
}

/*
 * One request to the list port and its reply, which the caller frees. A request
 * says exactly what it wants, so one that gets no reply is sent again: a single
 * lost packet must not cost a whole table. -ETIMEDOUT when none is answered.
 */
static int ask_list(uint16_t node, const uint8_t *request, uint16_t size, unsigned int attempts,
		    int64_t deadline, bool resend, csp_packet_t **reply)
{
	for (unsigned int attempt = 0U; attempt < attempts; attempt++) {
		uint32_t wait;
		csp_conn_t *connection;
		csp_packet_t *packet;

		if (remaining_ms(deadline) == 0U) {
			break;
		}
		connection = csp_connect(CSP_PRIO_NORM, node, CONFIG_KFSW_PARAM_LIST_PORT, 0,
					 (CSP_O_CRC32 | KFSW_CSP_AUTHENTICATED_CONNECTION));
		if (connection == NULL) {
			return -ECONNREFUSED;
		}
		packet = csp_buffer_get(size);
		if (packet == NULL) {
			csp_close(connection);
			return -ENOMEM;
		}
		memcpy(packet->data, request, size);
		packet->length = size;
		count_read_resend(resend || attempt != 0U);
		csp_send(connection, packet);
		wait = reply_wait_ms(deadline, attempt);
		*reply = wait == 0U ? NULL : csp_read(connection, wait);
		csp_close(connection);
		if (*reply != NULL) {
			return 0;
		}
	}
	return -ETIMEDOUT;
}

/* The libparam pool holds one remote node at a time. Its destructor resets the
 * whole pool, so every descriptor is unlinked before reuse. */
static uint16_t cached_node;
static bool cache_complete;
/* One bit for each table received whole, even if it was empty. */
static uint8_t cached_tables[32];
static const param_t *cached[CONFIG_KFSW_PARAM_REMOTE_POOL_SIZE];
static size_t cached_count;
/* Descriptors linked into the shared list so far. */
static size_t cached_linked;
/* Goes up when held descriptors are dropped, as their slots are then reused. */
static uint32_t cache_generation;

static void clear_remote_cache(void)
{
	for (size_t i = 0; i < cached_linked; i++) {
		param_list_remove_specific(cached[i], 0, 0);
	}
	if (cached_count != 0U) {
		param_list_destroy(cached[0]);
		cache_generation++;
	}
	cached_count = 0;
	cached_linked = 0;
	cache_complete = false;
	memset(cached_tables, 0, sizeof(cached_tables));
	cached_node = 0;
}

static bool table_cached(uint8_t table)
{
	return table != 0U && (cached_tables[table / 8U] & BIT(table % 8U)) != 0U;
}

/* Whether another table of this node can join the ones held. Descriptors of
 * the wanted table that came one at a time would look like duplicates.
 */
static bool can_join_cache(uint16_t node, uint8_t table)
{
	if (table == 0U || cached_node != node) {
		return false;
	}
	for (size_t i = 0; i < cached_count; i++) {
		if ((cached[i]->id >> 8) == table) {
			return false;
		}
	}
	return true;
}

static int validate_descriptor(const uint8_t *data, size_t size)
{
	const param_transfer3_t *wire = (const param_transfer3_t *)data;

	if (size < offsetof(param_transfer3_t, help) + 1U || size > sizeof(*wire) ||
	    wire->node != 0U || wire->size == 0U || wire->size == 255U ||
	    from_libparam_type(wire->type) == KFSW_PARAM_INVALID || wire->name[0] == '\0' ||
	    memchr(wire->name, '\0', sizeof(wire->name)) == NULL ||
	    strnlen(wire->name, sizeof(wire->name)) > KFSW_PARAM_NAME_MAX ||
	    memchr(wire->unit, '\0', sizeof(wire->unit)) == NULL || data[size - 1] != 0U) {
		return -EBADMSG;
	}
	return 0;
}

/* Add one validated descriptor to the cache and the shared list.
 */
static int stage_remote_descriptor(uint16_t node, param_transfer3_t *wire, const uint8_t *data,
				   int64_t deadline)
{
	const param_t *param;

	if (kfsw_param_table_lock_until(deadline) != 0) {
		return -ETIMEDOUT;
	}
	if (cached_node != node) {
		clear_remote_cache();
		cached_node = node;
	}
	if (cached_count >= ARRAY_SIZE(cached)) {
		kfsw_param_table_unlock();
		return -ENOSPC;
	}
	for (size_t i = 0; i < cached_count; i++) {
		if ((cached[i]->id == sys_get_be16(data)) ||
		    (strcmp(cached[i]->name, wire->name) == 0)) {
			kfsw_param_table_unlock();
			return -EEXIST;
		}
	}
	param = param_list_create_remote(sys_get_be16(data), node, wire->type,
					 sys_get_be32((uint8_t *)&wire->mask) | PM_REMOTE,
					 wire->size, wire->name, wire->unit, wire->help,
					 wire->storage_type);
	if (param == NULL) {
		kfsw_param_table_unlock();
		return -ENOSPC;
	}
	cached[cached_count++] = param;
	(void)param_list_add((param_t *)param);
	cached_linked = cached_count;
	kfsw_param_table_unlock();
	return 0;
}

/* Receive a list next to what the cache holds. A failed walk drops everything
 * only when it staged descriptors, as the pool cannot release them alone.
 */
static int receive_table(uint16_t node, uint8_t table, int64_t deadline, bool force, bool resend)
{
	uint32_t crc = 0;
	uint32_t received_crc = 0;
	uint16_t total = 0;
	int result = -EBADMSG;

	for (uint16_t index = 0; index <= CONFIG_KFSW_PARAM_REMOTE_POOL_SIZE; index++) {
		uint8_t request[KFSW_PARAM_LIST_TABLE_REQUEST_SIZE];
		uint16_t size = 0U;
		csp_packet_t *packet;

		request[size++] = table == 0U ? KFSW_PARAM_LIST_INDEXED_VERSION
					      : KFSW_PARAM_LIST_TABLE_VERSION;
		if (table != 0U) {
			request[size++] = table;
		}
		sys_put_be16(index, &request[size]);
		sys_put_be32(crc, &request[size + 2U]);
		size += 6U;
		/* A legacy peer ignores v7. Reserve time for v4 only before the
		 * first reply. Once the walk starts, never change protocol.
		 */
		bool probe = !force && table != 0U && index == 0U;

		result = ask_list(node, request, size, probe ? 2U : KFSW_PARAM_READ_MAX_ATTEMPTS,
				  deadline, resend, &packet);
		if (result != 0) {
			if (probe && result == -ETIMEDOUT) {
				result = -ENOTSUP;
			}
			break;
		}
		result = -EBADMSG;
		if (packet->length < KFSW_PARAM_LIST_REPLY_HEADER ||
		    packet->data[0] != (table == 0U ? KFSW_PARAM_LIST_INDEXED_VERSION
						    : KFSW_PARAM_LIST_TABLE_VERSION)) {
			csp_buffer_free(packet);
			break;
		}
		uint16_t offered = sys_get_be16(&packet->data[4]);
		uint32_t fingerprint = sys_get_be32(&packet->data[6]);
		uint8_t status = packet->data[1];

		if (index == 0U) {
			total = offered;
			crc = fingerprint;
		}
		if (sys_get_be16(&packet->data[2]) != index || offered != total ||
		    fingerprint != crc) {
			csp_buffer_free(packet);
			break;
		}
		if (status == KFSW_PARAM_LIST_END && index == total &&
		    packet->length == KFSW_PARAM_LIST_REPLY_HEADER && received_crc == crc) {
			csp_buffer_free(packet);
			if (kfsw_param_table_lock_until(deadline) != 0) {
				result = -ETIMEDOUT;
				break;
			}
			for (size_t i = cached_linked; i < cached_count; i++) {
				/* Node and ID/name uniqueness were checked before allocation. */
				(void)param_list_add((param_t *)cached[i]);
			}
			cached_linked = cached_count;
			cache_complete = table == 0U;
			cached_tables[table / 8U] |= BIT(table % 8U);
			kfsw_param_table_unlock();
			return 0;
		}
		uint8_t *data = &packet->data[KFSW_PARAM_LIST_REPLY_HEADER];

		size = packet->length - KFSW_PARAM_LIST_REPLY_HEADER;
		if (status != KFSW_PARAM_LIST_ITEM || index >= total ||
		    validate_descriptor(data, size) != 0 || (table != 0U && data[0] != table)) {
			csp_buffer_free(packet);
			break;
		}
		if (total > ARRAY_SIZE(cached) - cached_linked) {
			csp_buffer_free(packet);
			result = -ENOSPC;
			break;
		}
		received_crc = crc32_ieee_update(received_crc, data, size);
		param_transfer3_t *wire = (param_transfer3_t *)data;
		bool duplicate = false;

		for (size_t i = 0; i < cached_count; i++) {
			duplicate |= cached[i]->id == sys_get_be16(data) ||
				     strcmp(cached[i]->name, wire->name) == 0;
		}
		if (duplicate) {
			result = -EEXIST;
		} else {
			memset(data + size, 0, sizeof(*wire) - size);
			const param_t *param = param_list_create_remote(
				sys_get_be16(data), node, wire->type,
				sys_get_be32((uint8_t *)&wire->mask) | PM_REMOTE, wire->size,
				wire->name, wire->unit, wire->help, wire->storage_type);

			result = param == NULL ? -ENOSPC : 0;
			if (param != NULL) {
				cached[cached_count++] = param;
			}
		}
		csp_buffer_free(packet);
		if (result != 0) {
			break;
		}
	}
	if (cached_count != cached_linked || cached_count == 0U) {
		kfsw_param_table_lock();
		clear_remote_cache();
		kfsw_param_table_unlock();
	}
	return result == 0 ? -EBADMSG : result;
}

/* table zero asks for the whole node, anything else for that table alone. The
 * cache is only complete when the whole node was asked for.
 */
static int refresh_table(uint16_t node, uint8_t table, int64_t deadline, bool force, bool resend)
{
	int result = validate_remote_node(node);

	if (result != 0) {
		return result;
	}
	if (!force && cached_node == node && (cache_complete || table_cached(table))) {
		return 0;
	}
	bool joined = !force && can_join_cache(node, table);

	for (;;) {
		if (!joined) {
			if (kfsw_param_table_lock_until(deadline) != 0) {
				return -ETIMEDOUT;
			}
			clear_remote_cache();
			cached_node = node;
			kfsw_param_table_unlock();
		}
		result = receive_table(node, table, deadline, force, resend);
		if (!joined || (result != -ENOSPC && result != -EEXIST)) {
			return result == -EEXIST ? -EBADMSG : result;
		}
		/* No room beside the other tables, or one of them is out of date. */
		joined = false;
	}
}

int kfsw_param_remote_tables(uint16_t node, kfsw_param_table_visitor_t visitor, void *context)
{
	int64_t deadline = (int64_t)kfsw_time_monotonic_ms() + CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS;
	uint8_t from = 0U;
	int result = validate_remote_node(node);

	if (result != 0 || visitor == NULL) {
		return result != 0 ? result : -EINVAL;
	}

	/* One reply holds a handful of tables, so ask again from where it stopped
	 * until the node says there are no more.
	 */
	for (;;) {
		const uint8_t request[] = {KFSW_PARAM_TABLES_VERSION, from};
		csp_packet_t *packet;
		uint8_t count;
		bool more;
		size_t at;

		result = ask_list(node, request, sizeof(request), KFSW_PARAM_READ_MAX_ATTEMPTS,
				  deadline, false, &packet);
		if (result != 0) {
			/* An older node says nothing rather than refusing. */
			return (result == -ETIMEDOUT && from == 0U) ? -ENOTSUP : result;
		}
		if (packet->length < KFSW_PARAM_TABLES_HEADER ||
		    packet->data[0] != KFSW_PARAM_TABLES_VERSION) {
			csp_buffer_free(packet);
			return -EBADMSG;
		}
		count = packet->data[1];
		more = packet->data[2] != 0U;
		at = KFSW_PARAM_TABLES_HEADER;
		for (uint8_t i = 0; i < count; i++) {
			struct kfsw_param_table_info info;
			char name[KFSW_PARAM_NAME_MAX + 1U];
			char description[KFSW_PARAM_DESCRIPTION_MAX + 1U];
			size_t name_length;
			size_t description_length;

			if (at + KFSW_PARAM_TABLES_ENTRY_HEADER > packet->length) {
				csp_buffer_free(packet);
				return -EBADMSG;
			}
			name_length = packet->data[at + 3U];
			description_length = packet->data[at + 4U];
			if ((name_length > KFSW_PARAM_NAME_MAX) ||
			    (description_length >= sizeof(description)) ||
			    (at + KFSW_PARAM_TABLES_ENTRY_HEADER + name_length +
				     description_length >
			     packet->length)) {
				csp_buffer_free(packet);
				return -EBADMSG;
			}
			memcpy(name, &packet->data[at + KFSW_PARAM_TABLES_ENTRY_HEADER],
			       name_length);
			name[name_length] = '\0';
			memcpy(description,
			       &packet->data[at + KFSW_PARAM_TABLES_ENTRY_HEADER + name_length],
			       description_length);
			description[description_length] = '\0';
			info.id = packet->data[at];
			info.count = sys_get_be16(&packet->data[at + 1U]);
			info.name = name;
			info.description = description;
			at += KFSW_PARAM_TABLES_ENTRY_HEADER + name_length + description_length;
			if (!visitor(&info, context)) {
				csp_buffer_free(packet);
				return 0;
			}
		}
		csp_buffer_free(packet);
		if (!more) {
			return 0;
		}
		if (count == 0U) {
			/* No progress and more to come would loop forever. */
			return -EBADMSG;
		}
		from += count;
	}
}

int kfsw_param_remote_refresh(uint16_t node)
{
	int64_t deadline = (int64_t)kfsw_time_monotonic_ms() + CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS;
	int result = k_mutex_lock(&kfsw_param_remote_lock, K_MSEC(remaining_ms(deadline)));

	if (result != 0) {
		return -ETIMEDOUT;
	}
	result = refresh_table(node, 0U, deadline, true, false);
	k_mutex_unlock(&kfsw_param_remote_lock);
	return result;
}

static int decode_value(mpack_reader_t *reader, const param_t *param,
			struct kfsw_param_value *value)
{
	memset(value, 0, sizeof(*value));
	value->type = from_libparam_type(param->type);
	value->size = kfsw_param_scalar_size(value->type);
	if (value->size != 0U && param->array_size != 1U) {
		return -ENOTSUP;
	}
	switch (value->type) {
	case KFSW_PARAM_U8:
	case KFSW_PARAM_X8:
		value->scalar.u8 = mpack_expect_u8(reader);
		break;
	case KFSW_PARAM_U16:
	case KFSW_PARAM_X16:
		value->scalar.u16 = mpack_expect_u16(reader);
		break;
	case KFSW_PARAM_U32:
	case KFSW_PARAM_X32:
		value->scalar.u32 = mpack_expect_u32(reader);
		break;
	case KFSW_PARAM_U64:
	case KFSW_PARAM_X64:
		value->scalar.u64 = mpack_expect_u64(reader);
		break;
	case KFSW_PARAM_I8:
		value->scalar.i8 = mpack_expect_i8(reader);
		break;
	case KFSW_PARAM_I16:
		value->scalar.i16 = mpack_expect_i16(reader);
		break;
	case KFSW_PARAM_I32:
		value->scalar.i32 = mpack_expect_i32(reader);
		break;
	case KFSW_PARAM_I64:
		value->scalar.i64 = mpack_expect_i64(reader);
		break;
	case KFSW_PARAM_FLOAT:
		if (mpack_peek_tag(reader).type != mpack_type_float) {
			return -EBADMSG;
		}
		value->scalar.f32 = mpack_expect_float(reader);
		break;
	case KFSW_PARAM_DOUBLE:
		if (mpack_peek_tag(reader).type != mpack_type_double) {
			return -EBADMSG;
		}
		value->scalar.f64 = mpack_expect_double(reader);
		break;
	case KFSW_PARAM_STRING: {
		size_t size = mpack_expect_str(reader);

		if (size >= param->array_size || size >= sizeof(value->text)) {
			return -EBADMSG;
		}
		mpack_read_bytes(reader, value->text, size);
		mpack_done_str(reader);
		if (memchr(value->text, 0, size) != NULL) {
			return -EBADMSG;
		}
		value->size = size + 1;
		break;
	}
	case KFSW_PARAM_DATA: {
		size_t size = mpack_expect_bin(reader);

		if (size != param->array_size || size > sizeof(value->bytes)) {
			return -EBADMSG;
		}
		mpack_read_bytes(reader, (char *)value->bytes, size);
		mpack_done_bin(reader);
		value->size = size;
		break;
	}
	default:
		return -ENOTSUP;
	}
	return mpack_reader_error(reader) == mpack_ok ? 0 : -EBADMSG;
}

static void store_remote_value(const param_t *param, const struct kfsw_param_value *value)
{
	if (value->type == KFSW_PARAM_STRING) {
		/* libparam adds the terminator itself. */
		param_set_string(param, value->text, (int)(value->size - 1U));
	} else if (value->type == KFSW_PARAM_DATA) {
		param_set_data(param, value->bytes, (int)value->size);
	} else {
		param_set(param, 0, (void *)&value->scalar);
	}
}

static int decode_reply(uint16_t node, csp_packet_t *packet, const param_t *const *params,
			size_t count, struct kfsw_param_value *values, bool *seen)
{
	param_queue_t queue = {0};
	mpack_reader_t reader;

	param_queue_init(&queue, &packet->data[2], packet->length - 2, packet->length - 2,
			 PARAM_QUEUE_TYPE_SET, KFSW_PARAM_PROTOCOL_VERSION);
	mpack_reader_init_data(&reader, queue.buffer, queue.used);
	while (reader.data < reader.end) {
		struct kfsw_param_value value;
		csp_timestamp_t timestamp = {0};
		int offset = -1, id = 0, source = 0;
		/* Bit 10 is reserved. Check it before using the pinned ID decoder. */
		mpack_reader_t peek = reader;
		uint16_t header = be16toh(mpack_expect_u16(&peek));

		if (mpack_reader_error(&peek) != mpack_ok || (header & BIT(10)) != 0U ||
		    ((header & BIT(11)) != 0U && (header & BIT(13)) == 0U)) {
			return -EBADMSG;
		}
		param_deserialize_id(&reader, &id, &source, &timestamp, &offset, &queue);
		if (mpack_reader_error(&reader) != mpack_ok || offset > 0 || offset < -1 ||
		    (source != 0 && source != node)) {
			return -EBADMSG;
		}
		size_t index;

		for (index = 0; index < count && params[index]->id != id; index++) {
		}
		if (index == count || decode_value(&reader, params[index], &value) != 0) {
			return -EBADMSG;
		}
		for (; index < count; index++) {
			if (params[index]->id != id) {
				continue;
			}
			/* codechecker_false_positive [bugprone-suspicious-memory-comparison]
			 * decode_value() zeroes the whole value first.
			 */
			if (seen[index] && memcmp(&values[index], &value, sizeof(value)) != 0) {
				return -EBADMSG;
			}
			values[index] = value;
			seen[index] = true;
		}
	}
	return mpack_reader_error(&reader) == mpack_ok ? 0 : -EBADMSG;
}

static int pull_remote_batch(uint16_t node, const param_t *const *params, size_t count,
			     size_t *consumed, int64_t deadline, unsigned int attempt)
{
	static struct kfsw_param_value staged[KFSW_PARAM_REMOTE_BATCH_MAX];
	bool seen[KFSW_PARAM_REMOTE_BATCH_MAX] = {0};
	bool end_seen = false;
	csp_conn_t *connection;
	csp_packet_t *packet;
	param_queue_t queue = {0};
	size_t added = 0;
	int result = -ETIMEDOUT;

	*consumed = 0;
	packet = csp_buffer_get(PARAM_SERVER_MTU);
	if (packet == NULL) {
		return -ENOMEM;
	}
	packet->data[0] = PARAM_PULL_REQUEST_V2;
	packet->data[1] = 0;
	param_queue_init(&queue, &packet->data[2], PARAM_SERVER_MTU - 2, 0, PARAM_QUEUE_TYPE_GET,
			 KFSW_PARAM_PROTOCOL_VERSION);
	while (added < count && added < ARRAY_SIZE(staged)) {
		if (param_queue_add(&queue, params[added], -1, NULL) != 0) {
			break;
		}
		added++;
	}
	if (added == 0 || remaining_ms(deadline) == 0) {
		csp_buffer_free(packet);
		return added == 0 ? -EMSGSIZE : -ETIMEDOUT;
	}
	packet->length = queue.used + 2;
	connection = csp_connect(CSP_PRIO_NORM, node, CONFIG_KFSW_PARAM_PORT, 0,
				 (CSP_O_CRC32 | KFSW_CSP_AUTHENTICATED_CONNECTION));
	if (connection == NULL) {
		csp_buffer_free(packet);
		return -ECONNREFUSED;
	}
	count_read_resend(attempt != 0U);
	csp_send(connection, packet);
	for (size_t packets = 0; packets < KFSW_PARAM_REPLY_MAX_PACKETS; packets++) {
		uint32_t remaining = reply_wait_ms(deadline, attempt);

		packet = remaining == 0 ? NULL : csp_read(connection, remaining);
		if (packet == NULL) {
			result = -ETIMEDOUT;
			break;
		}
		if (packet->length < 2U || packet->data[0] != PARAM_PULL_RESPONSE_V2 ||
		    (packet->data[1] & ~PARAM_FLAG_END) != 0U) {
			csp_buffer_free(packet);
			result = -EBADMSG;
			break;
		}
		result = decode_reply(node, packet, params, added, staged, seen);
		end_seen = (packet->data[1] & PARAM_FLAG_END) != 0U;
		csp_buffer_free(packet);
		if (result != 0 || end_seen) {
			break;
		}
	}
	csp_close(connection);
	if (result == 0 && !end_seen) {
		result = -ETIMEDOUT;
	}
	for (size_t i = 0; result == 0 && i < added; i++) {
		if (!seen[i]) {
			result = -EBADMSG;
		}
	}
	if (result != 0) {
		return result;
	}
	if (kfsw_param_table_lock_until(deadline) != 0) {
		return -ETIMEDOUT;
	}
	for (size_t i = 0; i < added; i++) {
		store_remote_value(params[i], &staged[i]);
	}
	kfsw_param_table_unlock();
	*consumed = added;
	return 0;
}

static int push_remote(const param_t *param, uint16_t node, const struct kfsw_param_value *value,
		       const char *pin, int64_t deadline)
{
	csp_conn_t *connection;
	csp_packet_t *packet;
	param_queue_t queue;
	int result = -ETIMEDOUT;

	packet = csp_buffer_get(PARAM_SERVER_MTU);
	if (packet == NULL) {
		return -ENOMEM;
	}
	packet->data[0] = PARAM_PUSH_REQUEST_V2;
	packet->data[1] = KFSW_PARAM_PUSH_TELL;
	param_queue_init(&queue, &packet->data[2], PARAM_SERVER_MTU - 2, 0, PARAM_QUEUE_TYPE_SET,
			 KFSW_PARAM_PROTOCOL_VERSION);
	if (param_queue_add(&queue, param, -1,
			    (value->type == KFSW_PARAM_STRING || value->type == KFSW_PARAM_DATA)
				    ? (void *)value->bytes
				    : (void *)&value->scalar) != 0) {
		csp_buffer_free(packet);
		return -EMSGSIZE;
	}
	packet->length = queue.used + 2U;
	/* Other parameters need no PIN, so it does not travel with them. */
	if (pin != NULL && (param->mask & KFSW_PARAM_FLAG_ACTIVATION) != 0U) {
		if (packet->length + KFSW_AUTHORITY_PIN_SIZE > PARAM_SERVER_MTU) {
			csp_buffer_free(packet);
			return -EMSGSIZE;
		}
		packet->data[1] |= KFSW_PARAM_PUSH_PIN;
		memcpy(&packet->data[packet->length], pin, KFSW_AUTHORITY_PIN_SIZE);
		packet->length += KFSW_AUTHORITY_PIN_SIZE;
	}

	connection = csp_connect(CSP_PRIO_NORM, node, CONFIG_KFSW_PARAM_PORT, 0,
				 (CSP_O_CRC32 | KFSW_CSP_AUTHENTICATED_CONNECTION));
	if (connection == NULL) {
		csp_buffer_free(packet);
		return -ECONNREFUSED;
	}
	csp_send(connection, packet);
	uint32_t remaining = MIN(remaining_ms(deadline), CONFIG_KFSW_PARAM_TIMEOUT_MS);

	packet = remaining == 0 ? NULL : csp_read(connection, remaining);
	if (packet != NULL) {
		result = -EBADMSG;
		if (packet->length == 2U && packet->data[0] == PARAM_PUSH_RESPONSE) {
			switch (packet->data[1]) {
			case KFSW_PARAM_PUSH_DENIED:
				result = -EPERM;
				break;
			case KFSW_PARAM_PUSH_REFUSED:
				result = -ERANGE;
				break;
			case PARAM_FLAG_END:
				result = 0;
				break;
			default:
				break;
			}
		}
		csp_buffer_free(packet);
	}
	(void)csp_close(connection);
	return result;
}

/* Callers hold the remote lock until names, reads and callbacks finish. */
/* The descriptor already held for this wire ID, when a lookup by a former name
 * answers with a parameter the cache knows under its current one.
 */
static bool cached_with_id(uint16_t node, uint16_t id, const param_t **found)
{
	if (cached_node != node) {
		return false;
	}
	for (size_t i = 0; i < cached_count; i++) {
		if (cached[i]->id == id) {
			*found = cached[i];
			return true;
		}
	}
	return false;
}

/* Fetch one descriptor.
 *
 * Returns -ENOTSUP when the node doesn't answer the lookup, so the caller can
 * fall back to the list.
 */
static int lookup_remote(uint16_t node, const char *name, int64_t deadline, bool resend,
			 const param_t **found)
{
	size_t length = strlen(name);
	uint8_t request[1U + KFSW_PARAM_NAME_MAX];
	csp_packet_t *packet;
	int result;

	if ((length == 0U) || (length > KFSW_PARAM_NAME_MAX)) {
		return -EINVAL;
	}
	result = validate_remote_node(node);
	if (result != 0) {
		return result;
	}

	if (remaining_ms(deadline) == 0U) {
		return -ETIMEDOUT;
	}
	request[0] = KFSW_PARAM_LIST_LOOKUP_VERSION;
	/* codechecker_false_positive [bugprone-not-null-terminated-result]
	 * the request is sent with its length, not as a string.
	 */
	memcpy(&request[1], name, length);
	/* Asked twice only, so the fallback below still has time. */
	result = ask_list(node, request, (uint16_t)(1U + length), 2U, deadline, resend, &packet);
	if (result != 0) {
		/* No answer: an older node without lookup support. */
		return result == -ETIMEDOUT ? -ENOTSUP : result;
	}

	result = -EBADMSG;
	if ((packet->length >= KFSW_PARAM_LIST_LOOKUP_HEADER) &&
	    (packet->data[0] == KFSW_PARAM_LIST_LOOKUP_VERSION)) {
		if (packet->data[1] == KFSW_PARAM_LIST_END) {
			result = -ENOENT;
		} else if (packet->data[1] == KFSW_PARAM_LIST_ITEM) {
			uint8_t *data = &packet->data[KFSW_PARAM_LIST_LOOKUP_HEADER];
			size_t size = packet->length - KFSW_PARAM_LIST_LOOKUP_HEADER;

			result = validate_descriptor(data, size);
			if (result == 0) {
				param_transfer3_t *wire = (param_transfer3_t *)data;

				if (strcmp(wire->name, name) != 0) {
					result = -EBADMSG;
				} else if (cached_with_id(node, sys_get_be16(data), found)) {
					/* A former name of a parameter already held. */
					result = 0;
				} else {
					memset(data + size, 0, sizeof(*wire) - size);
					result =
						stage_remote_descriptor(node, wire, data, deadline);
					if (result == 0) {
						*found = cached[cached_count - 1U];
					}
				}
			}
		}
	}
	csp_buffer_free(packet);
	return result;
}

static int find_remote(uint16_t node, const char *name, const param_t **found, int64_t deadline,
		       bool resend)
{
	int result;

	/* A descriptor already held answers without a packet at all. */
	if (cached_node == node) {
		for (size_t i = 0; i < cached_count; i++) {
			if (strcmp(cached[i]->name, name) == 0) {
				*found = cached[i];
				return 0;
			}
		}
	}

	/* Asked even when the whole list is held: it leaves out former names. */
	result = lookup_remote(node, name, deadline, resend, found);
	if (result == 0) {
		return 0;
	}
	if (result != -ENOTSUP) {
		return result;
	}
	if (cached_node == node && cache_complete) {
		return -ENOENT;
	}

	/* The node does not serve lookups. Walk its list, as before. */
	result = refresh_table(node, 0U, deadline, false, resend);
	if (result != 0) {
		return result;
	}
	for (size_t i = 0; i < cached_count; i++) {
		if (strcmp(cached[i]->name, name) == 0) {
			*found = cached[i];
			return 0;
		}
	}
	return -ENOENT;
}

/*
 * Find the descriptor of every name. Fetching the list and making room both
 * drop the descriptors found so far, so the names are then gone through again,
 * which takes no packet for those now held.
 */
static int find_remote_all(uint16_t node, const char *const *names, size_t count,
			   const param_t **found, int64_t deadline, bool resend)
{
	for (unsigned int pass = 0U; pass < 3U; pass++) {
		const uint32_t generation = cache_generation;
		int result = 0;

		for (size_t index = 0U; index < count && result == 0; index++) {
			result = names[index] == NULL
					 ? -EINVAL
					 : find_remote(node, names[index], &found[index], deadline,
						       resend);
		}
		/* A list too large for an empty cache cannot fit on a retry. */
		if (result == -ENOSPC && pass == 0U && cached_count != 0U) {
			if (kfsw_param_table_lock_until(deadline) != 0) {
				return -ETIMEDOUT;
			}
			clear_remote_cache();
			kfsw_param_table_unlock();
			continue;
		}
		if (result != 0 || generation == cache_generation) {
			return result;
		}
	}
	return -ETIMEDOUT;
}

static int get_many(uint16_t node, const char *const *names, size_t count,
		    struct kfsw_param_value *values, int64_t deadline, unsigned int attempt)
{
	size_t done = 0U;

	if ((names == NULL) || (values == NULL)) {
		return -EINVAL;
	}

	while (done < count) {
		const param_t *window[KFSW_PARAM_REMOTE_BATCH_MAX];
		size_t window_count = MIN(count - done, ARRAY_SIZE(window));
		size_t pulled = 0U;
		size_t index;
		int result;

		/* Resolve every name before requesting anything. */
		result = find_remote_all(node, &names[done], window_count, window, deadline,
					 attempt != 0U);
		if (result != 0) {
			return result;
		}

		while (pulled < window_count) {
			size_t consumed = 0U;

			result = pull_remote_batch(node, &window[pulled], window_count - pulled,
						   &consumed, deadline, attempt);
			if (result != 0) {
				return result;
			}
			pulled += consumed;
		}

		if (kfsw_param_table_lock_until(deadline) != 0) {
			return -ETIMEDOUT;
		}
		for (index = 0U; index < window_count; index++) {
			result = read_scalar(window[index], &values[done + index]);
			if (result != 0) {
				break;
			}
		}
		kfsw_param_table_unlock();
		if (result != 0) {
			return result;
		}
		done += window_count;
	}
	return 0;
}

static int set_remote(uint16_t node, const char *name, const struct kfsw_param_value *value,
		      const char *pin, int64_t deadline)
{
	const param_t *param;
	int result;

	if ((name == NULL) || (value == NULL)) {
		return -EINVAL;
	}
	result = find_remote_all(node, &name, 1U, &param, deadline, false);
	if (result != 0) {
		return result;
	}

	if (kfsw_param_table_lock_until(deadline) != 0) {
		return -ETIMEDOUT;
	}
	if (param == NULL) {
		result = -ENOENT;
	} else if ((param->mask & PM_READONLY) != 0U) {
		result = -EACCES;
	} else {
		result = kfsw_param_check_size(from_libparam_type(param->type), param->array_size,
					       value);
	}
	kfsw_param_table_unlock();
	if (result != 0) {
		return result;
	}

	result = push_remote(param, node, value, pin, deadline);
	if (result == 0) {
		if (kfsw_param_table_lock_until(deadline) != 0) {
			return -ETIMEDOUT;
		}
		store_remote_value(param, value);
		kfsw_param_table_unlock();
	}
	return result;
}

static int visit_remote(uint16_t node, uint8_t table, kfsw_param_visitor_t visitor, void *context,
			int64_t deadline, bool force)
{
	struct kfsw_param_info info;
	uint16_t previous_id = 0U;
	bool emitted = false;
	int result;

	if (visitor == NULL) {
		return -EINVAL;
	}
	result = refresh_table(node, table, deadline, force, false);
	if (result == -ENOTSUP && !force && table != 0U) {
		result = refresh_table(node, 0U, deadline, false, false);
		if (result == -ENOSPC) {
			/* The silence may be a lost packet, so this is not final. */
			result = -EAGAIN;
		}
	}
	if (result != 0) {
		return result;
	}

	/* Print in ID order. The cache is in registration order, so pick the next
	 * smallest ID on each pass.
	 */

	for (;;) {
		if (remaining_ms(deadline) == 0) {
			return -ETIMEDOUT;
		}
		const param_t *next = NULL;

		for (size_t i = 0; i < cached_count; i++) {
			const param_t *param = cached[i];

			if ((table != 0U && (param->id >> 8) != table) ||
			    (emitted && param->id <= previous_id)) {
				continue;
			}
			if (next == NULL || param->id < next->id) {
				next = param;
			}
		}
		if (next == NULL) {
			break;
		}

		previous_id = next->id;
		emitted = true;
		fill_info(next, &info);
		if (!visitor(&info, context)) {
			break;
		}
	}

	return 0;
}

int kfsw_param_remote_get_many_until(uint16_t node, const char *const *names, size_t count,
				     struct kfsw_param_value *values, int64_t deadline)
{
	if (remaining_ms(deadline) == 0 ||
	    k_mutex_lock(&kfsw_param_remote_lock, K_MSEC(remaining_ms(deadline))) != 0) {
		return -ETIMEDOUT;
	}
	int result = -ETIMEDOUT;

	for (unsigned int attempt = 0U; attempt < KFSW_PARAM_READ_MAX_ATTEMPTS; attempt++) {
		if (remaining_ms(deadline) == 0U) {
			break;
		}
		result = get_many(node, names, count, values, deadline, attempt);
		if (result != -ETIMEDOUT) {
			break;
		}
	}

	k_mutex_unlock(&kfsw_param_remote_lock);
	return result;
}

int kfsw_param_remote_get_many(uint16_t node, const char *const *names, size_t count,
			       struct kfsw_param_value *values)
{
	return kfsw_param_remote_get_many_until(node, names, count, values,
						(int64_t)kfsw_time_monotonic_ms() +
							CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS +
							CONFIG_KFSW_PARAM_TIMEOUT_MS);
}

int kfsw_param_remote_get(uint16_t node, const char *name, struct kfsw_param_value *value)
{
	return kfsw_param_remote_get_many(node, &name, 1, value);
}

int kfsw_param_remote_set(uint16_t node, const char *name, const struct kfsw_param_value *value)
{
	return kfsw_param_remote_set_pin(node, name, value, NULL);
}

int kfsw_param_remote_set_pin(uint16_t node, const char *name, const struct kfsw_param_value *value,
			      const char *pin)
{
	if (pin != NULL && strlen(pin) != KFSW_AUTHORITY_PIN_SIZE) {
		return -EINVAL;
	}

	int64_t deadline = (int64_t)kfsw_time_monotonic_ms() + CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS +
			   CONFIG_KFSW_PARAM_TIMEOUT_MS;
	if (k_mutex_lock(&kfsw_param_remote_lock, K_MSEC(remaining_ms(deadline))) != 0) {
		return -ETIMEDOUT;
	}
	int result = set_remote(node, name, value, pin, deadline);

	k_mutex_unlock(&kfsw_param_remote_lock);
	return result;
}

static int visit_until(uint16_t node, uint8_t table, kfsw_param_visitor_t visitor, void *context,
		       int64_t deadline, bool force)
{
	if (remaining_ms(deadline) == 0 ||
	    k_mutex_lock(&kfsw_param_remote_lock, K_MSEC(remaining_ms(deadline))) != 0) {
		return -ETIMEDOUT;
	}
	int result = visit_remote(node, table, visitor, context, deadline, force);

	k_mutex_unlock(&kfsw_param_remote_lock);
	return result;
}

int kfsw_param_remote_visit_until(uint16_t node, kfsw_param_visitor_t visitor, void *context,
				  int64_t deadline)
{
	return visit_until(node, 0U, visitor, context, deadline, false);
}

int kfsw_param_remote_visit_table_until(uint16_t node, uint8_t table, kfsw_param_visitor_t visitor,
					void *context, int64_t deadline)
{
	return table == 0U ? -EINVAL : visit_until(node, table, visitor, context, deadline, false);
}

int kfsw_param_remote_visit(uint16_t node, kfsw_param_visitor_t visitor, void *context)
{
	return kfsw_param_remote_visit_until(node, visitor, context,
					     (int64_t)kfsw_time_monotonic_ms() +
						     CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS);
}

int kfsw_param_remote_visit_table(uint16_t node, uint8_t table, kfsw_param_visitor_t visitor,
				  void *context)
{
	int64_t deadline = (int64_t)kfsw_time_monotonic_ms() + CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS;

	return table == 0U ? -EINVAL : visit_until(node, table, visitor, context, deadline, true);
}
