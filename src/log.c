#include <stdarg.h>
#include <errno.h>
#include <stddef.h>
#if CONFIG_KFSW_LOG_SEMIHOST
#include <string.h>
#include <kfsw/platform/semihost.h>
#endif

#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#if CONFIG_KFSW_LOG_SHELL
#include <zephyr/shell/shell.h>
#endif

#include <kfsw/services/ids.h>
#include <kfsw/services/log.h>
#if CONFIG_KFSW_LOG_HISTORY
#include "log_history_internal.h"
#endif
#if CONFIG_KFSW_LOG_REMOTE
#include <kfsw/services/log_remote.h>
#endif
#if CONFIG_KFSW_PARAM
#include <kfsw/services/parameter.h>
#endif
#if CONFIG_KFSW_CSP
#include <csp/csp_debug.h>
#endif

#define KFSW_LOG_MESSAGE_SIZE 192U

BUILD_ASSERT(KFSW_LOG_MODULE_COUNT <= KFSW_LOG_MODULES_MAX, "a log module is outside its band");

static atomic_t kfsw_log_level = ATOMIC_INIT(CONFIG_KFSW_LOG_MIN_LEVEL);

/*
 * One minimum level per module. A message has to pass both the global level
 * and its module's level.
 */
static uint8_t kfsw_log_module_levels[KFSW_LOG_MODULE_COUNT];

static const char *const kfsw_log_module_names[KFSW_LOG_MODULE_COUNT] = {
	"app",   "boot",    "log",     "param",  "storage", "csp",    "uart", "ftp",
	"fwu",   "health",  "command", "event",  "radio",   "hk",     "fbo",  "can",
	"table", "remexec", "resmon",  "gndwdt", "scrub",   "limits",
};

const char *kfsw_log_module_name(enum kfsw_log_module module)
{
	if ((unsigned int)module >= KFSW_LOG_MODULE_COUNT) {
		return "unknown";
	}
	return kfsw_log_module_names[module];
}

int kfsw_log_set_module_level(enum kfsw_log_module module, uint8_t level)
{
	if ((unsigned int)module >= KFSW_LOG_MODULE_COUNT) {
		return -EINVAL;
	}
	if (level > 4U) {
		return -ERANGE;
	}
	kfsw_log_module_levels[module] = level;
	return 0;
}

uint8_t kfsw_log_get_module_level(enum kfsw_log_module module)
{
	if ((unsigned int)module >= KFSW_LOG_MODULE_COUNT) {
		return 4U;
	}
	return kfsw_log_module_levels[module];
}

/* Used by the write path, so not behind the parameter guard. */
static uint8_t kfsw_log_color_value = IS_ENABLED(CONFIG_KFSW_LOG_COLOR);
#if CONFIG_KFSW_LOG_SHELL
static uint8_t kfsw_log_shell_value = 1U;

static void mirror_to_shell(const char *level, const char *message)
{
	/* Shell output is a thread API; the console still covers early boot/ISRs. */
	if (kfsw_log_shell_value == 0U || k_is_in_isr()) {
		return;
	}
	STRUCT_SECTION_FOREACH(shell, sh)
	{
		if (!shell_ready(sh)) {
			continue;
		}
		if (level != NULL) {
			shell_print(sh, "[%s] %s", level, message);
		} else {
			shell_print(sh, "%s", message);
		}
	}
}
#endif

static atomic_t kfsw_log_emitted;
static atomic_t kfsw_log_dropped;

#if CONFIG_KFSW_LOG_REMOTE
/* Read by the remote log server for each read; a parameter when PARAM is built. */
#define KFSW_LOG_REMOTE_DEFAULT_FORMAT                                                             \
	(IS_ENABLED(CONFIG_KFSW_LOG_REMOTE_DEFAULT_DICTIONARY) ? KFSW_LOG_REMOTE_DICTIONARY        \
							       : KFSW_LOG_REMOTE_TEXT)
static uint8_t kfsw_log_remote_format_value = KFSW_LOG_REMOTE_DEFAULT_FORMAT;

uint8_t kfsw_log_remote_format(void)
{
	return kfsw_log_remote_format_value;
}

int kfsw_log_remote_set_format(uint8_t format)
{
	if (format > KFSW_LOG_REMOTE_DICTIONARY) {
		return -ERANGE;
	}
	kfsw_log_remote_format_value = format;
	return 0;
}
#endif

#if CONFIG_KFSW_PARAM
static uint8_t kfsw_log_param_value = CONFIG_KFSW_LOG_MIN_LEVEL;

static int validate_log_level(const union kfsw_param_scalar *value)
{
	return (value->u8 <= 4U) ? 0 : -ERANGE;
}

static void apply_log_level(const union kfsw_param_scalar *value)
{
	if (kfsw_log_set_level(value->u8) != 0) {
		kfsw_log_param_value = CONFIG_KFSW_LOG_MIN_LEVEL;
		(void)kfsw_log_set_level(kfsw_log_param_value);
	}
}

/* Sample the level so the table shows the level in use. */
static void sample_log_level(void *value)
{
	*(uint8_t *)value = kfsw_log_get_level();
}

static void sample_emitted(void *value)
{
	*(uint32_t *)value = (uint32_t)atomic_get(&kfsw_log_emitted);
}

static void sample_dropped(void *value)
{
	*(uint32_t *)value = (uint32_t)atomic_get(&kfsw_log_dropped);
}

static uint32_t kfsw_log_emitted_value;
static uint32_t kfsw_log_dropped_value;

static int validate_log_bool(const union kfsw_param_scalar *value)
{
	return (value->u8 > 1U) ? -ERANGE : 0;
}

#if CONFIG_KFSW_LOG_REMOTE
static int validate_remote_format(const union kfsw_param_scalar *value)
{
	return (value->u8 > KFSW_LOG_REMOTE_DICTIONARY) ? -ERANGE : 0;
}
#endif

static uint8_t kfsw_log_levels_value[KFSW_LOG_MODULE_COUNT];

static void sample_module_levels(void *value)
{
	uint8_t *levels = value;

	for (unsigned int index = 0U; index < KFSW_LOG_MODULE_COUNT; index++) {
		levels[index] = kfsw_log_module_levels[index];
	}
}

static int validate_module_levels(const uint8_t *data, size_t size)
{
	/* Validate the whole array at once. */
	for (size_t index = 0U; index < size; index++) {
		if (data[index] > 4U) {
			return -ERANGE;
		}
	}
	return 0;
}

static void apply_module_levels(const uint8_t *data, size_t size)
{
	for (size_t index = 0U; index < size; index++) {
		(void)kfsw_log_set_module_level((enum kfsw_log_module)index, data[index]);
	}
}

#if CONFIG_KFSW_LOG_HISTORY
static uint32_t history_overwritten;
static uint32_t history_protected_overwritten;
static void sample_history_overwritten(void *value)
{
	struct kfsw_log_history_window window;
	(void)kfsw_log_history_window(1U, &window);
	*(uint32_t *)value = (uint32_t)window.overwritten;
}
static void sample_history_protected_overwritten(void *value)
{
	struct kfsw_log_history_window window;
	(void)kfsw_log_history_window(1U, &window);
	*(uint32_t *)value = window.protected_overwritten;
}
#endif

static const struct kfsw_param_definition log_param_definitions[] = {
	{
		.offset = 0x00U,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_CONFIGURATION | KFSW_PARAM_FLAG_PERSISTENT,
		.name = "log_level",
		.description = "Runtime logging policy value",
		.value = &kfsw_log_param_value,
		.default_value = {.u8 = CONFIG_KFSW_LOG_MIN_LEVEL},
		.validate = validate_log_level,
		.changed = apply_log_level,
		.sample = sample_log_level,
	},
	{
		.offset = 0x10U,
		.type = KFSW_PARAM_DATA,
		.capacity = KFSW_LOG_MODULE_COUNT,
		/* One level per module, in enum kfsw_log_module order. Persistent. */
		.flags = KFSW_PARAM_FLAG_CONFIGURATION | KFSW_PARAM_FLAG_PERSISTENT,
		.name = "log_levels",
		.description = "Minimum level per module, raising the global one for that module",
		.value = kfsw_log_levels_value,
		.validate_data = validate_module_levels,
		.changed_data = apply_module_levels,
		.sample = sample_module_levels,
	},
	{
		.offset = 0x04U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "log_emitted",
		.description = "Messages written since boot",
		.value = &kfsw_log_emitted_value,
		.sample = sample_emitted,
	},
	{
		.offset = 0x08U,
		.type = KFSW_PARAM_U32,
		.flags = KFSW_PARAM_FLAG_READ_ONLY,
		.name = "log_dropped",
		.description = "Messages below the active level, so not written",
		.value = &kfsw_log_dropped_value,
		.sample = sample_dropped,
	},
	{
		.offset = 0x0cU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_CONFIGURATION | KFSW_PARAM_FLAG_LIVE,
		.name = "log_color",
		.description = "Colour log lines by severity; read every line",
		.value = &kfsw_log_color_value,
		.default_value = {.u8 = IS_ENABLED(CONFIG_KFSW_LOG_COLOR)},
		.validate = validate_log_bool,
	},
#if CONFIG_KFSW_LOG_SHELL
	{
		.offset = 0x0dU,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_CONFIGURATION | KFSW_PARAM_FLAG_LIVE,
		.name = "log_shell",
		.description = "Mirror logs to active shells; 0 off, 1 on",
		.value = &kfsw_log_shell_value,
		.default_value = {.u8 = 1U},
		.validate = validate_log_bool,
	},
#endif
#if CONFIG_KFSW_LOG_REMOTE
	{
		.offset = 0x20U,
		.type = KFSW_PARAM_U8,
		.flags = KFSW_PARAM_FLAG_CONFIGURATION | KFSW_PARAM_FLAG_PERSISTENT |
			 KFSW_PARAM_FLAG_LIVE,
		.name = "log_remote_format",
		.description = "How log remote sends messages: 0 text, 1 dictionary",
		.value = &kfsw_log_remote_format_value,
		.default_value = {.u8 = KFSW_LOG_REMOTE_DEFAULT_FORMAT},
		.validate = validate_remote_format,
	},
#endif
#if CONFIG_KFSW_LOG_HISTORY
	{.offset = 0x24U,
	 .type = KFSW_PARAM_U32,
	 .flags = KFSW_PARAM_FLAG_READ_ONLY,
	 .name = "log_history_lost",
	 .description = "Ordinary retained messages replaced",
	 .value = &history_overwritten,
	 .sample = sample_history_overwritten},
	{.offset = 0x28U,
	 .type = KFSW_PARAM_U32,
	 .flags = KFSW_PARAM_FLAG_READ_ONLY,
	 .name = "log_evidence_lost",
	 .description = "Protected retained messages replaced",
	 .value = &history_protected_overwritten,
	 .sample = sample_history_protected_overwritten},
#endif
};

KFSW_PARAM_TABLE_FITS_THE_LINK(log_param_definitions);

const struct kfsw_param_definition_set kfsw_log_param_definitions = {
	.table = KFSW_LOG_PARAM_TABLE_ID,
	.name = KFSW_LOG_PARAM_TABLE_NAME,
	.description = "Log levels, colour and counters",
	.definitions = log_param_definitions,
	.count = ARRAY_SIZE(log_param_definitions),
};
#endif

int kfsw_log_set_level(uint8_t level)
{
	if (level > 4U) {
		return -ERANGE;
	}

	atomic_set(&kfsw_log_level, level);
	return 0;
}

uint8_t kfsw_log_get_level(void)
{
	return (uint8_t)atomic_get(&kfsw_log_level);
}

#define KFSW_LOG_COLOR_RESET "\033[0m"
#define KFSW_LOG_COLOR_ERROR "\033[31m"
#define KFSW_LOG_COLOR_WARNING "\033[33m"
#define KFSW_LOG_COLOR_INFO "\033[37m"
#define KFSW_LOG_COLOR_DEBUG "\033[90m"

static const char *severity_color(uint8_t severity)
{
	if (!IS_ENABLED(CONFIG_KFSW_LOG_COLOR) || (kfsw_log_color_value == 0U)) {
		return "";
	}
	switch (severity) {
	case 3U:
		return KFSW_LOG_COLOR_ERROR;
	case 2U:
		return KFSW_LOG_COLOR_WARNING;
	case 1U:
		return KFSW_LOG_COLOR_INFO;
	default:
		return KFSW_LOG_COLOR_DEBUG;
	}
}

#if CONFIG_KFSW_LOG_SEMIHOST
static void mirror_to_semihost(const char *color, const char *level, const char *message,
			       const char *reset)
{
	char line[KFSW_LOG_MESSAGE_SIZE + sizeof("\033[90m[WARNING] \033[0m\n")];
	BUILD_ASSERT(sizeof(line) <= KFSW_SEMIHOST_MAX_WRITE);
	size_t used = 0U;
	const char *parts[] = {color,
			       level != NULL ? "[" : "",
			       level != NULL ? level : "",
			       level != NULL ? "] " : "",
			       message,
			       reset,
			       "\n"};

	for (size_t i = 0U; i < ARRAY_SIZE(parts); i++) {
		size_t size = strlen(parts[i]);

		if (size > sizeof(line) - used) {
			return;
		}
		memcpy(&line[used], parts[i], size);
		used += size;
	}
	(void)kfsw_semihost_write(line, used);
}
#endif

static void kfsw_log_vwrite(uint8_t module, uint8_t severity, const char *level, const char *format,
			    va_list args, enum kfsw_log_evidence evidence)
{
	char message[KFSW_LOG_MESSAGE_SIZE];
	va_list copy;
	int length;
	size_t i;

	/* A message must pass the global level and its module's level. */
	if (evidence == KFSW_LOG_ORDINARY && (module < KFSW_LOG_MODULE_COUNT) &&
	    (severity < kfsw_log_module_levels[module])) {
		(void)atomic_inc(&kfsw_log_dropped);
		return;
	}
	if (evidence == KFSW_LOG_ORDINARY && severity < kfsw_log_get_level()) {
		/* Count messages dropped by the level filter. */
		(void)atomic_inc(&kfsw_log_dropped);
		return;
	}
	(void)atomic_inc(&kfsw_log_emitted);

	va_copy(copy, args);
	length = vsnprintk(message, sizeof(message), format, copy);
	va_end(copy);

	for (i = 0U; message[i] != '\0'; i++) {
		if ((message[i] == '\n') || (message[i] == '\r')) {
			message[i] = ' ';
		}
	}

#if CONFIG_KFSW_LOG_HISTORY
	kfsw_log_history_append(module, severity, format, args, message,
				(length < 0) || ((size_t)length >= sizeof(message)), evidence);
#else
	ARG_UNUSED(evidence);
	ARG_UNUSED(length);
#endif

	/* The colour wraps the whole line so "[LEVEL] message" stays intact. */
	printk("%s[%s] %s%s\n", severity_color(severity), level, message,
	       (IS_ENABLED(CONFIG_KFSW_LOG_COLOR) && (kfsw_log_color_value != 0U))
		       ? KFSW_LOG_COLOR_RESET
		       : "");
#if CONFIG_KFSW_LOG_SEMIHOST
	mirror_to_semihost(severity_color(severity), level, message,
			   (IS_ENABLED(CONFIG_KFSW_LOG_COLOR) && (kfsw_log_color_value != 0U))
				   ? KFSW_LOG_COLOR_RESET
				   : "");
#endif
#if CONFIG_KFSW_LOG_SHELL
	mirror_to_shell(level, message);
#endif
}

static void write_marker(uint8_t module, uint8_t severity, enum kfsw_log_evidence evidence,
			 const char *format, va_list args)
{
	char message[KFSW_LOG_MESSAGE_SIZE];
	va_list copy;
	int length;

	va_copy(copy, args);
	length = vsnprintk(message, sizeof(message), format, copy);
	va_end(copy);

	(void)atomic_inc(&kfsw_log_emitted);
#if CONFIG_KFSW_LOG_HISTORY
	kfsw_log_history_append(module, severity, format, args, message,
				(length < 0) || ((size_t)length >= sizeof(message)), evidence);
#else
	ARG_UNUSED(module);
	ARG_UNUSED(evidence);
	ARG_UNUSED(severity);
	ARG_UNUSED(length);
#endif
	printk("%s\n", message);
#if CONFIG_KFSW_LOG_SEMIHOST
	mirror_to_semihost("", NULL, message, "");
#endif
#if CONFIG_KFSW_LOG_SHELL
	mirror_to_shell(NULL, message);
#endif
}

void kfsw_log_write_marker(uint8_t module, const char *format, ...)
{
	va_list args;
	va_start(args, format);
	write_marker(module, 1U, KFSW_LOG_ORDINARY, format, args);
	va_end(args);
}

void kfsw_log_write_evidence(uint8_t module, uint8_t severity, enum kfsw_log_evidence evidence,
			     const char *format, ...)
{
	va_list args;
	if (evidence < KFSW_LOG_RESET || evidence > KFSW_LOG_FAULT || severity > 3U) {
		return;
	}
	va_start(args, format);
	if (evidence == KFSW_LOG_RESET) {
		write_marker(module, severity, evidence, format, args);
	} else {
		static const char *const names[] = {"DEBUG", "INFO", "WARNING", "ERROR"};
		kfsw_log_vwrite(module, severity, names[severity], format, args, evidence);
	}
	va_end(args);
}

#if CONFIG_KFSW_LOG_MIN_LEVEL < 4
/*
 * Called by the macros in the header.
 */
void kfsw_log_write(uint8_t module, uint8_t severity, const char *format, ...)
{
	static const char *const names[] = {"DEBUG", "INFO", "WARNING", "ERROR"};
	va_list args;

	if (severity > 3U) {
		return;
	}
	va_start(args, format);
	kfsw_log_vwrite(module, severity, names[severity], format, args, KFSW_LOG_ORDINARY);
	va_end(args);
}
#endif

#if CONFIG_KFSW_CSP && (CONFIG_KFSW_LOG_MIN_LEVEL <= 1)
/* libcsp ends each line itself and colours it; the log does both its own way. */
static void strip_line_formatting(char *text)
{
	size_t read = 0U;
	size_t write = 0U;

	while (text[read] != '\0') {
		if ((text[read] == '\n') || (text[read] == '\r')) {
			read++;
			continue;
		}
		if (text[read] != '\033') {
			text[write++] = text[read++];
			continue;
		}
		while ((text[read] != '\0') && (text[read] != 'm')) {
			read++;
		}
		if (text[read] == 'm') {
			read++;
		}
	}
	text[write] = '\0';
}

/* libcsp prints its packet trace (csp debug on) through this hook. */
void csp_print_func(const char *fmt, ...)
{
	char line[KFSW_LOG_MESSAGE_SIZE];
	va_list args;

	va_start(args, fmt);
	(void)vsnprintk(line, sizeof(line), fmt, args);
	va_end(args);

	strip_line_formatting(line);
	if (line[0] != '\0') {
		kfsw_log_write(KFSW_LOG_MODULE_CSP, 1U, "%s", line);
	}
}
#endif
