#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <csp/csp.h>
#include <csp/csp_iflist.h>
#include <kfsw/comms/csp.h>
#include <kfsw/comms/uart.h>
#include <kfsw/services/warm_csp.h>

#define WARM_RX_BUDGET 4U
BUILD_ASSERT(KFSW_WARM_WIRE_SIZE + 8U <= CSP_BUFFER_SIZE);
BUILD_ASSERT(CONFIG_KFSW_WARM_HEARTBEAT_MS < CONFIG_KFSW_WARM_TIMEOUT_MS);

static K_MUTEX_DEFINE(peer_lock);
static csp_socket_t peer_socket;
static struct kfsw_warm_peer_info status;
static uint16_t peer_node;
static csp_iface_t *peer_interface;
static uint64_t sent_ms;
static bool sent;
static bool started;

static bool route_valid(void)
{
	struct kfsw_csp_route_info route;

	return kfsw_csp_route_lookup(peer_node, &route) == 0 && !route.multiple_interfaces &&
	       route.address == peer_node && route.prefix_length == KFSW_CSP_HOST_BITS &&
	       !route.has_via && strcmp(route.interface_name, peer_interface->name) == 0;
}

static bool find_uart(const struct kfsw_uart_info *info, void *context)
{
	bool *found = context;
	if (info->interface_started && strcmp(info->interface_name, peer_interface->name) == 0) {
		*found = true;
		return false;
	}
	return true;
}

int kfsw_warm_peer_start(enum kfsw_warm_core core, uint64_t session, uint16_t peer,
			 const char *interface_name, uint64_t now_ms)
{
	struct kfsw_csp_info info;
	bool found = false;
	int result;
	k_mutex_lock(&peer_lock, K_FOREVER);
	if (started) {
		result = -EALREADY;
		goto done;
	}
	(void)kfsw_csp_get_info(&info);
	if (!info.initialized || !info.router_running || interface_name == NULL || peer == 0U ||
	    peer >= KFSW_CSP_BROADCAST_ADDRESS || csp_iflist_get_by_addr(peer) != NULL) {
		result = -EINVAL;
		goto done;
	}
	peer_interface = csp_iflist_get_by_name(interface_name);
	peer_node = peer;
	if (peer_interface == NULL || !route_valid()) {
		result = -ENETUNREACH;
		goto done;
	}
	kfsw_uart_visit(find_uart, &found);
	if (!found) {
		result = -ENETUNREACH;
		goto done;
	}
	result = kfsw_warm_init(&status.policy, core, session, now_ms, CONFIG_KFSW_WARM_TIMEOUT_MS,
				CONFIG_KFSW_WARM_HANDOFF_TIMEOUT_MS);
	if (result != 0) {
		goto done;
	}
	peer_socket.opts = CSP_SO_CONN_LESS | CSP_SO_CRC32REQ | KFSW_CSP_AUTHENTICATED_SOCKET;
	if (csp_bind(&peer_socket, CONFIG_KFSW_WARM_CSP_PORT) != CSP_ERR_NONE) {
		result = -EADDRINUSE;
		goto done;
	}
	started = true;
	result = 0;
done:
	k_mutex_unlock(&peer_lock);
	return result;
}

static void receive(uint64_t now_ms)
{
	for (uint32_t count = 0U; count < WARM_RX_BUDGET; count++) {
		struct kfsw_warm_message message;
		csp_packet_t *packet = csp_recvfrom(&peer_socket, 0U);
		if (packet == NULL) {
			break;
		}
		const char *ingress = kfsw_csp_packet_ingress(packet);

		if (ingress == NULL || strcmp(ingress, peer_interface->name) != 0 ||
		    packet->id.dst != peer_interface->addr || packet->id.src != peer_node ||
		    packet->id.sport != CONFIG_KFSW_WARM_CSP_PORT ||
		    kfsw_warm_decode(packet->data, packet->length, &message) != 0 ||
		    kfsw_warm_receive(&status.policy, &message, now_ms) != 0) {
			status.rejected++;
		} else {
			status.rx++;
		}
		csp_buffer_free(packet);
	}
}

static void transmit(uint64_t now_ms)
{
	struct kfsw_warm_message message;
	csp_packet_t *packet;
	if (sent && now_ms - sent_ms < CONFIG_KFSW_WARM_HEARTBEAT_MS) {
		return;
	}
	sent = true;
	sent_ms = now_ms;
	if (!route_valid()) {
		status.route_errors++;
		return;
	}
	packet = csp_buffer_get(KFSW_WARM_WIRE_SIZE);
	if (packet == NULL) {
		status.no_buffer++;
		return;
	}
	kfsw_warm_message(&status.policy, &message);
	kfsw_warm_encode(&message, packet->data);
	packet->length = KFSW_WARM_WIRE_SIZE;
	status.tx++;
	csp_sendto(CSP_PRIO_HIGH, peer_node, CONFIG_KFSW_WARM_CSP_PORT, CONFIG_KFSW_WARM_CSP_PORT,
		   CSP_O_CRC32 | KFSW_CSP_AUTHENTICATED_CONNECTION, packet);
}

void kfsw_warm_peer_poll(uint64_t now_ms, const struct kfsw_warm_inputs *inputs)
{
	k_mutex_lock(&peer_lock, K_FOREVER);
	if (started && inputs != NULL) {
		receive(now_ms);
		kfsw_warm_step(&status.policy, now_ms, inputs);
		transmit(now_ms);
	}
	k_mutex_unlock(&peer_lock);
}

int kfsw_warm_peer_request(void)
{
	int result;
	k_mutex_lock(&peer_lock, K_FOREVER);
	result = started ? kfsw_warm_request(&status.policy) : -EACCES;
	k_mutex_unlock(&peer_lock);
	return result;
}

int kfsw_warm_peer_get_info(struct kfsw_warm_peer_info *info)
{
	int result = 0;
	if (info == NULL) {
		return -EINVAL;
	}
	k_mutex_lock(&peer_lock, K_FOREVER);
	if (!started) {
		result = -EACCES;
	} else {
		*info = status;
	}
	k_mutex_unlock(&peer_lock);
	return result;
}
