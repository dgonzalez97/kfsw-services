#ifndef KFSW_SERVICES_LOG_H
#define KFSW_SERVICES_LOG_H

/**
 * @addtogroup kfsw_services_logging
 * @{
 */

#include <stdint.h>

#if CONFIG_KFSW_PARAM
#include <kfsw/services/parameter.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define KFSW_LOG_PRINTF_LIKE(format_index, first_arg)                                              \
	__attribute__((format(printf, format_index, first_arg)))
#else
#define KFSW_LOG_PRINTF_LIKE(format_index, first_arg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Modules a message can be attributed to. The order matches the level array
 * and the snapshot, so don't renumber them.
 */
enum kfsw_log_module {
	KFSW_LOG_MODULE_APP = 0,
	KFSW_LOG_MODULE_BOOT,
	KFSW_LOG_MODULE_LOG,
	KFSW_LOG_MODULE_PARAM,
	KFSW_LOG_MODULE_STORAGE,
	KFSW_LOG_MODULE_CSP,
	KFSW_LOG_MODULE_UART,
	KFSW_LOG_MODULE_FTP,
	KFSW_LOG_MODULE_FWU,
	KFSW_LOG_MODULE_HEALTH,
	KFSW_LOG_MODULE_COMMAND,
	KFSW_LOG_MODULE_EVENT,
	KFSW_LOG_MODULE_RADIO,
	KFSW_LOG_MODULE_HK,
	KFSW_LOG_MODULE_FBO,
	KFSW_LOG_MODULE_CAN,
	KFSW_LOG_MODULE_TABLE,
	KFSW_LOG_MODULE_REMEXEC,
	KFSW_LOG_MODULE_RESMON,
	KFSW_LOG_MODULE_GNDWDT,
	KFSW_LOG_MODULE_SCRUB,
	KFSW_LOG_MODULE_LIMITS,
	KFSW_LOG_MODULE_COUNT,
};

/*
 * Define KFSW_LOG_MODULE before including this header to set a file's module.
 * Files that don't are logged as the application.
 */
#ifndef KFSW_LOG_MODULE
#define KFSW_LOG_MODULE KFSW_LOG_MODULE_APP
#endif

/** Short stable name for a module, as the shell and the docs print it. */
const char *kfsw_log_module_name(enum kfsw_log_module module);

/**
 * @brief Set the minimum level for one module.
 *
 * @retval 0 Applied.
 * @retval -EINVAL Unknown module.
 * @retval -ERANGE Level above 4.
 */
int kfsw_log_set_module_level(enum kfsw_log_module module, uint8_t level);

/**
 * @brief The minimum level one module is held to.
 *
 * Returns the disabled level for a module this build does not know, so a
 * caller that walks the list cannot read past it.
 */
uint8_t kfsw_log_get_module_level(enum kfsw_log_module module);

/**
 * Write one message. Called through the kfsw_log_* macros, not directly.
 *
 * A %s argument must be NUL-terminated even with a precision, as in %.*s: the
 * history keeps a copy of each string from RAM, and that copy reads to the
 * terminator.
 */
void kfsw_log_write(uint8_t module, uint8_t severity, const char *format, ...)
	KFSW_LOG_PRINTF_LIKE(3, 4);

/**
 * @brief Write a marker that scripts look for, such as `@READY`.
 *
 * No level hides a marker. It is kept in the history like any message and
 * printed without a level tag or colour, so the line starts with the marker.
 * Called through kfsw_log_marker(), not directly.
 */
void kfsw_log_write_marker(uint8_t module, const char *format, ...) KFSW_LOG_PRINTF_LIKE(2, 3);
/** Explicit evidence classes; ordinary log severity does not grant protection. */
enum kfsw_log_evidence {
	KFSW_LOG_ORDINARY,
	KFSW_LOG_RESET,
	KFSW_LOG_LASTWORDS,
	KFSW_LOG_FAULT,
};

/** Write explicitly protected evidence, bypassing runtime filters like a marker. */
void kfsw_log_write_evidence(uint8_t module, uint8_t severity, enum kfsw_log_evidence evidence,
			     const char *format, ...) KFSW_LOG_PRINTF_LIKE(4, 5);

/** Write a marker under the calling file's KFSW_LOG_MODULE. */
#define kfsw_log_marker(...) kfsw_log_write_marker(KFSW_LOG_MODULE, __VA_ARGS__)

/** Set the runtime minimum log level (0 DEBUG through 4 disabled). */
int kfsw_log_set_level(uint8_t level);

/** Return the active runtime minimum log level. */
uint8_t kfsw_log_get_level(void);

#if CONFIG_KFSW_PARAM
/** Parameter table of the log service, in the service band. */
#define KFSW_LOG_PARAM_TABLE_ID 25U
/** Parameter table name. */
#define KFSW_LOG_PARAM_TABLE_NAME "log"

/** Parameter definitions of the log service. */
extern const struct kfsw_param_definition_set kfsw_log_param_definitions;
#endif

#if CONFIG_KFSW_LOG_MIN_LEVEL <= 3
/**
 * @brief Log an error message.
 *
 * @param format printf-style format string.
 * @param ... Format arguments.
 */
#if defined(__DOXYGEN__)
void kfsw_log_error(const char *format, ...) KFSW_LOG_PRINTF_LIKE(1, 2);
#else
#define kfsw_log_error(...) kfsw_log_write(KFSW_LOG_MODULE, 3U, __VA_ARGS__)
#endif
#else
#define kfsw_log_error(...)                                                                        \
	do {                                                                                       \
	} while (0)
#endif

#if CONFIG_KFSW_LOG_MIN_LEVEL <= 2
/**
 * @brief Log a warning message.
 *
 * @param format printf-style format string.
 * @param ... Format arguments.
 */
#if defined(__DOXYGEN__)
void kfsw_log_warning(const char *format, ...) KFSW_LOG_PRINTF_LIKE(1, 2);
#else
#define kfsw_log_warning(...) kfsw_log_write(KFSW_LOG_MODULE, 2U, __VA_ARGS__)
#endif
#else
#define kfsw_log_warning(...)                                                                      \
	do {                                                                                       \
	} while (0)
#endif

#if CONFIG_KFSW_LOG_MIN_LEVEL <= 1
/**
 * @brief Log an informational message.
 *
 * @param format printf-style format string.
 * @param ... Format arguments.
 */
#if defined(__DOXYGEN__)
void kfsw_log_info(const char *format, ...) KFSW_LOG_PRINTF_LIKE(1, 2);
#else
#define kfsw_log_info(...) kfsw_log_write(KFSW_LOG_MODULE, 1U, __VA_ARGS__)
#endif
#else
#define kfsw_log_info(...)                                                                         \
	do {                                                                                       \
	} while (0)
#endif

#if CONFIG_KFSW_LOG_MIN_LEVEL <= 0
/**
 * @brief Log a debug message.
 *
 * @param format printf-style format string.
 * @param ... Format arguments.
 */
#if defined(__DOXYGEN__)
void kfsw_log_debug(const char *format, ...) KFSW_LOG_PRINTF_LIKE(1, 2);
#else
#define kfsw_log_debug(...) kfsw_log_write(KFSW_LOG_MODULE, 0U, __VA_ARGS__)
#endif
#else
#define kfsw_log_debug(...)                                                                        \
	do {                                                                                       \
	} while (0)
#endif

#ifdef __cplusplus
}
#endif

#undef KFSW_LOG_PRINTF_LIKE

/** @} */

#endif
