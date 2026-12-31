#include <errno.h>
#include <stddef.h>
#include <stdio.h>

#include <zephyr/sys/util.h>

#include <kfsw/services/command.h>
#include <kfsw/services/limits.h>

static int command_limits_load(const struct kfsw_command_arg *args, size_t count,
			       const struct kfsw_command_source *source,
			       struct kfsw_command_result *result)
{
	struct kfsw_limits_status status;
	uint32_t refused;
	int outcome;

	ARG_UNUSED(count);
	ARG_UNUSED(source);

	(void)kfsw_limits_get_status(&status);
	refused = status.parse_errors;
	outcome = kfsw_limits_load(args[1].value.text);
	(void)kfsw_limits_get_status(&status);
	if (outcome == 0) {
		result->status = KFSW_COMMAND_OK;
		(void)snprintf(result->detail, sizeof(result->detail), "rules=%u", status.rules);
	} else if ((outcome == -EINVAL) && (status.parse_errors != refused)) {
		result->status = KFSW_COMMAND_FAILED;
		(void)snprintf(result->detail, sizeof(result->detail), "line %u: %s",
			       status.error_line, status.error);
	} else if (outcome == -EINVAL) {
		result->status = KFSW_COMMAND_INVALID_ARGUMENT;
		(void)snprintf(result->detail, sizeof(result->detail),
			       "the name must be a file without a path");
	} else if (outcome == -ENOENT) {
		result->status = KFSW_COMMAND_INVALID_ARGUMENT;
		(void)snprintf(result->detail, sizeof(result->detail), "no such file");
	} else {
		result->status = KFSW_COMMAND_FAILED;
		(void)snprintf(result->detail, sizeof(result->detail),
			       "the file was not loaded (%d)", outcome);
	}
	return outcome;
}

static const enum kfsw_command_type load_args[] = {KFSW_COMMAND_TYPE_TEXT, KFSW_COMMAND_TYPE_TEXT};

static const struct kfsw_command_definition limits_commands[] = {
	{
		.id = KFSW_COMMAND_ID_LIMITS_LOAD,
		.name = "limits_load",
		.help = "Replace the limits rules: limits_load <pin> <file>.",
		/* A file replaces every rule, so it takes the PIN as limits_enabled does. */
		.flags = KFSW_COMMAND_FLAG_MUTATING | KFSW_COMMAND_FLAG_IRREVERSIBLE |
			 KFSW_COMMAND_FLAG_PIN,
		.authority = KFSW_AUTHORITY_ACTIVATION,
		.arg_count = 2U,
		.arg_types = load_args,
		.handler = command_limits_load,
	},
};

const struct kfsw_command_definition_set kfsw_limits_command_definitions = {
	.commands = limits_commands,
	.count = ARRAY_SIZE(limits_commands),
};
