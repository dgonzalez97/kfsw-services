#ifndef KFSW_SERVICES_COMMAND_H
#define KFSW_SERVICES_COMMAND_H

/**
 * @addtogroup kfsw_services_command
 * @{
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <kfsw/services/authority.h>

#if CONFIG_KFSW_PARAM
#include <kfsw/services/parameter.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file
 * @brief Commands called by name from the shell and by ID over CSP.
 *
 * Both use the same definition, validation and handler. Definitions are
 * registered at build time, and the registry is fixed before startup ends.
 */

#define KFSW_COMMAND_MAX_ARGS 4U
#define KFSW_COMMAND_MAX_TEXT_SIZE 64U
#define KFSW_COMMAND_MAX_DETAIL_SIZE 96U

/** Argument and result value kinds carried on the wire. */
enum kfsw_command_type {
	KFSW_COMMAND_TYPE_U32 = 1,
	KFSW_COMMAND_TYPE_I32 = 2,
	KFSW_COMMAND_TYPE_TEXT = 3,
};

/* Matches the Kconfig range, so a value accepted at runtime is one the
 * composition could have been built with. */
#define KFSW_COMMAND_TIMEOUT_MIN_MS 1000U
#define KFSW_COMMAND_TIMEOUT_MAX_MS 120000U

/**
 * Command service statistics.
 *
 * The four outcome counters start at zero each boot and are not persisted.
 * Their exported uint32_t values wrap modulo 2^32; they do not saturate.
 * Only recorded dispatch outcomes count. Calls refused before dispatch and
 * dispatches before registry initialization do not count.
 * Classification follows the final status, regardless of whether a handler ran.
 */
struct kfsw_command_stats {
	/** Recorded dispatch outcomes, including pre-handler refusals. */
	uint32_t invoked;
	/** Outcomes with a status other than OK, ACCEPTED, UNKNOWN or DENIED. */
	uint32_t failed;
	/** Outcomes with KFSW_COMMAND_UNKNOWN status. */
	uint32_t unknown;
	/** Outcomes with KFSW_COMMAND_DENIED status. */
	uint32_t rejected;
	/** Commands in the frozen registry. */
	uint16_t registered;
};

/** Outcome of one command invocation. */
enum kfsw_command_status {
	KFSW_COMMAND_OK = 0,
	KFSW_COMMAND_UNKNOWN = 1,
	KFSW_COMMAND_INVALID_ARGUMENT = 2,
	KFSW_COMMAND_DENIED = 3,
	KFSW_COMMAND_BUSY = 4,
	KFSW_COMMAND_FAILED = 5,
	KFSW_COMMAND_UNAVAILABLE = 6,
	/** Effect scheduled; completion must be reconciled after restart. */
	KFSW_COMMAND_ACCEPTED = 7,
	/** Effect may have occurred. Never automatically retry. */
	KFSW_COMMAND_OUTCOME_UNKNOWN = 8,
};

/**
 * Event IDs of the command service. IDs are never reused. Payload: command ID
 * and source node as big-endian u16, then the status byte.
 */
enum kfsw_command_event {
	/** A command ran, whatever its outcome. */
	KFSW_EVENT_COMMAND_INVOKED = 1,
	/** A request named a command this node does not implement. */
	KFSW_EVENT_COMMAND_UNKNOWN = 2,
	/** A request was refused before any handler ran. */
	KFSW_EVENT_COMMAND_REJECTED = 3,
	/** Refusal payload: class at byte 5, flags at 6 (CSP/HMAC/shell bits 0/1/2),
	 * followed by up to nine bytes of the ingress name, zero padded. */
	KFSW_EVENT_COMMAND_AUTHORITY_REFUSED = 4,
};

/** Command flags. */
#define KFSW_COMMAND_FLAG_MUTATING BIT(0)
/** Irreversible effect. Needs KFSW_COMMAND_FLAG_PIN too, or the registry refuses it. */
#define KFSW_COMMAND_FLAG_IRREVERSIBLE BIT(1)
/** With IRREVERSIBLE: the first argument is this node's PIN, as text. It is
 * checked before the handler runs, whatever the sender's node or link. */
#define KFSW_COMMAND_FLAG_PIN BIT(2)
/** Runs beside another handler instead of waiting for it, so a handler that
 * never returns cannot hold it back. The handler must be short and share no
 * state without its own lock. Needs KFSW_COMMAND_FLAG_PIN. */
#define KFSW_COMMAND_FLAG_NO_WAIT BIT(3)

/** Longest claim owner name, including the terminator. */
#define KFSW_COMMAND_CLAIM_NAME_MAX 32U

/**
 * How a claim holder shares the command path with everything else.
 *
 * A claim does not serialize anything by itself: handlers already run one at a
 * time. It decides what happens to an invocation from another thread while the
 * holder is part way through a sequence of them.
 */
enum kfsw_command_claim_mode {
	/** Another thread's invocation is served, and counted as an intrusion. */
	KFSW_COMMAND_CLAIM_SHARED = 0,
	/** Another thread's invocation is refused, naming the holder. */
	KFSW_COMMAND_CLAIM_EXCLUSIVE = 1,
};

/** The claim as a reader sees it. */
struct kfsw_command_claim_state {
	/** Whether a claim is held now. */
	bool held;
	enum kfsw_command_claim_mode mode;
	/** Who holds it, for the operator and for a refusal detail. */
	char owner[KFSW_COMMAND_CLAIM_NAME_MAX];
	/** Invocations from another thread since the claim was taken. */
	uint32_t intrusions;
	/** Invocations refused because the claim was exclusive. */
	uint32_t refusals;
};

/** One validated argument handed to a handler. */
struct kfsw_command_arg {
	enum kfsw_command_type type;
	union {
		uint32_t u32;
		int32_t i32;
		const char *text;
	} value;
};

/** Command result. */
struct kfsw_command_result {
	enum kfsw_command_status status;
	/** Client request correlation. Zero for local calls. */
	uint16_t request_id;
	/** Server ticket for v2; zero for legacy/local calls. Volatile per boot. */
	uint64_t ticket;
	/** Optional short human-readable detail. May be left empty. */
	char detail[KFSW_COMMAND_MAX_DETAIL_SIZE];
};

/**
 * Command implementation.
 *
 * Runs in the caller's thread under the command mutex. Admission waits up to
 * CONFIG_KFSW_COMMAND_ADMISSION_MS, then returns KFSW_COMMAND_BUSY without
 * running the handler. Handler execution time is not limited. Remote requests
 * use the command server thread, not the CSP router. Arguments have been checked
 * for count and type. Text is NUL-terminated and valid only during the call.
 */
typedef int (*kfsw_command_handler_t)(const struct kfsw_command_arg *args, size_t arg_count,
				      const struct kfsw_command_source *source,
				      struct kfsw_command_result *result);

/** One command. */
struct kfsw_command_definition {
	/** Stable numeric identifier used on the wire. Never reused. */
	uint16_t id;
	/** Stable short name used by the shell. */
	const char *name;
	/** Description shown by `cmd list`. */
	const char *help;
	uint32_t flags;
	/** Kind of action named in a refusal record when IRREVERSIBLE is set. */
	enum kfsw_authority_class authority;
	uint8_t arg_count;
	/** Expected type of each argument, in order. */
	const enum kfsw_command_type *arg_types;
	kfsw_command_handler_t handler;
};

/** A compile-time group of command definitions. */
struct kfsw_command_definition_set {
	const struct kfsw_command_definition *commands;
	size_t count;
};

/** Description of one registered command, for enumeration and argument parsing. */
struct kfsw_command_info {
	uint16_t id;
	const char *name;
	const char *help;
	uint32_t flags;
	/** Kind of action named in a refusal record when IRREVERSIBLE is set. */
	enum kfsw_authority_class authority;
	uint8_t arg_count;
	/** Expected type of each argument, so a front end can convert its input. */
	const enum kfsw_command_type *arg_types;
};

typedef bool (*kfsw_command_visitor_t)(const struct kfsw_command_info *info, void *context);

/**
 * @brief Validate and publish the command registry once per boot.
 *
 * A failed build leaves the registry unavailable and may be retried. Once
 * published, the registry cannot be changed. The caller owns the definitions
 * and must keep them, their strings and argument types valid and unchanged
 * for the rest of the boot. The set descriptors are only needed during this call.
 *
 * @param sets Array of definition sets, or NULL if @p set_count is zero.
 * @param set_count Number of sets. Zero publishes an empty registry.
 * @retval 0 Published all commands.
 * @retval -EBUSY Another caller was building the registry.
 * @retval -EALREADY The registry is already published.
 * @retval -EINVAL Invalid set, name, handler, argument types or PIN definition.
 * @retval -E2BIG A command exceeds KFSW_COMMAND_MAX_ARGS.
 * @retval -ENAMETOOLONG A name does not fit in KFSW_COMMAND_MAX_TEXT_SIZE
 *         including the terminator.
 * @retval -EEXIST Duplicate identifier or name.
 * @retval -ENOSPC More commands than CONFIG_KFSW_COMMAND_MAX_COMMANDS.
 */
int kfsw_command_init(const struct kfsw_command_definition_set *const *sets, size_t set_count);

/** Return whether the registry was built successfully. */
bool kfsw_command_is_initialized(void);

/** Visit each registered command. */
void kfsw_command_visit(kfsw_command_visitor_t visitor, void *context);

/**
 * @brief Convert one text argument to the type a command declares.
 *
 * A text argument is not copied: @p text must outlive the invocation.
 *
 * @param text Argument as written.
 * @param type Type the command declares for that position.
 * @param[out] arg Destination.
 * @retval 0 Converted.
 * @retval -EINVAL @p text is not a number where one is required, or a NULL was
 *         given.
 * @retval -ENAMETOOLONG The text is longer than KFSW_COMMAND_MAX_TEXT_SIZE.
 * @retval -ENOTSUP The type is not one this service carries.
 */
int kfsw_command_parse_arg(const char *text, enum kfsw_command_type type,
			   struct kfsw_command_arg *arg);

/** Look up one registered command by name. Returns -ENOENT when absent. */
int kfsw_command_find(const char *name, struct kfsw_command_info *info);

/**
 * How much of a command line may go into a log, for use with "%.*s".
 *
 * The arguments are left out when the command takes a PIN, or when this node
 * does not know it: the line may be for another node, and logs are readable
 * without a PIN.
 *
 * @param line Command line, the name first.
 * @return Number of characters from the start of @p line.
 */
int kfsw_command_log_length(const char *line);

/**
 * Invoke a command on this node by name.
 * Handler results are preserved. A handler return of -EBUSY is mapped to -EIO
 * so callers can distinguish execution from refusal.
 * @retval -EBUSY An exclusive claim refused the call or the admission wait expired;
 * the handler did not run.
 */
int kfsw_command_invoke(const char *name, const struct kfsw_command_arg *args, size_t arg_count,
			struct kfsw_command_result *result);

/**
 * Invoke a command on this node by wire identifier.
 * Handler results are preserved. A handler return of -EBUSY is mapped to -EIO
 * so callers can distinguish execution from refusal.
 * @retval -EBUSY An exclusive claim refused the call or the admission wait expired;
 * the handler did not run.
 */
int kfsw_command_invoke_id(uint16_t id, const struct kfsw_command_arg *args, size_t arg_count,
			   const struct kfsw_command_source *source,
			   struct kfsw_command_result *result);

/**
 * @brief Claim the command path for a sequence of invocations.
 *
 * The calling thread becomes the holder. Its own invocations are unaffected;
 * an invocation from any other thread is served and counted in @ref
 * kfsw_command_claim_state::intrusions when the mode is shared, and refused
 * with KFSW_COMMAND_BUSY naming @p owner when it is exclusive. A command that
 * carries the right PIN is served and counted in both modes.
 *
 * Calling it again from the holder changes the mode and keeps the counters, so
 * a sequence can protect one part of itself.
 *
 * @param mode How to treat another thread's invocation.
 * @param owner Short name of the holder, shown in a refusal and in status.
 * @retval 0 Claimed.
 * @retval -EINVAL @p owner is NULL, empty or longer than the limit.
 * @retval -EBUSY Another thread holds the claim, or a running handler held
 * admission longer than CONFIG_KFSW_COMMAND_ADMISSION_MS.
 */
int kfsw_command_claim_acquire(enum kfsw_command_claim_mode mode, const char *owner);

/**
 * @brief Release a claim held by the calling thread.
 *
 * @retval 0 Released, or nothing was held.
 * @retval -EPERM Another thread holds the claim.
 */
int kfsw_command_claim_release(void);

/** Read the claim. Returns -EINVAL for a NULL destination. */
int kfsw_command_claim_get(struct kfsw_command_claim_state *state);

/** Human-readable name for a status, for shell output and logs. */
const char *kfsw_command_status_name(enum kfsw_command_status status);

/** Read service statistics. Returns -EINVAL for a NULL destination. */
int kfsw_command_get_stats(struct kfsw_command_stats *stats);

#if CONFIG_KFSW_COMMAND_CSP
/** Timeout used by the next remote invocation. */
uint32_t kfsw_command_get_timeout_ms(void);

/** Whether a timeout would be accepted, without applying it. */
int kfsw_command_check_timeout_ms(uint32_t timeout_ms);

/**
 * @brief Change the timeout used by new remote invocations.
 *
 * @retval 0 Applied to the next invocation.
 * @retval -ERANGE Outside the range the composition could have been built with.
 */
int kfsw_command_set_timeout_ms(uint32_t timeout_ms);
#endif

/** Applies console echo; provided by the application. */
typedef void (*kfsw_command_echo_handler_t)(bool enabled);

/**
 * @brief Register the function that applies console echo, and apply the current value.
 */
void kfsw_command_set_echo_handler(kfsw_command_echo_handler_t handler);

/** Whether console echo is enabled. Off by default. */
bool kfsw_command_echo_enabled(void);

/** Change console echo and apply it through the registered handler. */
void kfsw_command_set_echo(bool enabled);

#if defined(CONFIG_KFSW_COMMAND_CSP)

/** Bind the command port and start serving remote requests. */
int kfsw_command_server_start(void);

/**
 * Invoke a command on a remote node by name.
 *
 * The name is resolved against this node's registry to obtain the wire
 * identifier, so both nodes must agree on identifiers. A node that does not
 * implement the identifier answers with KFSW_COMMAND_UNKNOWN. Node 0, and the
 * broadcast address or above, return -EINVAL.
 */
int kfsw_command_invoke_remote(uint16_t node, const char *name, const struct kfsw_command_arg *args,
			       size_t arg_count, struct kfsw_command_result *result);

/**
 * Invoke using a reserved server ticket, with at most three attempts per phase.
 * Requires retry support and entropy on both peers; never falls back to legacy.
 * Irreversible EXECUTE is sent once. A transport failure reports OUTCOME_UNKNOWN
 * and must be reconciled, never automatically retried. Other operations may
 * retry with the same ticket. Tickets are volatile, scoped to this server boot;
 * durable exactly-once across reset is not provided. Calling again is a new operation.
 */
int kfsw_command_invoke_remote_retry(uint16_t node, const char *name,
				     const struct kfsw_command_arg *args, size_t arg_count,
				     struct kfsw_command_result *result);

#endif /* CONFIG_KFSW_COMMAND_CSP */

#if CONFIG_KFSW_PARAM
/** Parameter table of this service, in the service band. */
#define KFSW_COMMAND_PARAM_TABLE_ID 28U
/** Parameter table name. */
#define KFSW_COMMAND_PARAM_TABLE_NAME "command"

/** Command counters and reply timeout. */
extern const struct kfsw_param_definition_set kfsw_command_param_definitions;
#endif

#ifdef __cplusplus
}
#endif

/** @} */

#endif
