#ifndef KFSW_SERVICES_STORAGE_COMMANDS_H
#define KFSW_SERVICES_STORAGE_COMMANDS_H

/**
 * @defgroup kfsw_services_storage_commands Storage commands
 * @ingroup kfsw_services
 *
 * Recovery of a node's saved data from the ground. Destructive commands take the PIN.
 * @{
 */

#include <kfsw/services/command.h>

/** Command `storage_format <pin>`: empty the filesystem, or repair a damaged one. */
#define KFSW_COMMAND_ID_STORAGE_FORMAT 27U
/** Command `param_clear <pin>`: delete the saved parameters; RAM is unchanged. */
#define KFSW_COMMAND_ID_PARAM_CLEAR 28U
/** Command `param_verify <name>` checks a saved value without applying it. */
#define KFSW_COMMAND_ID_PARAM_VERIFY 29U

/** Registered by the application alongside its own set. */
extern const struct kfsw_command_definition_set kfsw_storage_command_definitions;

/** @} */

#endif
