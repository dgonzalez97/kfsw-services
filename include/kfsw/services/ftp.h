#ifndef KFSW_SERVICES_FTP_H
#define KFSW_SERVICES_FTP_H

/**
 * @addtogroup kfsw_services_ftp
 * @{
 */

#include <stdbool.h>
#include <stdint.h>

#if CONFIG_KFSW_PARAM
#include <kfsw/services/parameter.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define KFSW_FTP_MAX_PATH_SIZE 96U
#define KFSW_FTP_CHUNK_SIZE 192U
#define KFSW_FTP_STORAGE_ROOT "/kfsw/ftp"

/**
 * A second, read-only root with the housekeeping files. Writes, renames,
 * deletes and mkdir under it are refused.
 */
#define KFSW_FTP_READONLY_ROOT "/kfsw/hk"

/*
 * Virtual first components that select a root other than KFSW_FTP_STORAGE_ROOT.
 * A listing of "/" shows each one that exists as a directory.
 */
/** Housekeeping sample files, read-only. */
#define KFSW_FTP_HK_PATH "hk"
/** Firmware slots, read-only, with CONFIG_KFSW_FWU_FILES. */
#define KFSW_FTP_BOOT_PATH "boot"
/** RAM scratch volume, writable and empty after every boot, with CONFIG_KFSW_STORAGE_TMP. */
#define KFSW_FTP_TMP_PATH "tmp"
/* Matches the Kconfig range, so a value accepted at runtime is one the
 * composition could have been built with. */
#define KFSW_FTP_TIMEOUT_MIN_MS 1000U
#define KFSW_FTP_TIMEOUT_MAX_MS 120000U

enum kfsw_ftp_entry_type {
	KFSW_FTP_ENTRY_FILE = 1,
	KFSW_FTP_ENTRY_DIRECTORY = 2,
};

struct kfsw_ftp_entry {
	const char *name;
	enum kfsw_ftp_entry_type type;
	uint32_t size;
};

struct kfsw_ftp_stat {
	enum kfsw_ftp_entry_type type;
	uint32_t size;
	uint32_t crc32;
};

struct kfsw_ftp_transfer_result;

/** Extended transfers use new opcodes; unsupported peers fail without fallback. */
struct kfsw_ftp_options {
	uint32_t gap_ms; /**< Delay before every data block, bounded by Kconfig. */
	bool range;      /**< GET only: save exactly this range as a fresh destination. */
	uint32_t offset;
	uint32_t length;
};

/** Latest transfer on one side, retained until the next transfer or reboot.
 * bytes_done includes resumed bytes; rate counts only bytes moved this attempt.
 * active remains true through verification/commit. last_error is a negative errno.
 */
struct kfsw_ftp_status {
	uint32_t request_id;
	uint32_t bytes_done;
	uint32_t bytes_total;
	uint32_t rate_Bps;
	int32_t last_error;
	bool active;
};

/** Nonblocking local snapshot; server=false selects this node's client side. */
int kfsw_ftp_status_local(bool server, struct kfsw_ftp_status *status);
/** Query either side of a node over CSP, or directly for the local node. */
int kfsw_ftp_status_query(uint16_t node, bool server, struct kfsw_ftp_status *status);
int kfsw_ftp_put_ex(uint16_t node, const char *local_path, const char *remote_path,
		    const struct kfsw_ftp_options *options,
		    struct kfsw_ftp_transfer_result *result);
int kfsw_ftp_get_ex(uint16_t node, const char *remote_path, const char *local_path,
		    const struct kfsw_ftp_options *options,
		    struct kfsw_ftp_transfer_result *result);

struct kfsw_ftp_transfer_result {
	uint32_t bytes;
	uint32_t crc32;
	uint32_t duration_ms;
};

/** Lifetime totals for the service. Counters saturate and are never reset. */
struct kfsw_ftp_stats {
	/** Transfers that committed, in either direction. */
	uint32_t transfers;
	/** Transfers that failed or were abandoned. */
	uint32_t failures;
	/** Bytes moved by transfers that committed. */
	uint32_t bytes;
	/** True while the server is handling a transfer. */
	bool busy;
};

typedef bool (*kfsw_ftp_list_visitor_t)(const struct kfsw_ftp_entry *entry, void *context);

/**
 * Event IDs of the file transfer service. IDs are never reused. Transfer
 * payload: peer node as big-endian u16, then the byte count and CRC32 as
 * big-endian u32.
 */
enum kfsw_ftp_event {
	/** An upload committed on the peer. */
	KFSW_EVENT_FTP_PUT_DONE = 1,
	/** A download committed locally. */
	KFSW_EVENT_FTP_GET_DONE = 2,
	/** A transfer failed. Payload: peer node u16, then the errno as i32. */
	KFSW_EVENT_FTP_TRANSFER_FAILED = 3,
};

/** Read the lifetime totals. Returns -EINVAL for a NULL destination. */
int kfsw_ftp_get_stats(struct kfsw_ftp_stats *stats);

/** Reply timeout used by the next transfer; a running one keeps its value. */
uint32_t kfsw_ftp_get_timeout_ms(void);

/**
 * @brief Change the reply timeout used by new transfers.
 *
 * @retval 0 Applied to the next transfer.
 * @retval -ERANGE Outside the range the composition could have been built with.
 */
int kfsw_ftp_set_timeout_ms(uint32_t timeout_ms);

/** Whether a timeout would be accepted, without applying it. */
int kfsw_ftp_check_timeout_ms(uint32_t timeout_ms);

/** Bytes of file data carried per message. */
uint16_t kfsw_ftp_get_chunk_size(void);

/**
 * @brief Change how much file data each message carries.
 *
 * Must fit the build-time buffer. Smaller chunks may help on lossy links.
 *
 * @retval 0 Applied to the next transfer.
 * @retval -ERANGE Zero, or larger than KFSW_FTP_CHUNK_SIZE.
 */
int kfsw_ftp_set_chunk_size(uint16_t chunk_size);

/** Whether a chunk size would be accepted, without applying it. */
int kfsw_ftp_check_chunk_size(uint16_t chunk_size);

/** Prepare the sandboxed local file-transfer root after storage is mounted. */
int kfsw_ftp_init(void);

/** Bind the RDP/CRC32 CSP endpoint and start the static server threads. */
int kfsw_ftp_start(void);

/** Return whether the local service is initialized and accepting connections. */
bool kfsw_ftp_is_started(void);

/** Validate a virtual path using the same rules as the client and server. */
int kfsw_ftp_validate_path(const char *path, bool allow_root);

/**
 * List one directory. Paths are relative to the FTP root.
 *
 * A request addressed to this node's own CSP address is served directly from
 * local storage, without a connection or a route.
 */
int kfsw_ftp_list(uint16_t node, const char *path, kfsw_ftp_list_visitor_t visitor, void *context);

/**
 * Return file/directory metadata and a file CRC32.
 *
 * A request addressed to this node's own CSP address is served locally.
 */
int kfsw_ftp_stat(uint16_t node, const char *path, struct kfsw_ftp_stat *info);

/**
 * Create one directory. Parent directories must already exist.
 *
 * A request addressed to this node's own CSP address is served locally.
 */
int kfsw_ftp_mkdir(uint16_t node, const char *path);

/**
 * Remove one file or empty directory. Directories with entries are refused.
 *
 * A request addressed to this node's own CSP address is served locally.
 */
int kfsw_ftp_remove(uint16_t node, const char *path);

/**
 * Stream a local FTP-root file to a remote FTP-root path.
 *
 * Transfers are between two nodes; this node's own CSP address returns
 * -ENOTSUP.
 *
 * An interrupted transfer leaves a partial file on the receiving node, and the
 * next call for the same file continues from it instead of starting again. The
 * partial is only continued when it belongs to this same content.
 * Firmware PUT stages and verifies without activation and is not resumed. A lost final
 * firmware receipt returns -EINPROGRESS (outcome-unknown); reconcile boot/image
 * state before a new operation. No automatic retry is performed.
 */
int kfsw_ftp_put(uint16_t node, const char *local_path, const char *remote_path,
		 struct kfsw_ftp_transfer_result *result);

/**
 * Stream a remote FTP-root file to a local FTP-root path.
 *
 * Transfers are between two nodes; this node's own CSP address returns
 * -ENOTSUP. Interrupted downloads continue in the same way as uploads, with
 * the partial kept on this node.
 */
int kfsw_ftp_get(uint16_t node, const char *remote_path, const char *local_path,
		 struct kfsw_ftp_transfer_result *result);

#if CONFIG_KFSW_PARAM
/** Parameter table of this service, in the service band. */
#define KFSW_FTP_PARAM_TABLE_ID 29U
/** Parameter table name. */
#define KFSW_FTP_PARAM_TABLE_NAME "ftp"

/** File-transfer counters and settings. */
extern const struct kfsw_param_definition_set kfsw_ftp_param_definitions;
#endif

/** Wire identifier of the optional sensitive-download grant command. */
#define KFSW_COMMAND_ID_FTP_UNLOCK 17U

#if CONFIG_KFSW_FTP_PROTECTED_READ
/** Grant sensitive downloads to this source node for five minutes; replaces prior grant. */
void kfsw_ftp_unlock(uint16_t node);
/** Check a resolved, canonical path against the volatile source-node grant. */
bool kfsw_ftp_read_allowed(uint16_t node, const char *path);
#endif

#ifdef __cplusplus
}
#endif

/** @} */

#endif
