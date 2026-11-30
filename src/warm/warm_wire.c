#include <errno.h>
#include <string.h>
#include <zephyr/sys/byteorder.h>
#include <kfsw/services/warm.h>

void kfsw_warm_encode(const struct kfsw_warm_message *message, uint8_t *wire)
{
	memset(wire, 0, KFSW_WARM_WIRE_SIZE);
	wire[0] = KFSW_WARM_VERSION;
	wire[1] = (uint8_t)message->core;
	wire[2] = (uint8_t)message->role;
	wire[3] = (uint8_t)message->phase;
	wire[4] = (uint8_t)message->selected;
	wire[5] = (uint8_t)message->target;
	wire[6] = (message->healthy ? 1U : 0U) | (message->released ? 2U : 0U);
	sys_put_be64(message->session, wire + 8);
	sys_put_be64(message->peer_session, wire + 16);
	sys_put_be32(message->sequence, wire + 24);
	sys_put_be32(message->generation, wire + 28);
	sys_put_be32(message->progress, wire + 32);
}

int kfsw_warm_decode(const uint8_t *wire, size_t length, struct kfsw_warm_message *message)
{
	if (wire == NULL || message == NULL || length != KFSW_WARM_WIRE_SIZE ||
	    wire[0] != KFSW_WARM_VERSION || wire[1] > KFSW_WARM_B || wire[2] > KFSW_WARM_SAFE ||
	    wire[3] > KFSW_WARM_COMPLETE || wire[4] > KFSW_WARM_B || wire[5] > KFSW_WARM_B ||
	    wire[6] > 3U || wire[7] != 0U || sys_get_be32(wire + 36) != 0U ||
	    sys_get_be64(wire + 8) == 0U ||
	    ((wire[3] == KFSW_WARM_IDLE) != (sys_get_be32(wire + 28) == 0U))) {
		return -EINVAL;
	}
	*message = (struct kfsw_warm_message){
		.core = wire[1],
		.role = wire[2],
		.phase = wire[3],
		.selected = wire[4],
		.target = wire[5],
		.healthy = (wire[6] & 1U) != 0U,
		.released = (wire[6] & 2U) != 0U,
		.session = sys_get_be64(wire + 8),
		.peer_session = sys_get_be64(wire + 16),
		.sequence = sys_get_be32(wire + 24),
		.generation = sys_get_be32(wire + 28),
		.progress = sys_get_be32(wire + 32),
	};
	return 0;
}
