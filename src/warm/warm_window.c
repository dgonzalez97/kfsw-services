#include <errno.h>
#include <stddef.h>
#include <kfsw/services/warm.h>

int kfsw_warm_window_init(struct kfsw_warm_window *window, uint64_t last_edge_ms,
			  uint32_t minimum_ms, uint32_t maximum_ms, uint32_t period_ms)
{
	if (window == NULL || period_ms == 0U || minimum_ms > period_ms ||
	    period_ms >= maximum_ms) {
		return -EINVAL;
	}
	*window = (struct kfsw_warm_window){.last_ms = last_edge_ms,
					    .minimum_ms = minimum_ms,
					    .maximum_ms = maximum_ms,
					    .period_ms = period_ms};
	return 0;
}

enum kfsw_warm_kick kfsw_warm_window_check(struct kfsw_warm_window *window, uint64_t now_ms,
					   bool healthy)
{
	if (now_ms < window->last_ms || now_ms - window->last_ms > window->maximum_ms) {
		window->expired = true;
	}
	if (window->expired) {
		return KFSW_WARM_EXPIRED;
	}
	if (!healthy) {
		return KFSW_WARM_UNHEALTHY;
	}
	return now_ms - window->last_ms >= window->period_ms ? KFSW_WARM_KICK : KFSW_WARM_WAIT;
}

int kfsw_warm_window_fed(struct kfsw_warm_window *window, uint64_t now_ms)
{
	if (kfsw_warm_window_check(window, now_ms, true) == KFSW_WARM_EXPIRED) {
		return -ETIME;
	}
	if (now_ms - window->last_ms < window->minimum_ms) {
		return -EAGAIN;
	}
	window->last_ms = now_ms;
	return 0;
}
