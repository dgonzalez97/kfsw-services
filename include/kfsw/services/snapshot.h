#ifndef KFSW_SERVICES_SNAPSHOT_H
#define KFSW_SERVICES_SNAPSHOT_H

/**
 * @defgroup kfsw_services_snapshot Atomic file replacement
 * @ingroup kfsw_services
 * @{
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Replace a file's contents atomically.
 *
 * Writes a temporary file beside the target, syncs and closes it, then renames
 * it over the target, so a reset during the write leaves the old contents.
 *
 * @param path Target file.
 * @param temporary_path Scratch file beside it, on the same mount.
 * @param data Bytes to write.
 * @param size How many.
 * @retval 0 The target now holds @p data.
 * @retval -ENODEV Storage is not mounted.
 * @retval <0 An errno from the filesystem; the target is unchanged.
 */
int kfsw_snapshot_write(const char *path, const char *temporary_path, const uint8_t *data,
			size_t size);

struct fs_file_t;

/**
 * @brief Start replacing a file's contents piece by piece.
 *
 * For a record that is not held in RAM all at once. Opens a fresh temporary
 * file beside the target. Follow it with kfsw_snapshot_append() for each piece
 * and then, whatever happened, kfsw_snapshot_finish().
 *
 * @param file File object to open; pass the same one to the calls that follow.
 * @param temporary_path Scratch file beside the target, on the same mount.
 * @retval 0 The temporary file is open.
 * @retval -ENODEV Storage is not mounted.
 * @retval <0 An errno from the filesystem; nothing is open.
 */
int kfsw_snapshot_begin(struct fs_file_t *file, const char *temporary_path);

/**
 * @brief Write the next piece.
 *
 * @param file The file opened by kfsw_snapshot_begin().
 * @param data Bytes to write.
 * @param size How many.
 * @retval 0 The piece was written.
 * @retval <0 An errno from the filesystem.
 */
int kfsw_snapshot_append(struct fs_file_t *file, const uint8_t *data, size_t size);

/**
 * @brief Close the temporary file and, if every piece was written, put it in place.
 *
 * @param file The file opened by kfsw_snapshot_begin().
 * @param path Target file.
 * @param temporary_path The scratch file given to kfsw_snapshot_begin().
 * @param result 0, or the error that stopped the appends; the target is then
 *        left alone.
 * @retval 0 The target now holds what was appended.
 * @retval <0 @p result, or an errno from the filesystem; the target is unchanged.
 */
int kfsw_snapshot_finish(struct fs_file_t *file, const char *path, const char *temporary_path,
			 int result);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
