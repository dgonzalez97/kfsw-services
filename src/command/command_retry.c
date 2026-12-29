#include <errno.h>
#include <string.h>

#include <zephyr/random/random.h>
#include <zephyr/sys/util.h>

#include "command_retry.h"

int kfsw_command_retry_random(uint64_t *value)
{
#if CONFIG_CSPRNG_ENABLED
	int result = sys_csrand_get(value, sizeof(*value));

	if (result != 0) {
		*value = 0U;
		return result;
	}
	return (*value == 0U) ? -EIO : 0;
#else
	*value = 0U;
	return -ENOTSUP;
#endif
}

static bool matches(const struct kfsw_command_ticket *entry,
		    const struct kfsw_command_message *request)
{
	return (entry->command == request->command_id) && (entry->request == request->request_id) &&
	       (entry->size == request->payload_size) && (entry->count == request->arg_count) &&
	       ((entry->size == 0U) ||
		(memcmp(entry->payload, request->payload, entry->size) == 0));
}

void kfsw_command_retry_dispatch(struct kfsw_command_retry_cache *cache,
				 const struct kfsw_command_source *source,
				 const struct kfsw_command_message *request, uint64_t new_ticket,
				 int64_t now, uint64_t *ticket, struct kfsw_command_result *result)
{
	struct kfsw_command_ticket *entry = NULL;
	struct kfsw_command_ticket *free_entry = NULL;
	struct kfsw_command_arg args[KFSW_COMMAND_MAX_ARGS];
	char text[KFSW_COMMAND_MAX_ARGS][KFSW_COMMAND_MAX_TEXT_SIZE + 1U];
	struct kfsw_command_info info = {0};
	bool collision = false;
	int count;

	memset(result, 0, sizeof(*result));
	result->status = KFSW_COMMAND_UNAVAILABLE;
	*ticket = request->token;
	if ((request->version != 2U) || (request->token == 0U) || (request->status != 0U) ||
	    (request->payload_size > KFSW_COMMAND_MAX_PAYLOAD_SIZE) ||
	    ((request->opcode != KFSW_COMMAND_OP_PREPARE) &&
	     (request->opcode != KFSW_COMMAND_OP_EXECUTE))) {
		result->status = KFSW_COMMAND_INVALID_ARGUMENT;
		return;
	}
	/* A PIN is in the arguments; it is checked once they are decoded. */
	if (kfsw_command_is_irreversible(request->command_id, &info) &&
	    (info.flags & KFSW_COMMAND_FLAG_PIN) == 0U &&
	    kfsw_authority_check(info.authority, info.id, source) != 0) {
		result->status = KFSW_COMMAND_DENIED;
		strcpy(result->detail, "ingress authority refused");
		return;
	}
	for (size_t i = 0; i < ARRAY_SIZE(cache->entries); i++) {
		struct kfsw_command_ticket *candidate = &cache->entries[i];

		if ((candidate->ticket == 0U) || (now >= candidate->expires)) {
			if (free_entry == NULL) {
				free_entry = candidate;
			}
			continue;
		}
		collision |= candidate->ticket == new_ticket;
		if ((candidate->source == source->node) &&
		    (((request->opcode == KFSW_COMMAND_OP_PREPARE) &&
		      (candidate->nonce == request->token)) ||
		     ((request->opcode == KFSW_COMMAND_OP_EXECUTE) &&
		      (candidate->ticket == request->token)))) {
			entry = candidate;
		}
	}
	if (entry != NULL) {
		if (!matches(entry, request)) {
			result->status = KFSW_COMMAND_INVALID_ARGUMENT;
			return;
		}
		*ticket = entry->ticket;
		if (request->opcode == KFSW_COMMAND_OP_PREPARE) {
			result->status = KFSW_COMMAND_OK;
			return;
		}
		if (entry->started && !entry->complete) {
			result->status = KFSW_COMMAND_OUTCOME_UNKNOWN;
			strcpy(result->detail, "execution interrupted; reconcile, do not retry");
			return;
		}
		if (entry->complete) {
			*result = entry->result;
			return;
		}
	} else if (request->opcode == KFSW_COMMAND_OP_PREPARE) {
		if (free_entry == NULL) {
			result->status = KFSW_COMMAND_BUSY;
			return;
		}
		if ((new_ticket == 0U) || collision) {
			return;
		}
		count = kfsw_command_decode_args(request, args, ARRAY_SIZE(args), text);
		if (count < 0) {
			result->status = KFSW_COMMAND_INVALID_ARGUMENT;
			return;
		}
		/* Without the PIN a sender may not even hold a ticket. */
		if ((info.flags & KFSW_COMMAND_FLAG_PIN) != 0U) {
			const char *pin = (count > 0 && args[0].type == KFSW_COMMAND_TYPE_TEXT)
						  ? args[0].value.text
						  : "";

			if (kfsw_authority_check_pin(info.authority, info.id, source, pin,
						     strlen(pin)) != 0) {
				result->status = KFSW_COMMAND_DENIED;
				strcpy(result->detail, "wrong pin");
				return;
			}
		}
		entry = free_entry;
		memset(entry, 0, sizeof(*entry));
		entry->nonce = request->token;
		entry->ticket = new_ticket;
		entry->expires = now + CONFIG_KFSW_COMMAND_RETRY_WINDOW_MS;
		entry->source = source->node;
		entry->command = request->command_id;
		entry->request = request->request_id;
		entry->size = request->payload_size;
		entry->count = request->arg_count;
		if (entry->size != 0U) {
			memcpy(entry->payload, request->payload, entry->size);
		}
		*ticket = entry->ticket;
		result->status = KFSW_COMMAND_OK;
		return;
	} else {
		result->status = KFSW_COMMAND_OUTCOME_UNKNOWN;
		strcpy(result->detail, "ticket expired or unknown; reconcile, do not retry");
		return;
	}
	count = kfsw_command_decode_args(request, args, ARRAY_SIZE(args), text);
	if (count < 0) {
		result->status = KFSW_COMMAND_INVALID_ARGUMENT;
	} else {
		entry->started = true;
		if (kfsw_command_invoke_id(request->command_id, args, (size_t)count, source,
					   result) == -EBUSY) {
			entry->started = false;
			return;
		}
	}
	entry->result = *result;
	entry->complete = true;
}
