#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <kfsw/platform/time.h>

#include <csp/csp.h>
#include <csp/csp_buffer.h>

#include <kfsw/comms/csp.h>

#if CONFIG_KFSW_HEALTH
#include <kfsw/services/health.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_COMMAND
#include <kfsw/services/log.h>
#endif

#include "command_admission.h"
#include "command_internal.h"
#if CONFIG_KFSW_COMMAND_RETRY
#include "command_retry.h"
static struct kfsw_command_retry_cache retry_cache;
#endif

/* Remote commands: one request per connection, handlers run on this thread. */

#define KFSW_COMMAND_POLL_MS 100U

BUILD_ASSERT(KFSW_COMMAND_RETRY_HEADER_SIZE + KFSW_COMMAND_MAX_PAYLOAD_SIZE <= CSP_BUFFER_SIZE,
	     "One command message must fit in one CSP packet");

static csp_socket_t command_socket;
static atomic_t server_started;
static bool thread_started;

#if CONFIG_KFSW_HEALTH
#if defined(CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS) && CONFIG_KFSW_HK
/* The slowest handler: hk_define waits 20 s for another definition, then lists
 * the parameters of up to ten nodes.
 */
BUILD_ASSERT(CONFIG_KFSW_COMMAND_HEALTH_DEADLINE_MS >
		     20000 + 10 * CONFIG_KFSW_PARAM_LIST_TIMEOUT_MS,
	     "Raise KFSW_COMMAND_HEALTH_DEADLINE_MS with KFSW_PARAM_LIST_TIMEOUT_MS");
#endif

static uint8_t health_handle;
static bool health_watching;

/* A full table must not cost the node its commands. */
static void watch_server(void)
{
	int result = kfsw_health_register("command", CONFIG_KFSW_COMMAND_HEALTH_DEADLINE_MS,
					  &health_handle);

	health_watching = result == 0;
	if (result != 0) {
		kfsw_log_warning("Command server is not watched by health: %d", result);
	}
}
#endif

/* Between any two of these there is one bounded wait or one handler. */
static void report_progress(void)
{
#if CONFIG_KFSW_HEALTH
	if (health_watching) {
		(void)kfsw_health_report(health_handle);
	}
#endif
}

static void send_result(csp_conn_t *connection, const struct kfsw_command_message *request,
			uint64_t token, const struct kfsw_command_result *result)
{
	uint8_t buffer[KFSW_COMMAND_RETRY_HEADER_SIZE + KFSW_COMMAND_MAX_PAYLOAD_SIZE];
	struct kfsw_command_message message = {
		.version = request->version,
		.token = token,
		.opcode = (request->opcode == KFSW_COMMAND_OP_PREPARE) ? KFSW_COMMAND_OP_TICKET
								       : KFSW_COMMAND_OP_RESULT,
		.status = (uint8_t)result->status,
		.command_id = request->command_id,
		.request_id = request->request_id,
	};
	csp_packet_t *packet;
	size_t detail_size;
	size_t encoded_size;

	report_progress();
	detail_size = strnlen(result->detail, sizeof(result->detail));
	message.payload_size = (uint16_t)detail_size;
	message.payload = (const uint8_t *)result->detail;

	if (kfsw_command_protocol_encode(buffer, sizeof(buffer), &message, &encoded_size) != 0) {
		return;
	}
	packet = csp_buffer_get(encoded_size);
	if (packet == NULL) {
		return;
	}
	memcpy(packet->data, buffer, encoded_size);
	packet->length = encoded_size;
	/* csp_send() frees the packet, even when sending fails. */
	csp_send(connection, packet);
}

static void serve_request(csp_conn_t *connection, uint16_t source_node)
{
	char text_storage[KFSW_COMMAND_MAX_ARGS][KFSW_COMMAND_MAX_TEXT_SIZE + 1U];
	struct kfsw_command_arg args[KFSW_COMMAND_MAX_ARGS];
	struct kfsw_command_message request = {0};
	struct kfsw_command_result result;
	struct kfsw_command_source source = {
		.node = source_node,
		.via_csp = true,
		/* Link protection does not provide a command-level identity here. */
		.authenticated = false,
	};
	csp_packet_t *packet;
	int decoded;

	packet = csp_read(connection, kfsw_command_get_timeout_ms());
	if (packet == NULL) {
		return;
	}
	report_progress();

	source.interface = kfsw_csp_packet_ingress(packet);
	source.authenticated = (packet->id.flags & CSP_FHMAC) != 0U;
	memset(&result, 0, sizeof(result));
	if (kfsw_command_protocol_decode(packet->data, packet->length, &request) != 0) {
		result.status = KFSW_COMMAND_INVALID_ARGUMENT;
		csp_buffer_free(packet);
		memset(&request, 0, sizeof(request));
		send_result(connection, &request, 0U, &result);
		return;
	}
	if (request.version == 2U) {
		uint64_t token = request.token;
#if CONFIG_KFSW_COMMAND_RETRY
		uint64_t fresh = 0U;

		if (request.opcode == KFSW_COMMAND_OP_PREPARE) {
			(void)kfsw_command_retry_random(&fresh);
		}
		kfsw_command_retry_dispatch(&retry_cache, &source, &request, fresh,
					    (int64_t)kfsw_time_monotonic_ms(), &token, &result);
#else
		result.status = KFSW_COMMAND_UNAVAILABLE;
#endif
		csp_buffer_free(packet);
		send_result(connection, &request, token, &result);
		return;
	}
	if ((request.opcode != KFSW_COMMAND_OP_REQUEST) || (request.status != 0U)) {
		result.status = KFSW_COMMAND_INVALID_ARGUMENT;
		csp_buffer_free(packet);
		send_result(connection, &request, request.token, &result);
		return;
	}

	decoded = kfsw_command_decode_args(&request, args, ARRAY_SIZE(args), text_storage);
	if (decoded < 0) {
		result.status = KFSW_COMMAND_INVALID_ARGUMENT;
		csp_buffer_free(packet);
		send_result(connection, &request, request.token, &result);
		return;
	}

	(void)kfsw_command_invoke_id(request.command_id, args, (size_t)decoded, &source, &result);

	/* Arguments were copied to text_storage, so the packet can be freed now. */
	csp_buffer_free(packet);
	send_result(connection, &request, request.token, &result);
}

static void command_server(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	for (;;) {
		csp_conn_t *connection;

		report_progress();
		if (atomic_get(&server_started) == 0) {
			k_sleep(K_MSEC(KFSW_COMMAND_POLL_MS));
			continue;
		}
		connection = csp_accept(&command_socket, KFSW_COMMAND_POLL_MS);
		if (connection == NULL) {
			continue;
		}
		serve_request(connection, csp_conn_src(connection));
		(void)csp_close(connection);
	}
}

BUILD_ASSERT(IN_RANGE(CONFIG_KFSW_COMMAND_SERVER_PRIORITY, K_HIGHEST_APPLICATION_THREAD_PRIO,
		      K_LOWEST_APPLICATION_THREAD_PRIO),
	     "KFSW_COMMAND_SERVER_PRIORITY must be an application priority");
K_THREAD_DEFINE(kfsw_command_server_thread, CONFIG_KFSW_COMMAND_SERVER_STACK_SIZE, command_server,
		NULL, NULL, NULL, CONFIG_KFSW_COMMAND_SERVER_PRIORITY, 0, SYS_FOREVER_MS);

int kfsw_command_server_start(void)
{
	struct kfsw_csp_info csp_info;
	int result;

	if (!kfsw_command_is_initialized()) {
		return -EACCES;
	}
	if (atomic_get(&server_started) != 0) {
		return 0;
	}
	(void)kfsw_csp_get_info(&csp_info);
	if (!csp_info.initialized || !csp_info.router_running) {
		return -EACCES;
	}

	memset(&command_socket, 0, sizeof(command_socket));
	command_socket.opts = CSP_SO_CRC32REQ | KFSW_CSP_AUTHENTICATED_SOCKET;
	result = csp_listen(&command_socket, 1U);
	if (result != CSP_ERR_NONE) {
		(void)csp_socket_close(&command_socket);
		return -EIO;
	}
	result = csp_bind(&command_socket, CONFIG_KFSW_COMMAND_CSP_PORT);
	if (result != CSP_ERR_NONE) {
		(void)csp_socket_close(&command_socket);
		return -EADDRINUSE;
	}
	atomic_set(&server_started, 1);
	if (!thread_started) {
#if CONFIG_KFSW_HEALTH
		watch_server();
#endif
		k_thread_start(kfsw_command_server_thread);
		thread_started = true;
	}
	return 0;
}

/* Serializes the single client workspace. */
K_MUTEX_DEFINE(command_client_lock);

static int receive_result(csp_conn_t *connection, uint32_t timeout_ms,
			  const struct kfsw_command_message *request, uint64_t *token,
			  struct kfsw_command_result *result)
{
	struct kfsw_command_message response;
	csp_packet_t *packet;
	size_t detail_size;

	packet = csp_read(connection, timeout_ms);
	if (packet == NULL) {
		return -ETIMEDOUT;
	}
	if (kfsw_command_protocol_decode(packet->data, packet->length, &response) != 0) {
		csp_buffer_free(packet);
		return -EBADMSG;
	}
	uint8_t opcode = (request->opcode == KFSW_COMMAND_OP_PREPARE) ? KFSW_COMMAND_OP_TICKET
								      : KFSW_COMMAND_OP_RESULT;
	uint8_t version = request->version ? request->version : 1U;

	if ((response.version != version) || (response.opcode != opcode) ||
	    (response.command_id != request->command_id) ||
	    (response.request_id != request->request_id) || (response.arg_count != 0U) ||
	    (response.status > KFSW_COMMAND_OUTCOME_UNKNOWN) ||
	    ((version == 2U) &&
	     ((response.token == 0U) || ((request->opcode == KFSW_COMMAND_OP_EXECUTE) &&
					 (response.token != request->token))))) {
		csp_buffer_free(packet);
		return -EBADMSG;
	}

	*token = response.token;
	result->status = (enum kfsw_command_status)response.status;
	detail_size = MIN((size_t)response.payload_size, sizeof(result->detail) - 1U);
	memcpy(result->detail, response.payload, detail_size);
	result->detail[detail_size] = '\0';
	csp_buffer_free(packet);
	return 0;
}

static int exchange(uint16_t node, uint32_t timeout_ms, const struct kfsw_command_message *request,
		    const uint8_t *buffer, size_t size, uint64_t *token,
		    struct kfsw_command_result *result, bool *execution_sent,
		    struct kfsw_command_window *window)
{
	int32_t budget = kfsw_command_budget_ms(window, *execution_sent);
	csp_conn_t *connection;
	csp_packet_t *packet;
	int outcome;

	if (budget < 0) {
		return -ETIME;
	}
	connection = csp_connect(CSP_PRIO_NORM, node, CONFIG_KFSW_COMMAND_CSP_PORT,
				 MIN(timeout_ms, (uint32_t)budget),
				 (CSP_O_CRC32 | KFSW_CSP_AUTHENTICATED_CONNECTION));
	if (connection == NULL) {
		outcome = -ECONNREFUSED;
		goto done;
	}
	packet = csp_buffer_get(size);
	if (packet == NULL) {
		outcome = -ENOMEM;
		goto done;
	}
	memcpy(packet->data, buffer, size);
	packet->length = size;
	if (kfsw_command_budget_ms(window, *execution_sent) < 0) {
		csp_buffer_free(packet);
		(void)csp_close(connection);
		return -ETIME;
	}
	csp_send(connection, packet);
	if (request->opcode == KFSW_COMMAND_OP_PREPARE) {
		budget = kfsw_command_budget_ms(window, false);
		if (budget < 0) {
			(void)csp_close(connection);
			return -ETIME;
		}
		timeout_ms = MIN(timeout_ms, (uint32_t)budget);
	} else {
		/* Preserve the full reply timeout after handing execution to CSP. */
		*execution_sent = true;
	}
	outcome = receive_result(connection, timeout_ms, request, token, result);
done:
	if (connection != NULL) {
		(void)csp_close(connection);
	}
	/* A failed connection or allocation can also outlast the window. */
	if (!*execution_sent && (kfsw_command_budget_ms(window, false) < 0)) {
		return -ETIME;
	}
	return outcome;
}

int kfsw_command_invoke_remote_window(uint16_t node, const char *name,
				      const struct kfsw_command_arg *args, size_t arg_count,
				      bool retry, struct kfsw_command_result *result,
				      struct kfsw_command_window *window)
{
	static uint16_t next_request_id;
	static uint8_t payload[KFSW_COMMAND_MAX_PAYLOAD_SIZE];
	uint8_t buffer[KFSW_COMMAND_RETRY_HEADER_SIZE + KFSW_COMMAND_MAX_PAYLOAD_SIZE];
	struct kfsw_command_message request = {.opcode = KFSW_COMMAND_OP_REQUEST};
	struct kfsw_csp_info csp_info;
	uint64_t token = 0U;
	uint32_t timeout_ms;
	size_t encoded_size;
	int outcome;
	struct kfsw_command_info info;
	bool irreversible = false;
	bool execution_sent = false;

	if ((name == NULL) || (result == NULL) || (node == 0U) ||
	    (node >= KFSW_CSP_BROADCAST_ADDRESS)) {
		return -EINVAL;
	}
	(void)kfsw_csp_get_info(&csp_info);
	if (node == csp_info.address) {
		return kfsw_command_invoke_window(name, args, arg_count, result, window);
	}
	if (!csp_info.initialized || !csp_info.router_running) {
		return -EACCES;
	}
	memset(result, 0, sizeof(*result));
	result->status = KFSW_COMMAND_UNAVAILABLE;
	outcome = kfsw_command_admission_lock(&command_client_lock, K_FOREVER, window);
	if (outcome != 0) {
		return outcome;
	}
	/* A client wait can consume the whole window before ticket preparation. */
	if (kfsw_command_budget_ms(window, false) < 0) {
		outcome = -ETIME;
		goto done;
	}
	/* Keep the same timeout through PREPARE, EXECUTE and any retries. */
	timeout_ms = kfsw_command_get_timeout_ms();
	outcome = kfsw_command_lookup_id(name, &request.command_id);
	if (outcome == 0) {
		outcome = kfsw_command_encode_args(args, arg_count, payload, sizeof(payload),
						   &request.payload_size);
	}
	if (outcome != 0) {
		goto done;
	}
	irreversible = kfsw_command_is_irreversible(request.command_id, &info);
	request.request_id = ++next_request_id;
	request.arg_count = (uint8_t)arg_count;
	request.payload = payload;
	if (retry) {
#if CONFIG_KFSW_COMMAND_RETRY
		outcome = kfsw_command_retry_random(&request.token);
#else
		outcome = -ENOTSUP;
#endif
		if (outcome != 0) {
			goto done;
		}
		request.version = 2U;
		request.opcode = KFSW_COMMAND_OP_PREPARE;
	}
	for (unsigned int phase = 0U; phase < (retry ? 2U : 1U); phase++) {
		outcome = kfsw_command_protocol_encode(buffer, sizeof(buffer), &request,
						       &encoded_size);
		if (outcome != 0) {
			break;
		}
		unsigned int attempts =
			(retry && !(irreversible && request.opcode == KFSW_COMMAND_OP_EXECUTE))
				? 3U
				: 1U;
		for (unsigned int attempt = 0U; attempt < attempts; attempt++) {
			outcome = exchange(node, timeout_ms, &request, buffer, encoded_size, &token,
					   result, &execution_sent, window);
			if ((outcome != -ETIMEDOUT) && (outcome != -ECONNREFUSED)) {
				break;
			}
		}
		if ((outcome != 0) || (result->status != KFSW_COMMAND_OK)) {
			break;
		}
		request.opcode = KFSW_COMMAND_OP_EXECUTE;
		request.token = token;
	}
done:
	if (execution_sent && (outcome == -ETIME)) {
		/* The previous execution went unanswered. Only the retry expired. */
		outcome = -ETIMEDOUT;
	}
	result->request_id = request.request_id;
	result->ticket = (request.version == 2U && request.opcode != KFSW_COMMAND_OP_PREPARE)
				 ? request.token
				 : 0U;
	if (outcome != 0) {
		/* Not the status of a granted ticket, which is OK. */
		result->status = KFSW_COMMAND_UNAVAILABLE;
	}
	if (irreversible && outcome != 0 && execution_sent) {
		result->status = KFSW_COMMAND_OUTCOME_UNKNOWN;
		(void)snprintf(result->detail, sizeof(result->detail),
			       "request=%u ticket=%016llx; reconcile, do not retry",
			       request.request_id, (unsigned long long)request.token);
	}
	k_mutex_unlock(&command_client_lock);
	return outcome;
}

int kfsw_command_invoke_remote(uint16_t node, const char *name, const struct kfsw_command_arg *args,
			       size_t arg_count, struct kfsw_command_result *result)
{
	return kfsw_command_invoke_remote_window(node, name, args, arg_count, false, result, NULL);
}

int kfsw_command_invoke_remote_retry(uint16_t node, const char *name,
				     const struct kfsw_command_arg *args, size_t arg_count,
				     struct kfsw_command_result *result)
{
	return kfsw_command_invoke_remote_window(node, name, args, arg_count, true, result, NULL);
}
