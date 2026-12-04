#ifndef KFSW_SERVICES_IDS_H
#define KFSW_SERVICES_IDS_H

/**
 * @file
 * @brief Number bands for every identifier two nodes must agree on.
 *
 * Each repository takes new parameter tables, commands and event sources from
 * its own band, so two repositories cannot give out the same number:
 *
 * - core: k-fsw, kfsw-platform and kfsw-comms. Their parameter tables live in
 *   the k-fsw application, because the platform and comms layers do not depend
 *   on the parameter service.
 * - service: kfsw-services.
 * - module: kfsw-modules.
 *
 * An identifier keeps its number for good; none is moved or reused. The
 * identifier itself is defined beside its owner, as a plain number, and
 * k-fsw/tools/ci/ids.py checks every repository for duplicates and for numbers
 * outside the owner's band. A command ID is a define named
 * KFSW_COMMAND_ID_<NAME>, so the check and the ICD can find it.
 *
 * The command and event source bands are PROVISIONAL: they were drawn around
 * the numbers already in use.
 */

/** Table ID zero is reserved. */
#define KFSW_PARAM_TABLE_INVALID 0U
/** Parameter tables of the core band. */
#define KFSW_PARAM_TABLE_CORE_FIRST 1U
#define KFSW_PARAM_TABLE_CORE_LAST 24U
/** Parameter tables of the service band. */
#define KFSW_PARAM_TABLE_SERVICE_FIRST 25U
#define KFSW_PARAM_TABLE_SERVICE_LAST 49U
/** Parameter tables of the module band. */
#define KFSW_PARAM_TABLE_MODULE_FIRST 50U
#define KFSW_PARAM_TABLE_MODULE_LAST 99U

/** Commands of the core band. */
#define KFSW_COMMAND_ID_CORE_FIRST 1U
#define KFSW_COMMAND_ID_CORE_LAST 15U
/** Commands of the service band. */
#define KFSW_COMMAND_ID_SERVICE_FIRST 16U
#define KFSW_COMMAND_ID_SERVICE_LAST 39U
/** Commands of the module band. */
#define KFSW_COMMAND_ID_MODULE_FIRST 40U
#define KFSW_COMMAND_ID_MODULE_LAST 99U

/**
 * Event sources of the service band. Every source in use is defined by the
 * event service, including KFSW_EVENT_SOURCE_APP, which the composition and
 * modules share. The event service records only the sources it lists.
 */
#define KFSW_EVENT_SOURCE_SERVICE_FIRST 1U
#define KFSW_EVENT_SOURCE_SERVICE_LAST 49U
/** Event sources of the core band. */
#define KFSW_EVENT_SOURCE_CORE_FIRST 50U
#define KFSW_EVENT_SOURCE_CORE_LAST 99U
/** Event sources of the module band. */
#define KFSW_EVENT_SOURCE_MODULE_FIRST 100U
#define KFSW_EVENT_SOURCE_MODULE_LAST 199U

/**
 * Log modules have one band for every repository. They index the level array
 * and the stored levels, so they stay dense and are only appended to
 * enum kfsw_log_module, whichever repository adds one. PROVISIONAL limit.
 */
#define KFSW_LOG_MODULES_MAX 32U

#endif
