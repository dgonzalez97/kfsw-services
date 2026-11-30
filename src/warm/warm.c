#include <errno.h>
#include <string.h>
#include <kfsw/services/warm.h>

static bool newer(uint32_t value, uint32_t previous)
{
	uint32_t distance = value - previous;
	return distance != 0U && distance < UINT32_C(0x80000000);
}

static void safe(struct kfsw_warm *state, enum kfsw_warm_reason reason)
{
	if (state->local.role != KFSW_WARM_SAFE) {
		state->reason = reason;
	}
	state->local.role = KFSW_WARM_SAFE;
	state->select_requested = false;
}

static bool advance_time(struct kfsw_warm *state, uint64_t now_ms)
{
	if (now_ms < state->now_ms) {
		safe(state, KFSW_WARM_CLOCK_REVERSED);
		return false;
	}
	state->now_ms = now_ms;
	return true;
}

int kfsw_warm_init(struct kfsw_warm *state, enum kfsw_warm_core core, uint64_t session,
		   uint64_t now_ms, uint32_t timeout_ms, uint32_t handoff_timeout_ms)
{
	if (state == NULL || (core != KFSW_WARM_A && core != KFSW_WARM_B) || session == 0U ||
	    timeout_ms == 0U || handoff_timeout_ms == 0U) {
		return -EINVAL;
	}
	memset(state, 0, sizeof(*state));
	state->local.core = core;
	state->local.session = session;
	state->now_ms = now_ms;
	state->progress_ms = now_ms;
	state->timeout_ms = timeout_ms;
	state->handoff_timeout_ms = handoff_timeout_ms;
	return 0;
}

static bool role_matches_phase(const struct kfsw_warm_message *message)
{
	if (message->role == KFSW_WARM_SAFE) {
		return true;
	}
	if (message->phase == KFSW_WARM_IDLE) {
		return message->role == KFSW_WARM_BOOT || message->role == KFSW_WARM_ACTIVE ||
		       message->role == KFSW_WARM_STANDBY;
	}
	if (message->phase == KFSW_WARM_COMPLETE) {
		return message->core == message->target ? message->role == KFSW_WARM_ACTIVE
							: message->role == KFSW_WARM_STANDBY;
	}
	if (message->core == message->target) {
		return message->role == KFSW_WARM_STANDBY;
	}
	return message->role == KFSW_WARM_QUIESCING &&
	       (message->phase == KFSW_WARM_REQUEST || message->released);
}

static bool valid(const struct kfsw_warm_message *message)
{
	return role_matches_phase(message) && message->session != 0U &&
	       (message->core == KFSW_WARM_A || message->core == KFSW_WARM_B) &&
	       (message->selected == KFSW_WARM_A || message->selected == KFSW_WARM_B) &&
	       (message->target == KFSW_WARM_A || message->target == KFSW_WARM_B) &&
	       message->role >= KFSW_WARM_BOOT && message->role <= KFSW_WARM_SAFE &&
	       message->phase >= KFSW_WARM_IDLE && message->phase <= KFSW_WARM_COMPLETE &&
	       ((message->phase == KFSW_WARM_IDLE && message->generation == 0U) ||
		(message->phase != KFSW_WARM_IDLE && message->generation != 0U));
}

int kfsw_warm_receive(struct kfsw_warm *state, const struct kfsw_warm_message *message,
		      uint64_t now_ms)
{
	if (state == NULL || message == NULL || !valid(message) ||
	    message->core == state->local.core) {
		return -EINVAL;
	}
	if (!advance_time(state, now_ms)) {
		return -ESTALE;
	}
	if (message->peer_session != state->local.session && message->peer_session != 0U) {
		return -ESTALE;
	}
	if (state->seen_peer && message->session != state->peer.session) {
		safe(state, KFSW_WARM_SESSION_CHANGED);
		return -ECONNRESET;
	}
	if (now_ms - state->progress_ms >= state->timeout_ms) {
		safe(state, KFSW_WARM_TIMEOUT);
	}
	if (state->seen_peer && message->progress != state->peer.progress &&
	    !newer(message->progress, state->peer.progress)) {
		return -ESTALE;
	}
	if (state->seen_peer && !newer(message->sequence, state->peer.sequence)) {
		return -ESTALE;
	}
	if (message->peer_session == 0U && (state->paired || message->role != KFSW_WARM_BOOT ||
					    message->phase != KFSW_WARM_IDLE)) {
		return -ESTALE;
	}
	if (!state->seen_peer || newer(message->progress, state->peer.progress)) {
		state->progress_ms = now_ms;
	}
	state->peer = *message;
	state->seen_peer = true;
	state->local.peer_session = message->session;
	if (message->peer_session == state->local.session) {
		state->paired = true;
	}
	return 0;
}

static bool transferring(const struct kfsw_warm *state)
{
	return state->local.phase >= KFSW_WARM_REQUEST && state->local.phase <= KFSW_WARM_GRANT;
}

static bool same_transfer(const struct kfsw_warm *state)
{
	return state->peer.generation == state->local.generation &&
	       state->peer.target == state->local.target;
}

int kfsw_warm_request(struct kfsw_warm *state)
{
	if (state->local.core != KFSW_WARM_B) {
		return -EPERM;
	}
	if (!state->paired || transferring(state) ||
	    (state->local.role != KFSW_WARM_ACTIVE && state->local.role != KFSW_WARM_STANDBY) ||
	    (state->peer.role != KFSW_WARM_ACTIVE && state->peer.role != KFSW_WARM_STANDBY) ||
	    state->peer.selected != state->local.selected ||
	    state->now_ms - state->progress_ms >= state->timeout_ms) {
		return -EACCES;
	}
	if (state->local.generation == UINT32_MAX) {
		safe(state, KFSW_WARM_GENERATION_EXHAUSTED);
		return -EOVERFLOW;
	}
	state->local.generation++;
	state->local.target = state->local.selected == KFSW_WARM_A ? KFSW_WARM_B : KFSW_WARM_A;
	state->local.phase = KFSW_WARM_REQUEST;
	state->handoff_ms = state->now_ms;
	if (state->local.role == KFSW_WARM_ACTIVE) {
		state->local.role = KFSW_WARM_QUIESCING;
	}
	return 0;
}

static void boot(struct kfsw_warm *state)
{
	if (state->local.selected != KFSW_WARM_A) {
		safe(state, KFSW_WARM_SELECTION_LOST);
	} else if (state->local.core == KFSW_WARM_B && state->inputs.released) {
		state->local.role = KFSW_WARM_STANDBY;
	} else if (state->local.core == KFSW_WARM_A && state->peer.role == KFSW_WARM_STANDBY &&
		   state->peer.released && state->inputs.recovered) {
		state->local.role = KFSW_WARM_ACTIVE;
	}
}

static void transfer(struct kfsw_warm *state)
{
	bool old_owner = state->local.core != state->local.target;
	bool peer_matches = same_transfer(state);

	if (state->local.phase == KFSW_WARM_REQUEST && old_owner && state->inputs.released &&
	    (state->local.core == KFSW_WARM_A ||
	     (peer_matches && state->peer.phase == KFSW_WARM_REQUEST && state->peer.released))) {
		state->local.role = KFSW_WARM_QUIESCING;
		state->local.phase = KFSW_WARM_RELEASE;
	}
	if (state->local.core == KFSW_WARM_B) {
		if (state->local.phase == KFSW_WARM_REQUEST && !old_owner && peer_matches &&
		    state->peer.phase == KFSW_WARM_RELEASE && state->peer.released) {
			state->local.phase = KFSW_WARM_RELEASE;
		}
		if (state->local.phase == KFSW_WARM_RELEASE) {
			state->select_requested = true;
			if (state->local.selected == state->local.target) {
				state->select_requested = false;
				state->local.phase = KFSW_WARM_GRANT;
			}
		}
	} else if (peer_matches && state->peer.phase == KFSW_WARM_GRANT &&
		   state->local.selected == state->local.target) {
		state->local.phase = KFSW_WARM_GRANT;
	}
	if (state->local.phase == KFSW_WARM_GRANT && !old_owner && state->inputs.recovered &&
	    state->local.selected == state->local.core) {
		state->local.role = KFSW_WARM_ACTIVE;
		state->local.phase = KFSW_WARM_COMPLETE;
	}
	if (old_owner && peer_matches && state->peer.phase == KFSW_WARM_COMPLETE &&
	    state->peer.role == KFSW_WARM_ACTIVE && state->local.selected == state->local.target) {
		state->local.role = KFSW_WARM_STANDBY;
		state->local.phase = KFSW_WARM_COMPLETE;
	}
}

void kfsw_warm_step(struct kfsw_warm *state, uint64_t now_ms, const struct kfsw_warm_inputs *inputs)
{
	if (!advance_time(state, now_ms)) {
		return;
	}
	if (state->paired && state->local.role != KFSW_WARM_BOOT &&
	    state->local.selected != inputs->selected &&
	    (!transferring(state) || inputs->selected != state->local.target)) {
		safe(state, KFSW_WARM_SELECTION_LOST);
	}
	state->inputs = *inputs;
	state->local.selected = inputs->selected;
	state->local.healthy = inputs->healthy;
	state->local.released = inputs->released;
	state->local.progress = inputs->progress;
	state->select_requested = false;
	if (state->local.role == KFSW_WARM_SAFE) {
		return;
	}
	if (!inputs->healthy) {
		safe(state, KFSW_WARM_LOCAL_UNHEALTHY);
		return;
	}
	if (inputs->selected != KFSW_WARM_A && inputs->selected != KFSW_WARM_B) {
		safe(state, KFSW_WARM_SELECTION_LOST);
		return;
	}
	if (now_ms - state->progress_ms >= state->timeout_ms) {
		safe(state, KFSW_WARM_TIMEOUT);
		return;
	}
	if (!state->paired) {
		return;
	}
	if (state->peer.role == KFSW_WARM_SAFE || !state->peer.healthy ||
	    (state->local.role == KFSW_WARM_ACTIVE &&
	     (state->peer.role == KFSW_WARM_ACTIVE || !state->peer.released))) {
		safe(state, KFSW_WARM_PEER_UNSAFE);
		return;
	}
	if (state->local.core == KFSW_WARM_A &&
	    (state->local.phase == KFSW_WARM_IDLE || state->local.phase == KFSW_WARM_COMPLETE) &&
	    state->peer.phase == KFSW_WARM_REQUEST &&
	    state->peer.generation == state->local.generation + 1U &&
	    state->peer.target != state->local.selected && state->local.role != KFSW_WARM_BOOT) {
		state->local.generation = state->peer.generation;
		state->local.target = state->peer.target;
		state->local.phase = KFSW_WARM_REQUEST;
		state->handoff_ms = now_ms;
		if (state->local.role == KFSW_WARM_ACTIVE) {
			state->local.role = KFSW_WARM_QUIESCING;
		}
	}
	if (state->local.role == KFSW_WARM_ACTIVE && inputs->selected != state->local.core) {
		safe(state, KFSW_WARM_SELECTION_LOST);
		return;
	}
	if (transferring(state) && state->local.phase >= KFSW_WARM_RELEASE &&
	    state->local.core != state->local.target && !inputs->released) {
		safe(state, KFSW_WARM_RELEASE_LOST);
		return;
	}
	if (transferring(state) && state->local.core == KFSW_WARM_B &&
	    state->local.core == state->local.target && state->local.phase >= KFSW_WARM_RELEASE &&
	    (!same_transfer(state) || !state->peer.released)) {
		safe(state, KFSW_WARM_RELEASE_LOST);
		return;
	}
	if (transferring(state) && now_ms - state->handoff_ms >= state->handoff_timeout_ms) {
		safe(state, KFSW_WARM_HANDOFF_TIMEOUT);
		return;
	}
	if (state->local.role == KFSW_WARM_BOOT) {
		boot(state);
	} else if (transferring(state)) {
		transfer(state);
	}
}

void kfsw_warm_message(struct kfsw_warm *state, struct kfsw_warm_message *message)
{
	*message = state->local;
	state->local.sequence++;
}
