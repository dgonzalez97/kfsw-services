#include <errno.h>
#include <string.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <kfsw/services/authority.h>
#include <kfsw/services/command.h>
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_COMMAND
#include <kfsw/services/log.h>
#if CONFIG_KFSW_EVENT
#include <kfsw/services/event.h>
#endif

static atomic_t refusals;
/* CMake refuses a PIN that is not four digits, or is 0000. */
BUILD_ASSERT(sizeof(CONFIG_KFSW_NODE_PIN) == KFSW_AUTHORITY_PIN_SIZE + 1U);

static int refuse(enum kfsw_authority_class action, uint16_t command_id,
		  const struct kfsw_command_source *source)
{
	(void)atomic_inc(&refusals);
	kfsw_log_warning(
		"Authority refused class %u command %u node %u ingress %s", (unsigned int)action,
		command_id, source ? source->node : 0U,
		source && source->via_csp && source->interface ? source->interface : (source && source->shell ? "shell" : "unknown"));
#if CONFIG_KFSW_EVENT
	uint8_t payload[16] = {0};
	sys_put_be16(command_id, payload);
	sys_put_be16(source ? source->node : 0U, payload + 2);
	payload[4] = KFSW_COMMAND_DENIED;
	payload[5] = (uint8_t)action;
	payload[6] = source ? (source->via_csp ? 1U : 0U) | (source->authenticated ? 2U : 0U) |
				      (source->shell ? 4U : 0U)
			    : 0U;
	if (source && source->interface) {
		memcpy(payload + 7, source->interface, MIN(strlen(source->interface), 9U));
	}
	kfsw_event_emit(KFSW_EVENT_SOURCE_COMMAND, KFSW_EVENT_COMMAND_AUTHORITY_REFUSED,
			KFSW_EVENT_WARNING, payload, sizeof(payload));
#endif
	return -EACCES;
}

int kfsw_authority_check_shell(enum kfsw_authority_class action, uint16_t command_id,
			       const struct kfsw_command_source *source)
{
	if (source != NULL && source->shell && !source->via_csp && source->node == 0U) {
		return 0;
	}
	return refuse(action, command_id, source);
}

static bool pin_matches(const char *pin, size_t pin_size)
{
	static const char expected[] = CONFIG_KFSW_NODE_PIN;
	uint8_t difference = 0U;

	if (pin == NULL || pin_size != KFSW_AUTHORITY_PIN_SIZE) {
		return false;
	}
	/* Compare every digit so the time taken doesn't depend on the match. */
	for (size_t index = 0U; index < KFSW_AUTHORITY_PIN_SIZE; index++) {
		difference |= (uint8_t)(pin[index] ^ expected[index]);
	}
	return difference == 0U;
}

int kfsw_authority_check_pin(enum kfsw_authority_class action, uint16_t command_id,
			     const struct kfsw_command_source *source, const char *pin,
			     size_t pin_size)
{
	/* Exactly one origin: another node, or the debug shell of this one. */
	if (source != NULL && source->via_csp != source->shell && pin_matches(pin, pin_size)) {
		return 0;
	}
	return refuse(action, command_id, source);
}

uint32_t kfsw_authority_refusals(void)
{
	return (uint32_t)atomic_get(&refusals);
}

/* The request has no field for a PIN, so no sender may write the clock this way. */
bool kfsw_authority_clock_write(uint16_t node, const char *interface, bool authenticated)
{
	const struct kfsw_command_source source = {
		.node = node,
		.interface = interface,
		.authenticated = authenticated,
		.via_csp = true,
	};

	(void)refuse(KFSW_AUTHORITY_IRREVERSIBLE, 0U, &source);
	return false;
}
