#include <errno.h>
#include <stdlib.h>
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

#define POLICY_SIZE 160U
#define POLICY_RULES 8U
#define INTERFACE_SIZE 16U

static atomic_t refusals;
static const char *const policies[] = {
	CONFIG_KFSW_AUTHORITY_IRREVERSIBLE,
	"", /* Reboot is decided by the PIN alone. */
	CONFIG_KFSW_AUTHORITY_ACTIVATION,
	CONFIG_KFSW_AUTHORITY_TABLE,
};
BUILD_ASSERT(sizeof(CONFIG_KFSW_AUTHORITY_IRREVERSIBLE) <= POLICY_SIZE);
/* CMake refuses a PIN that is not four digits, or is 0000. */
BUILD_ASSERT(sizeof(CONFIG_KFSW_NODE_PIN) == KFSW_AUTHORITY_PIN_SIZE + 1U);
BUILD_ASSERT(sizeof(CONFIG_KFSW_AUTHORITY_ACTIVATION) <= POLICY_SIZE);
BUILD_ASSERT(sizeof(CONFIG_KFSW_AUTHORITY_TABLE) <= POLICY_SIZE);

static bool rule_matches(char *rule, const struct kfsw_command_source *source, bool *valid)
{
	char *interface = strchr(rule, '@');
	uint32_t node;

	if (strcmp(rule, "shell") == 0) {
		return source->shell && !source->via_csp && source->node == 0U;
	}
	if (interface == NULL || interface == rule || interface[1] == '\0' ||
	    strlen(interface + 1) >= INTERFACE_SIZE) {
		*valid = false;
		return false;
	}
	*interface++ = '\0';
	for (const char *c = interface; *c != '\0'; c++) {
		if (*c == '@' || *c == ' ' || *c == '\t' || *c == '\n' || *c == '\r') {
			*valid = false;
			return false;
		}
	}
	if (strcmp(rule, "ground") == 0) {
		node = CONFIG_KFSW_AUTHORITY_GROUND_NODE;
	} else if (strcmp(rule, "obc") == 0) {
		node = CONFIG_KFSW_AUTHORITY_OBC_NODE;
	} else {
		char *end;
		for (const char *c = rule; *c != '\0'; c++) {
			if (*c < '0' || *c > '9') {
				*valid = false;
				return false;
			}
		}
		unsigned long parsed = strtoul(rule, &end, 10);
		if (*end != '\0' || parsed == 0U || parsed >= 16383U) {
			*valid = false;
			return false;
		}
		node = (uint32_t)parsed;
	}
	return source->via_csp && !source->shell && source->interface != NULL &&
	       source->node == node && strcmp(source->interface, interface) == 0;
}

static bool allowed(enum kfsw_authority_class action, const struct kfsw_command_source *source)
{
	char policy[POLICY_SIZE];
	char *rule;
	bool match = false;
	bool valid = true;
	unsigned int count = 0U;

	if ((unsigned int)action >= ARRAY_SIZE(policies) || source == NULL) {
		return false;
	}
	strcpy(policy, policies[action]);
	rule = policy;
	while (*rule != '\0') {
		char *next = strchr(rule, ',');
		if (++count > POLICY_RULES) {
			return false;
		}
		if (next != NULL) {
			*next++ = '\0';
			if (*next == '\0') {
				return false;
			}
		}
		match |= rule_matches(rule, source, &valid);
		if (!valid) {
			return false;
		}
		if (next == NULL) {
			break;
		}
		rule = next;
	}
	return match;
}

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

int kfsw_authority_check(enum kfsw_authority_class action, uint16_t command_id,
			 const struct kfsw_command_source *source)
{
	return allowed(action, source) ? 0 : refuse(action, command_id, source);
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

bool kfsw_authority_clock_write(uint16_t node, const char *interface, bool authenticated)
{
	const struct kfsw_command_source source = {
		.node = node,
		.interface = interface,
		.authenticated = authenticated,
		.via_csp = true,
	};

	return kfsw_authority_check(KFSW_AUTHORITY_IRREVERSIBLE, 0U, &source) == 0;
}
