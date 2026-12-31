#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/fs/fs.h>

#include <kfsw/platform/storage.h>

#include <kfsw/services/snapshot.h>

#include "snapshot_file.h"

/* fs_write is allowed to write less than it was given. */
static int write_all(struct fs_file_t *file, const uint8_t *data, size_t size)
{
	size_t offset = 0U;

	while (offset < size) {
		ssize_t written = fs_write(file, &data[offset], size - offset);

		if (written < 0) {
			return (int)written;
		}
		if (written == 0) {
			return -EIO;
		}
		offset += (size_t)written;
	}
	return 0;
}

int kfsw_snapshot_begin(struct fs_file_t *file, const char *temporary_path)
{
	if ((file == NULL) || (temporary_path == NULL)) {
		return -EINVAL;
	}
	if (!kfsw_storage_is_ready()) {
		return -ENODEV;
	}

	/* A temporary left by an interrupted write would otherwise be appended
	 * to or reopened at its old length.
	 */
	(void)fs_unlink(temporary_path);

	fs_file_t_init(file);
	return fs_open(file, temporary_path, FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
}

int kfsw_snapshot_append(struct fs_file_t *file, const uint8_t *data, size_t size)
{
	return write_all(file, data, size);
}

int kfsw_snapshot_finish(struct fs_file_t *file, const char *path, const char *temporary_path,
			 int result)
{
	int close_result;

	if (result == 0) {
		/* Sync before the rename. */
		result = fs_sync(file);
	}
	close_result = fs_close(file);
	if (result == 0) {
		result = close_result;
	}
	if (result == 0) {
		/* Rename is the atomic step; the target is not unlinked first. */
		result = fs_rename(temporary_path, path);
	}
	if (result != 0) {
		(void)fs_unlink(temporary_path);
	}
	return result;
}

int kfsw_snapshot_write(const char *path, const char *temporary_path, const uint8_t *data,
			size_t size)
{
	struct fs_file_t file;
	int result;

	if ((path == NULL) || (temporary_path == NULL) || (data == NULL)) {
		return -EINVAL;
	}
	result = kfsw_snapshot_begin(&file, temporary_path);
	if (result != 0) {
		return result;
	}
	return kfsw_snapshot_finish(&file, path, temporary_path,
				    kfsw_snapshot_append(&file, data, size));
}

/* fs_read is allowed to return less than it was asked for. */
static int read_to_end(struct fs_file_t *file, uint8_t *buffer, size_t capacity, size_t *size)
{
	uint8_t extra;
	size_t offset = 0U;
	ssize_t count;

	while (offset < capacity) {
		count = fs_read(file, &buffer[offset], capacity - offset);
		if (count <= 0) {
			*size = offset;
			return (int)count;
		}
		offset += (size_t)count;
	}
	*size = offset;
	count = fs_read(file, &extra, 1U);
	return (count > 0) ? -EFBIG : (int)count;
}

int kfsw_snapshot_read(const char *path, uint8_t *buffer, size_t capacity, size_t *size)
{
	struct fs_dirent entry;
	struct fs_file_t file;
	size_t length;
	int close_result;
	int result;

	/* Unlike fs_open, fs_stat does not log an error for a missing file. */
	result = fs_stat(path, &entry);
	if (result != 0) {
		return result;
	}
	fs_file_t_init(&file);
	result = fs_open(&file, path, FS_O_READ);
	if (result != 0) {
		return result;
	}
	result = read_to_end(&file, buffer, capacity, &length);
	close_result = fs_close(&file);
	if (result == 0) {
		result = close_result;
	}
	if (result == 0) {
		*size = length;
	}
	return result;
}
