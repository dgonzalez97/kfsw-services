#ifndef KFSW_COMMAND_ADMISSION_H
#define KFSW_COMMAND_ADMISSION_H

#include <zephyr/kernel.h>
#include <kfsw/services/command.h>

/* Optional, synchronous admission check. The caller owns the clocks and the
 * reason for refusing admission. A zero budget still permits immediate entry.
 * Once an execution request has gone to CSP, expiry can only stop retries.
 */
struct kfsw_command_window {
	int32_t (*remaining_ms)(struct kfsw_command_window *window, bool execution_sent);
};

static inline int32_t kfsw_command_budget_ms(struct kfsw_command_window *window, bool sent)
{
	return (window == NULL) ? INT32_MAX : window->remaining_ms(window, sent);
}

int kfsw_command_admission_lock(struct k_mutex *mutex, k_timeout_t wait,
				struct kfsw_command_window *window);

int kfsw_command_invoke_window(const char *name, const struct kfsw_command_arg *args,
			       size_t arg_count, struct kfsw_command_result *result,
			       struct kfsw_command_window *window);

#if CONFIG_KFSW_COMMAND_CSP
int kfsw_command_invoke_remote_window(uint16_t node, const char *name,
				      const struct kfsw_command_arg *args, size_t arg_count,
				      bool retry, struct kfsw_command_result *result,
				      struct kfsw_command_window *window);
#endif

#endif
