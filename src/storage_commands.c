#include <errno.h>
#include <stddef.h>
#include <stdio.h>

#include <zephyr/fs/fs.h>
#include <zephyr/sys/util.h>

#include <kfsw/platform/storage.h>
#include <kfsw/services/command.h>
#if CONFIG_KFSW_PARAM_PERSISTENCE
#include <kfsw/services/parameter.h>
#endif
#include <kfsw/services/storage_commands.h>
#if CONFIG_KFSW_FBO
#include <kfsw/services/fbo.h>
#endif
#if CONFIG_KFSW_FTP || CONFIG_KFSW_FBO || CONFIG_KFSW_LIMITS
#include <kfsw/services/ftp.h>
#endif
#if CONFIG_KFSW_HK
#include <kfsw/services/hk.h>
#endif
#if CONFIG_KFSW_LIMITS
#include <kfsw/services/limits.h>
#endif

/* Services make these when they start; files cannot be uploaded without them. */
static int make_directories(void)
{
	static const char *const directories[] = {
#if CONFIG_KFSW_FTP || CONFIG_KFSW_FBO || CONFIG_KFSW_LIMITS
		KFSW_FTP_STORAGE_ROOT,
#endif
#if CONFIG_KFSW_FTP
		KFSW_FTP_STORAGE_ROOT "/build",
#endif
#if CONFIG_KFSW_FBO
		KFSW_FTP_STORAGE_ROOT "/" KFSW_FBO_FTP_PATH,
#endif
#if CONFIG_KFSW_LIMITS
		KFSW_FTP_STORAGE_ROOT "/" KFSW_LIMITS_FTP_PATH,
#endif
	};

	for (size_t index = 0U; index < ARRAY_SIZE(directories); index++) {
		int result = fs_mkdir(directories[index]);

		if (result != 0) {
			return result;
		}
	}
	return 0;
}

/* What still needs the files, or NULL. An open file is found by the format itself. */
static const char *storage_user(void)
{
#if CONFIG_KFSW_FTP
	struct kfsw_ftp_stats stats;

	if ((kfsw_ftp_get_stats(&stats) == 0) && stats.busy) {
		return "a file transfer is running";
	}
#endif
#if CONFIG_KFSW_HK_STORE
	for (uint8_t report = 0U; report < CONFIG_KFSW_HK_REPORTS; report++) {
		uint32_t interval_ms;

		if ((kfsw_hk_get_store(report, &interval_ms) == 0) && (interval_ms != 0U)) {
			return "an HK report is being stored";
		}
	}
#endif
	return NULL;
}

static int report_outcome(struct kfsw_command_result *result, int outcome, const char *done,
			  const char *failed)
{
	if (outcome == 0) {
		result->status = KFSW_COMMAND_OK;
		(void)snprintf(result->detail, sizeof(result->detail), "%s", done);
	} else {
		result->status = KFSW_COMMAND_FAILED;
		(void)snprintf(result->detail, sizeof(result->detail), "%s (%d)", failed, outcome);
	}
	return outcome;
}

static int command_storage_format(const struct kfsw_command_arg *args, size_t count,
				  const struct kfsw_command_source *source,
				  struct kfsw_command_result *result)
{
	const char *user = storage_user();
	int outcome;

	ARG_UNUSED(args);
	ARG_UNUSED(count);
	ARG_UNUSED(source);

	outcome = (user != NULL) ? -EBUSY : kfsw_storage_format();
	if (outcome == -EBUSY) {
		result->status = KFSW_COMMAND_BUSY;
		(void)snprintf(result->detail, sizeof(result->detail), "%s",
			       (user != NULL) ? user : "a file is open");
		return outcome;
	}
	if (outcome == 0) {
		outcome = make_directories();
	}
	return report_outcome(result, outcome, "storage=formatted", "the format failed");
}

#if CONFIG_KFSW_PARAM_PERSISTENCE
static int command_param_verify(const struct kfsw_command_arg *args, size_t count,
				const struct kfsw_command_source *source,
				struct kfsw_command_result *result)
{
	ARG_UNUSED(count);
	ARG_UNUSED(source);

	return report_outcome(result, kfsw_param_persist_verify(args[0].value.text),
			      "snapshot=matches", "snapshot mismatch or unavailable");
}

static int command_param_clear(const struct kfsw_command_arg *args, size_t count,
			       const struct kfsw_command_source *source,
			       struct kfsw_command_result *result)
{
	ARG_UNUSED(args);
	ARG_UNUSED(count);
	ARG_UNUSED(source);

	return report_outcome(result, kfsw_param_persist_clear(), "snapshot=deleted",
			      "the snapshot was not deleted");
}
#endif

static const enum kfsw_command_type text_arg[] = {KFSW_COMMAND_TYPE_TEXT};

static const struct kfsw_command_definition storage_commands[] = {
	{
		.id = KFSW_COMMAND_ID_STORAGE_FORMAT,
		.name = "storage_format",
		.help = "Delete every file and repair the filesystem: storage_format <pin>.",
		.flags = KFSW_COMMAND_FLAG_MUTATING | KFSW_COMMAND_FLAG_IRREVERSIBLE |
			 KFSW_COMMAND_FLAG_PIN,
		.authority = KFSW_AUTHORITY_IRREVERSIBLE,
		.arg_count = 1U,
		.arg_types = text_arg,
		.handler = command_storage_format,
	},
#if CONFIG_KFSW_PARAM_PERSISTENCE
	{
		.id = KFSW_COMMAND_ID_PARAM_CLEAR,
		.name = "param_clear",
		.help = "Delete the saved parameters, RAM unchanged: param_clear <pin>.",
		.flags = KFSW_COMMAND_FLAG_MUTATING | KFSW_COMMAND_FLAG_IRREVERSIBLE |
			 KFSW_COMMAND_FLAG_PIN,
		.authority = KFSW_AUTHORITY_IRREVERSIBLE,
		.arg_count = 1U,
		.arg_types = text_arg,
		.handler = command_param_clear,
	},
	{
		.id = KFSW_COMMAND_ID_PARAM_VERIFY,
		.name = "param_verify",
		.help = "Check RAM against the saved parameter: param_verify <name>.",
		.arg_count = 1U,
		.arg_types = text_arg,
		.handler = command_param_verify,
	},
#endif
};

const struct kfsw_command_definition_set kfsw_storage_command_definitions = {
	.commands = storage_commands,
	.count = ARRAY_SIZE(storage_commands),
};
