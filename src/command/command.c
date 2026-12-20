#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <kfsw/services/command.h>
#include <kfsw/platform/time.h>
#if CONFIG_KFSW_EVENT
#include <kfsw/services/event.h>
#endif

#include "command_internal.h"

/* The registry: definition sets checked once at startup and then fixed. */

static const struct kfsw_command_definition
	*registry[CONFIG_KFSW_COMMAND_MAX_COMMANDS + IS_ENABLED(CONFIG_KFSW_FTP_PROTECTED_READ)];
static size_t registry_count;
static bool registry_ready;

/* Handlers share state and must remain serialized across command definitions. */
K_MUTEX_DEFINE(command_lock);
static atomic_ptr_t running_command;
static uint64_t pin_retry_after;

/*
 * The claim. Held by one thread across a sequence of invocations, and read on
 * every dispatch, so it has its own mutex: it must never be held while a
 * handler runs, or an exclusive claim would block the very invocation it is
 * meant to refuse.
 */
static K_MUTEX_DEFINE(claim_lock);
static struct {
	k_tid_t owner;
	enum kfsw_command_claim_mode mode;
	char name[KFSW_COMMAND_CLAIM_NAME_MAX];
	uint32_t intrusions;
	uint32_t refusals;
	bool held;
} claim;

/* Lifetime totals. */
static atomic_t command_invoked;
static atomic_t command_failed;
static atomic_t command_unknown;
static atomic_t command_rejected;

#if CONFIG_KFSW_COMMAND_CSP
/* Timeout for the next remote invocation. */
static uint32_t command_timeout_ms = CONFIG_KFSW_COMMAND_TIMEOUT_MS;
#endif

/* Console echo, off by default. The application applies it through a hook. */
static uint8_t command_echo_enabled;
static kfsw_command_echo_handler_t command_echo_handler;

static const struct kfsw_command_definition *find_by_id(uint16_t id)
{
	for (size_t index = 0U; index < registry_count; index++) {
		if (registry[index]->id == id) {
			return registry[index];
		}
	}
	return NULL;
}

static const struct kfsw_command_definition *find_by_name(const char *name)
{
	for (size_t index = 0U; index < registry_count; index++) {
		if (strcmp(registry[index]->name, name) == 0) {
			return registry[index];
		}
	}
	return NULL;
}

static int validate_definition(const struct kfsw_command_definition *definition)
{
	if ((definition->name == NULL) || (definition->name[0] == '\0') ||
	    (definition->handler == NULL)) {
		return -EINVAL;
	}
	if (definition->arg_count > KFSW_COMMAND_MAX_ARGS) {
		return -E2BIG;
	}
	if ((definition->arg_count != 0U) && (definition->arg_types == NULL)) {
		return -EINVAL;
	}
	if ((definition->flags & KFSW_COMMAND_FLAG_PIN) != 0U &&
	    (definition->arg_count == 0U || definition->arg_types[0] != KFSW_COMMAND_TYPE_TEXT)) {
		return -EINVAL;
	}
	/* Bounded check without strnlen, which the minimal libc does not provide. */
	if (memchr(definition->name, '\0', KFSW_COMMAND_MAX_TEXT_SIZE) == NULL) {
		return -ENAMETOOLONG;
	}
	/* A duplicate id or name would make dispatch ambiguous between front ends. */
	if ((find_by_id(definition->id) != NULL) || (find_by_name(definition->name) != NULL)) {
		return -EEXIST;
	}
	return 0;
}

int kfsw_command_init(const struct kfsw_command_definition_set *const *sets, size_t set_count)
{
	if ((sets == NULL) && (set_count != 0U)) {
		return -EINVAL;
	}
	registry_count = 0U;
	registry_ready = false;

	for (size_t set_index = 0U; set_index < set_count; set_index++) {
		const struct kfsw_command_definition_set *set = sets[set_index];

		if (set == NULL) {
			return -EINVAL;
		}
		if ((set->count != 0U) && (set->commands == NULL)) {
			return -EINVAL;
		}
		for (size_t index = 0U; index < set->count; index++) {
			const struct kfsw_command_definition *definition = &set->commands[index];
			int result = validate_definition(definition);

			if (result != 0) {
				registry_count = 0U;
				return result;
			}
			if (registry_count == ARRAY_SIZE(registry)) {
				registry_count = 0U;
				return -ENOSPC;
			}
			registry[registry_count] = definition;
			registry_count++;
		}
	}
	registry_ready = true;
	return 0;
}

bool kfsw_command_is_initialized(void)
{
	return registry_ready;
}

static void describe(const struct kfsw_command_definition *definition,
		     struct kfsw_command_info *info)
{
	info->id = definition->id;
	info->name = definition->name;
	info->help = definition->help;
	info->flags = definition->flags;
	info->authority = definition->authority;
	info->arg_count = definition->arg_count;
	info->arg_types = definition->arg_types;
}

void kfsw_command_visit(kfsw_command_visitor_t visitor, void *context)
{
	if ((visitor == NULL) || !registry_ready) {
		return;
	}
	for (size_t index = 0U; index < registry_count; index++) {
		struct kfsw_command_info info;

		describe(registry[index], &info);
		if (!visitor(&info, context)) {
			return;
		}
	}
}

int kfsw_command_parse_arg(const char *text, enum kfsw_command_type type,
			   struct kfsw_command_arg *arg)
{
	char *end;

	if ((text == NULL) || (arg == NULL)) {
		return -EINVAL;
	}
	arg->type = type;
	switch (type) {
	case KFSW_COMMAND_TYPE_U32: {
		const char *number = text;
		unsigned long parsed;

		while (isspace((unsigned char)*number)) {
			number++;
		}
		if (*number == '-') {
			return -EINVAL;
		}
		errno = 0;
		parsed = strtoul(number, &end, 0);
		if ((errno == ERANGE) || (end == number) || (*end != '\0') ||
		    (parsed > UINT32_MAX)) {
			return -EINVAL;
		}
		arg->value.u32 = (uint32_t)parsed;
		break;
	}
	case KFSW_COMMAND_TYPE_I32: {
		long parsed;

		errno = 0;
		parsed = strtol(text, &end, 0);
		if ((errno == ERANGE) || (end == text) || (*end != '\0') || (parsed > INT32_MAX) ||
		    (parsed < INT32_MIN)) {
			return -EINVAL;
		}
		arg->value.i32 = (int32_t)parsed;
		break;
	}
	case KFSW_COMMAND_TYPE_TEXT:
		/* Bounded length check; the minimal libc has no strnlen. */
		if (memchr(text, '\0', KFSW_COMMAND_MAX_TEXT_SIZE + 1U) == NULL) {
			return -ENAMETOOLONG;
		}
		/* Not copied: the caller keeps the text valid during the invocation. */
		arg->value.text = text;
		break;
	default:
		return -ENOTSUP;
	}
	return 0;
}

int kfsw_command_find(const char *name, struct kfsw_command_info *info)
{
	const struct kfsw_command_definition *definition;

	if ((name == NULL) || (info == NULL)) {
		return -EINVAL;
	}
	if (!registry_ready) {
		return -EACCES;
	}
	definition = find_by_name(name);
	if (definition == NULL) {
		return -ENOENT;
	}
	describe(definition, info);
	return 0;
}

/*
 * Validate argument count and types before calling the handler.
 */
static enum kfsw_command_status check_arguments(const struct kfsw_command_definition *definition,
						const struct kfsw_command_arg *args,
						size_t arg_count)
{
	if (arg_count != definition->arg_count || (arg_count != 0U && args == NULL)) {
		return KFSW_COMMAND_INVALID_ARGUMENT;
	}
	for (size_t index = 0U; index < arg_count; index++) {
		if (args[index].type != definition->arg_types[index]) {
			return KFSW_COMMAND_INVALID_ARGUMENT;
		}
		if ((args[index].type == KFSW_COMMAND_TYPE_TEXT) &&
		    (args[index].value.text == NULL)) {
			return KFSW_COMMAND_INVALID_ARGUMENT;
		}
	}
	return KFSW_COMMAND_OK;
}

/* Record every dispatch as an event. */
static void record_outcome(uint16_t event_id, uint16_t command_id,
			   const struct kfsw_command_source *source,
			   enum kfsw_command_status status)
{
	/* Counted even without the event record. */
	(void)atomic_inc(&command_invoked);
	if (status == KFSW_COMMAND_UNKNOWN) {
		(void)atomic_inc(&command_unknown);
	} else if (status == KFSW_COMMAND_DENIED) {
		(void)atomic_inc(&command_rejected);
	} else if (status != KFSW_COMMAND_OK && status != KFSW_COMMAND_ACCEPTED) {
		(void)atomic_inc(&command_failed);
	}

#if CONFIG_KFSW_EVENT
	uint8_t payload[5];

	sys_put_be16(command_id, &payload[0]);
	sys_put_be16(source->node, &payload[2]);
	payload[4] = (uint8_t)status;
	kfsw_event_emit(KFSW_EVENT_SOURCE_COMMAND, event_id,
			(status == KFSW_COMMAND_OK || status == KFSW_COMMAND_ACCEPTED)
				? KFSW_EVENT_INFO
				: KFSW_EVENT_WARNING,
			payload, sizeof(payload));
#else
	ARG_UNUSED(event_id);
	ARG_UNUSED(command_id);
	ARG_UNUSED(source);
	ARG_UNUSED(status);
#endif
}

/*
 * An invocation from outside the claim holder takes precedence over the
 * holder's sequence: it is served as soon as the handler in flight returns,
 * never after the whole sequence. A holder that cannot survive that claims
 * exclusively and the invocation is refused instead.
 */
static int check_claim(const struct kfsw_command_definition *definition,
		       struct kfsw_command_result *result, bool admitted)
{
	int outcome = 0;

	k_mutex_lock(&claim_lock, K_FOREVER);
	if (claim.held && (claim.owner != k_current_get())) {
		if (claim.mode == KFSW_COMMAND_CLAIM_EXCLUSIVE) {
			if (claim.refusals < UINT32_MAX) {
				claim.refusals++;
			}
			result->status = KFSW_COMMAND_BUSY;
			(void)snprintf(result->detail, sizeof(result->detail),
				       "%s refused while %s runs", definition->name, claim.name);
			outcome = -EBUSY;
		} else if (admitted && (claim.intrusions < UINT32_MAX)) {
			claim.intrusions++;
		}
	}
	k_mutex_unlock(&claim_lock);
	return outcome;
}

int kfsw_command_claim_acquire(enum kfsw_command_claim_mode mode, const char *owner)
{
	if ((owner == NULL) || (owner[0] == '\0') ||
	    (memchr(owner, '\0', KFSW_COMMAND_CLAIM_NAME_MAX) == NULL)) {
		return -EINVAL;
	}
	if (k_mutex_lock(&command_lock, K_MSEC(CONFIG_KFSW_COMMAND_ADMISSION_MS)) != 0) {
		return -EBUSY;
	}
	k_mutex_lock(&claim_lock, K_FOREVER);
	if (claim.held && (claim.owner != k_current_get())) {
		k_mutex_unlock(&claim_lock);
		k_mutex_unlock(&command_lock);
		return -EBUSY;
	}
	if (!claim.held) {
		claim.intrusions = 0U;
		claim.refusals = 0U;
	}
	claim.owner = k_current_get();
	claim.mode = mode;
	strcpy(claim.name, owner);
	claim.held = true;
	k_mutex_unlock(&claim_lock);
	k_mutex_unlock(&command_lock);
	return 0;
}

int kfsw_command_claim_release(void)
{
	int outcome = 0;

	k_mutex_lock(&claim_lock, K_FOREVER);
	if (claim.held && (claim.owner != k_current_get())) {
		outcome = -EPERM;
	} else {
		claim.held = false;
		claim.owner = NULL;
	}
	k_mutex_unlock(&claim_lock);
	return outcome;
}

int kfsw_command_claim_get(struct kfsw_command_claim_state *state)
{
	if (state == NULL) {
		return -EINVAL;
	}
	k_mutex_lock(&claim_lock, K_FOREVER);
	state->held = claim.held;
	state->mode = claim.mode;
	state->intrusions = claim.intrusions;
	state->refusals = claim.refusals;
	strcpy(state->owner, claim.held ? claim.name : "");
	k_mutex_unlock(&claim_lock);
	return 0;
}

/* Caller holds command_lock. Failed attempts share one deadline across commands. */
static bool pin_allowed(const struct kfsw_command_arg *args, size_t count)
{
	char supplied[4] = {0};
	uint8_t difference = 0U;
	size_t length = 0U;
	uint64_t now = kfsw_time_monotonic_ms();

	if (count != 0U && args != NULL && args[0].type == KFSW_COMMAND_TYPE_TEXT &&
	    args[0].value.text != NULL) {
		while (length < sizeof(supplied) && args[0].value.text[length] != '\0') {
			supplied[length] = args[0].value.text[length];
			length++;
		}
		if (length == sizeof(supplied) && args[0].value.text[length] != '\0') {
			difference = 1U;
		}
	}
	difference |= (uint8_t)(length ^ sizeof(supplied));
	for (size_t i = 0U; i < sizeof(supplied); i++) {
		difference |= (uint8_t)(supplied[i] ^ CONFIG_KFSW_NODE_PIN[i]);
	}
	if (difference != 0U) {
		pin_retry_after = now + 1000U;
	}
	return difference == 0U;
}

static int dispatch(const struct kfsw_command_definition *definition,
		    const struct kfsw_command_arg *args, size_t arg_count,
		    const struct kfsw_command_source *source, struct kfsw_command_result *result)
{
	int handler_result;
	const struct kfsw_command_definition *previous;

	memset(result, 0, sizeof(*result));
	if (!registry_ready) {
		result->status = KFSW_COMMAND_UNAVAILABLE;
		return -EACCES;
	}
	if (definition == NULL) {
		result->status = KFSW_COMMAND_UNKNOWN;
		record_outcome(KFSW_EVENT_COMMAND_UNKNOWN, 0U, source, result->status);
		return -ENOENT;
	}
	result->status = check_arguments(definition, args, arg_count);
	if (result->status != KFSW_COMMAND_OK) {
		record_outcome(KFSW_EVENT_COMMAND_REJECTED, definition->id, source, result->status);
		return -EINVAL;
	}
	if ((definition->flags & KFSW_COMMAND_FLAG_IRREVERSIBLE) != 0U &&
	    (definition->flags & KFSW_COMMAND_FLAG_PIN) == 0U &&
	    kfsw_authority_check(definition->authority, definition->id, source) != 0) {
		result->status = KFSW_COMMAND_DENIED;
		strcpy(result->detail, "ingress authority refused");
		record_outcome(KFSW_EVENT_COMMAND_REJECTED, definition->id, source, result->status);
		return -EACCES;
	}
	if (check_claim(definition, result, false) != 0) {
		record_outcome(KFSW_EVENT_COMMAND_REJECTED, definition->id, source, result->status);
		return -EBUSY;
	}

	if (k_mutex_lock(&command_lock, K_MSEC(CONFIG_KFSW_COMMAND_ADMISSION_MS)) != 0) {
		const struct kfsw_command_definition *running = atomic_ptr_get(&running_command);

		result->status = KFSW_COMMAND_BUSY;
		(void)snprintf(result->detail, sizeof(result->detail), "%s refused while %s runs",
			       definition->name,
			       (running != NULL) ? running->name : "another command");
		record_outcome(KFSW_EVENT_COMMAND_REJECTED, definition->id, source, result->status);
		return -EBUSY;
	}

	if ((definition->flags & KFSW_COMMAND_FLAG_PIN) != 0U &&
	    kfsw_time_monotonic_ms() < pin_retry_after) {
		k_mutex_unlock(&command_lock);
		result->status = KFSW_COMMAND_BUSY;
		strcpy(result->detail, "PIN cooldown");
		record_outcome(KFSW_EVENT_COMMAND_REJECTED, definition->id, source, result->status);
		return -EBUSY;
	}
	if ((definition->flags & KFSW_COMMAND_FLAG_PIN) != 0U && !pin_allowed(args, arg_count)) {
		k_mutex_unlock(&command_lock);
		result->status = KFSW_COMMAND_DENIED;
		kfsw_authority_count_refusal();
		strcpy(result->detail, "authorization refused");
		record_outcome(KFSW_EVENT_COMMAND_REJECTED, definition->id, source, result->status);
		return -EACCES;
	}
	if (check_claim(definition, result, true) != 0) {
		k_mutex_unlock(&command_lock);
		record_outcome(KFSW_EVENT_COMMAND_REJECTED, definition->id, source, result->status);
		return -EBUSY;
	}
	previous = atomic_ptr_set(&running_command, (void *)definition);
	handler_result = definition->handler(args, arg_count, source, result);
	(void)atomic_ptr_set(&running_command, (void *)previous);
	k_mutex_unlock(&command_lock);

	/* Use FAILED when a handler returns an error without setting a status. */
	if ((handler_result != 0) && (result->status == KFSW_COMMAND_OK)) {
		result->status = KFSW_COMMAND_FAILED;
	}
	record_outcome(KFSW_EVENT_COMMAND_INVOKED, definition->id, source, result->status);
	return (handler_result == -EBUSY) ? -EIO : handler_result;
}

int kfsw_command_invoke(const char *name, const struct kfsw_command_arg *args, size_t arg_count,
			struct kfsw_command_result *result)
{
	const struct kfsw_command_source source = {.node = 0U, .authenticated = false};

	if ((name == NULL) || (result == NULL)) {
		return -EINVAL;
	}
	return dispatch(find_by_name(name), args, arg_count, &source, result);
}

int kfsw_command_invoke_id(uint16_t id, const struct kfsw_command_arg *args, size_t arg_count,
			   const struct kfsw_command_source *source,
			   struct kfsw_command_result *result)
{
	const struct kfsw_command_source local = {.node = 0U, .authenticated = false};

	if (result == NULL) {
		return -EINVAL;
	}
	return dispatch(find_by_id(id), args, arg_count, (source != NULL) ? source : &local,
			result);
}

bool kfsw_command_is_irreversible(uint16_t id, struct kfsw_command_info *info)
{
	const struct kfsw_command_definition *definition = find_by_id(id);
	if (definition == NULL || (definition->flags & KFSW_COMMAND_FLAG_IRREVERSIBLE) == 0U) {
		return false;
	}
	describe(definition, info);
	return true;
}

int kfsw_command_lookup_id(const char *name, uint16_t *id)
{
	const struct kfsw_command_definition *definition;

	if ((name == NULL) || (id == NULL)) {
		return -EINVAL;
	}
	if (!registry_ready) {
		return -EACCES;
	}
	definition = find_by_name(name);
	if (definition == NULL) {
		return -ENOENT;
	}
	*id = definition->id;
	return 0;
}

int kfsw_command_get_stats(struct kfsw_command_stats *stats)
{
	if (stats == NULL) {
		return -EINVAL;
	}

	stats->invoked = (uint32_t)atomic_get(&command_invoked);
	stats->failed = (uint32_t)atomic_get(&command_failed);
	stats->unknown = (uint32_t)atomic_get(&command_unknown);
	stats->rejected = (uint32_t)atomic_get(&command_rejected);
	stats->registered = (uint16_t)registry_count;
	return 0;
}

#if CONFIG_KFSW_COMMAND_CSP
uint32_t kfsw_command_get_timeout_ms(void)
{
	return command_timeout_ms;
}

int kfsw_command_check_timeout_ms(uint32_t timeout_ms)
{
	/* Same range as Kconfig. Checked separately because a change callback
	 * can't refuse a value.
	 */
	if ((timeout_ms < KFSW_COMMAND_TIMEOUT_MIN_MS) ||
	    (timeout_ms > KFSW_COMMAND_TIMEOUT_MAX_MS)) {
		return -ERANGE;
	}
	return 0;
}

int kfsw_command_set_timeout_ms(uint32_t timeout_ms)
{
	int result = kfsw_command_check_timeout_ms(timeout_ms);

	if (result != 0) {
		return result;
	}
	command_timeout_ms = timeout_ms;
	return 0;
}
#endif

bool kfsw_command_echo_enabled(void)
{
	return command_echo_enabled != 0U;
}

void kfsw_command_set_echo_handler(kfsw_command_echo_handler_t handler)
{
	command_echo_handler = handler;

	/* Apply the default as soon as a console exists. */
	if (handler != NULL) {
		handler(command_echo_enabled != 0U);
	}
}

void kfsw_command_set_echo(bool enabled)
{
	command_echo_enabled = enabled ? 1U : 0U;
	if (command_echo_handler != NULL) {
		command_echo_handler(enabled);
	}
}

const char *kfsw_command_status_name(enum kfsw_command_status status)
{
	switch (status) {
	case KFSW_COMMAND_ACCEPTED:
		return "accepted";
	case KFSW_COMMAND_OUTCOME_UNKNOWN:
		return "outcome-unknown";
	case KFSW_COMMAND_OK:
		return "ok";
	case KFSW_COMMAND_UNKNOWN:
		return "unknown command";
	case KFSW_COMMAND_INVALID_ARGUMENT:
		return "invalid argument";
	case KFSW_COMMAND_DENIED:
		return "denied";
	case KFSW_COMMAND_BUSY:
		return "busy";
	case KFSW_COMMAND_UNAVAILABLE:
		return "service unavailable";
	case KFSW_COMMAND_FAILED:
	default:
		return "failed";
	}
}

int kfsw_command_mask_line(const char *line, char *out, size_t capacity)
{
	char name[KFSW_COMMAND_MAX_TEXT_SIZE + 1U];
	struct kfsw_command_info info;
	const char *tail;
	size_t length;
	int written;

	if (line == NULL || out == NULL || capacity == 0U) {
		return -EINVAL;
	}
	line += strspn(line, " \t");
	length = strcspn(line, " \t");
	if (length == 0U || length >= sizeof(name)) {
		written = snprintf(out, capacity, "****");
	} else {
		memcpy(name, line, length);
		name[length] = '\0';
		if (kfsw_command_find(name, &info) != 0) {
			written = snprintf(out, capacity, "%s ****", name);
		} else if ((info.flags & KFSW_COMMAND_FLAG_PIN) == 0U) {
			written = snprintf(out, capacity, "%s", line);
		} else {
			tail = line + length;
			tail += strspn(tail, " \t");
			if (*tail == '\'' || *tail == '"') {
				char quote = *tail++;
				while (*tail != '\0' && *tail != quote) {
					tail++;
				}
				if (*tail == quote) {
					tail++;
				}
			} else {
				tail += strcspn(tail, " \t");
			}
			written = snprintf(out, capacity, "%s ****%s", name, tail);
		}
	}
	return written < 0 || (size_t)written >= capacity ? -ENOSPC : 0;
}

bool kfsw_command_is_pin_cooldown(const struct kfsw_command_result *result)
{
	return result != NULL && result->status == KFSW_COMMAND_BUSY &&
	       strcmp(result->detail, "PIN cooldown") == 0;
}
