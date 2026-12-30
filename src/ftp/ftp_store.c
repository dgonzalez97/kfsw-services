#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "ftp_internal.h"

/*
 * Storage under the FTP root: path resolution, file CRC, the temporary file and
 * rename, and directory operations. Used by the server and by local requests.
 */

int kfsw_ftp_file_crc(const char *path, struct kfsw_ftp_workspace *workspace, uint32_t *file_size,
		      uint32_t *crc32)
{
	struct fs_file_t file;
	uint32_t size = 0U;
	uint32_t crc = 0U;
	ssize_t bytes_read;
	int close_result;
	int result;

	if ((path == NULL) || (workspace == NULL) || (file_size == NULL) || (crc32 == NULL)) {
		return -EINVAL;
	}
	fs_file_t_init(&file);
	result = fs_open(&file, path, FS_O_READ);
	if (result != 0) {
		return result;
	}
	for (;;) {
		bytes_read = fs_read(&file, workspace->chunk, sizeof(workspace->chunk));
		if (bytes_read < 0) {
			result = (int)bytes_read;
			break;
		}
		if (bytes_read == 0) {
			break;
		}
		if ((uint32_t)bytes_read > UINT32_MAX - size) {
			result = -EFBIG;
			break;
		}
		size += (uint32_t)bytes_read;
		crc = crc32_ieee_update(crc, workspace->chunk, (size_t)bytes_read);
	}
	close_result = fs_close(&file);
	if (result == 0) {
		result = close_result;
	}
	if (result == 0) {
		*file_size = size;
		*crc32 = crc;
	}
	return result;
}

int kfsw_ftp_check_space(const char *path, uint32_t bytes)
{
	struct fs_statvfs volume;
	int result = fs_statvfs(path, &volume);

	if (result != 0) {
		return result;
	}
	if ((uint64_t)volume.f_bfree * volume.f_frsize <
	    (uint64_t)bytes + CONFIG_KFSW_FTP_SPACE_MARGIN_BYTES) {
		return -ENOSPC;
	}
	return 0;
}

int kfsw_ftp_check_transfer_space(const char *path, const char *temporary_path, uint32_t total_size,
				  uint32_t offset)
{
	struct fs_dirent partial;
	struct fs_statvfs volume;
	uint32_t freed = 0U;

	if ((offset == 0U) && (fs_stat(temporary_path, &partial) == 0) &&
	    (fs_statvfs(path, &volume) == 0)) {
		/* Whole blocks only: the last one may be shared or stored inline. */
		freed = (uint32_t)MIN(partial.size - (partial.size % volume.f_frsize),
				      (size_t)total_size);
	}
	return kfsw_ftp_check_space(path, total_size - offset - freed);
}

int kfsw_ftp_make_temporary_path(const char *path, char *temporary_path, size_t temporary_path_size)
{
	static const char suffix[] = ".part";
	size_t path_size;

	if ((path == NULL) || (temporary_path == NULL)) {
		return -EINVAL;
	}
	path_size = strnlen(path, temporary_path_size);
	if ((path_size == temporary_path_size) ||
	    (path_size + sizeof(suffix) > temporary_path_size)) {
		return -ENAMETOOLONG;
	}
	memcpy(temporary_path, path, path_size);
	memcpy(&temporary_path[path_size], suffix, sizeof(suffix));
	return 0;
}

/*
 * A partial upload keeps a note beside it naming the file it will become, so a
 * partial from a different version is not continued into this one. Chunks
 * arrive in order, so the partial's own size is the resume point.
 */
#define KFSW_FTP_PARTIAL_MAGIC 0x4B465450UL /* "KFTP" */
#define KFSW_FTP_PARTIAL_VERSION 1U

/* The note's fields, each a little-endian u32: magic, version, total size,
 * file CRC32, then the CRC32 of the four before it. Little-endian is the
 * layout the note had when it was written as a native struct on every
 * supported target, so a note left by an older image still reads.
 */
#define PARTIAL_NOTE_MAGIC_AT 0U
#define PARTIAL_NOTE_VERSION_AT 4U
#define PARTIAL_NOTE_TOTAL_SIZE_AT 8U
#define PARTIAL_NOTE_CRC32_AT 12U
#define PARTIAL_NOTE_CHECK_AT 16U
#define PARTIAL_NOTE_SIZE 20U

struct partial_note {
	uint32_t total_size;
	uint32_t crc32;
};

static void encode_note(uint8_t *data, const struct partial_note *note)
{
	sys_put_le32(KFSW_FTP_PARTIAL_MAGIC, &data[PARTIAL_NOTE_MAGIC_AT]);
	sys_put_le32(KFSW_FTP_PARTIAL_VERSION, &data[PARTIAL_NOTE_VERSION_AT]);
	sys_put_le32(note->total_size, &data[PARTIAL_NOTE_TOTAL_SIZE_AT]);
	sys_put_le32(note->crc32, &data[PARTIAL_NOTE_CRC32_AT]);
	sys_put_le32(crc32_ieee(data, PARTIAL_NOTE_CHECK_AT), &data[PARTIAL_NOTE_CHECK_AT]);
}

static int decode_note(const uint8_t *data, struct partial_note *note)
{
	if ((sys_get_le32(&data[PARTIAL_NOTE_MAGIC_AT]) != KFSW_FTP_PARTIAL_MAGIC) ||
	    (sys_get_le32(&data[PARTIAL_NOTE_VERSION_AT]) != KFSW_FTP_PARTIAL_VERSION) ||
	    (sys_get_le32(&data[PARTIAL_NOTE_CHECK_AT]) !=
	     crc32_ieee(data, PARTIAL_NOTE_CHECK_AT))) {
		return -EILSEQ;
	}
	note->total_size = sys_get_le32(&data[PARTIAL_NOTE_TOTAL_SIZE_AT]);
	note->crc32 = sys_get_le32(&data[PARTIAL_NOTE_CRC32_AT]);
	return 0;
}

static int make_note_path(const char *path, char *note_path, size_t note_path_size)
{
	static const char suffix[] = ".map";
	size_t path_size;
	int result = kfsw_ftp_make_temporary_path(path, note_path, note_path_size);

	if (result != 0) {
		return result;
	}
	path_size = strnlen(note_path, note_path_size);
	if (path_size + sizeof(suffix) > note_path_size) {
		return -ENAMETOOLONG;
	}
	memcpy(&note_path[path_size], suffix, sizeof(suffix));
	return 0;
}

static int read_note(const char *note_path, struct partial_note *note)
{
	uint8_t data[PARTIAL_NOTE_SIZE];
	struct fs_file_t file;
	ssize_t bytes_read;
	int close_result;
	int result;

	fs_file_t_init(&file);
	result = fs_open(&file, note_path, FS_O_READ);
	if (result != 0) {
		return result;
	}
	bytes_read = fs_read(&file, data, sizeof(data));
	close_result = fs_close(&file);
	if (bytes_read < 0) {
		return (int)bytes_read;
	}
	if (close_result != 0) {
		return close_result;
	}
	if ((size_t)bytes_read != sizeof(data)) {
		return -EILSEQ;
	}
	return decode_note(data, note);
}

int kfsw_ftp_partial_note_read(const char *path, uint32_t *total_size, uint32_t *crc32)
{
	char note_path[KFSW_FTP_FULL_PATH_SIZE];
	struct partial_note note;
	int result;

	if ((path == NULL) || (total_size == NULL) || (crc32 == NULL)) {
		return -EINVAL;
	}
	result = make_note_path(path, note_path, sizeof(note_path));
	if (result == 0) {
		result = read_note(note_path, &note);
	}
	if (result == 0) {
		*total_size = note.total_size;
		*crc32 = note.crc32;
	}
	return result;
}

int kfsw_ftp_partial_resume_point(const char *path, struct kfsw_ftp_workspace *workspace,
				  uint32_t total_size, uint32_t crc32, uint32_t *offset,
				  uint32_t *partial_crc32)
{
	char scratch[KFSW_FTP_FULL_PATH_SIZE];
	struct partial_note note;
	uint32_t partial_size;

	if ((path == NULL) || (workspace == NULL) || (offset == NULL) || (partial_crc32 == NULL)) {
		return -EINVAL;
	}
	*offset = 0U;
	*partial_crc32 = 0U;

	if (make_note_path(path, scratch, sizeof(scratch)) != 0) {
		return 0;
	}
	if (read_note(scratch, &note) != 0) {
		return 0;
	}
	/* A note for a different file is no use, however far that upload got. */
	if ((note.total_size != total_size) || (note.crc32 != crc32)) {
		return 0;
	}
	if (kfsw_ftp_make_temporary_path(path, scratch, sizeof(scratch)) != 0) {
		return 0;
	}
	if (kfsw_ftp_file_crc(scratch, workspace, &partial_size, partial_crc32) != 0) {
		return 0;
	}
	/* Nothing to continue from an empty or already complete partial. */
	if ((partial_size == 0U) || (partial_size >= total_size)) {
		*partial_crc32 = 0U;
		return 0;
	}
	*offset = partial_size;
	return 0;
}

int kfsw_ftp_partial_note_write(const char *path, uint32_t total_size, uint32_t crc32)
{
	char note_path[KFSW_FTP_FULL_PATH_SIZE];
	const struct partial_note note = {
		.total_size = total_size,
		.crc32 = crc32,
	};
	uint8_t data[PARTIAL_NOTE_SIZE];
	struct fs_file_t file;
	ssize_t written;
	int close_result;
	int result = make_note_path(path, note_path, sizeof(note_path));

	if (result != 0) {
		return result;
	}
	encode_note(data, &note);
	fs_file_t_init(&file);
	result = fs_open(&file, note_path, FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
	if (result != 0) {
		return result;
	}
	written = fs_write(&file, data, sizeof(data));
	if (written < 0) {
		result = (int)written;
	} else if ((size_t)written != sizeof(data)) {
		result = -EIO;
	}
	if (result == 0) {
		result = fs_sync(&file);
	}
	close_result = fs_close(&file);
	if (result == 0) {
		result = close_result;
	}
	if (result != 0) {
		(void)fs_unlink(note_path);
	}
	return result;
}

void kfsw_ftp_partial_note_remove(const char *path)
{
	char note_path[KFSW_FTP_FULL_PATH_SIZE];

	if (make_note_path(path, note_path, sizeof(note_path)) == 0) {
		(void)fs_unlink(note_path);
	}
}

int kfsw_ftp_commit_temporary(const char *path, const char *temporary_path, uint32_t actual_size,
			      uint32_t actual_crc32, uint32_t expected_size,
			      uint32_t expected_crc32)
{
	int result;

	if ((path == NULL) || (temporary_path == NULL)) {
		return -EINVAL;
	}
	if ((actual_size != expected_size) || (actual_crc32 != expected_crc32)) {
		result = -EILSEQ;
	} else {
		result = fs_rename(temporary_path, path);
	}
	if (result != 0) {
		(void)fs_unlink(temporary_path);
	}
	/* The partial is gone either way, so its note describes nothing. */
	kfsw_ftp_partial_note_remove(path);
	return result;
}

int kfsw_ftp_local_mkdir(const char *virtual_path, struct kfsw_ftp_workspace *workspace)
{
	int result;

	if (workspace == NULL) {
		return -EINVAL;
	}
	result =
		kfsw_ftp_resolve_write_path(virtual_path, workspace->path, sizeof(workspace->path));
	if (result != 0) {
		return result;
	}
	return fs_mkdir(workspace->path);
}

int kfsw_ftp_local_remove(const char *virtual_path, struct kfsw_ftp_workspace *workspace)
{
	int result;

	if (workspace == NULL) {
		return -EINVAL;
	}
	result =
		kfsw_ftp_resolve_write_path(virtual_path, workspace->path, sizeof(workspace->path));
	if (result != 0) {
		return result;
	}
	result = kfsw_ftp_validate_path(virtual_path, false);
	if (result != 0) {
		return result;
	}
	return fs_unlink(workspace->path);
}

int kfsw_ftp_local_stat(const char *virtual_path, struct kfsw_ftp_workspace *workspace,
			struct kfsw_ftp_stat *info)
{
	struct fs_dirent entry;
	int result;

	if ((workspace == NULL) || (info == NULL)) {
		return -EINVAL;
	}
	result =
		kfsw_ftp_resolve_path(virtual_path, true, workspace->path, sizeof(workspace->path));
	if (result != 0) {
		return result;
	}
	result = fs_stat(workspace->path, &entry);
	if (result != 0) {
		return result;
	}
	if (entry.type == FS_DIR_ENTRY_DIR) {
		info->type = KFSW_FTP_ENTRY_DIRECTORY;
		info->size = 0U;
		info->crc32 = 0U;
		return 0;
	}
	if (entry.type != FS_DIR_ENTRY_FILE) {
		return -ENOTSUP;
	}
	info->type = KFSW_FTP_ENTRY_FILE;
	return kfsw_ftp_file_crc(workspace->path, workspace, &info->size, &info->crc32);
}

int kfsw_ftp_local_list(const char *virtual_path, struct kfsw_ftp_workspace *workspace,
			kfsw_ftp_list_visitor_t visitor, void *context)
{
	struct fs_dir_t directory;
	struct fs_dirent entry;
	bool listing_root;
	int close_result;
	int result;

	if ((workspace == NULL) || (visitor == NULL)) {
		return -EINVAL;
	}
	result =
		kfsw_ftp_resolve_path(virtual_path, true, workspace->path, sizeof(workspace->path));
	if (result != 0) {
		return result;
	}
	listing_root = strcmp(workspace->path, KFSW_FTP_ROOT_PATH) == 0;
	fs_dir_t_init(&directory);
	result = fs_opendir(&directory, workspace->path);
	if (result != 0) {
		return result;
	}
	while (result == 0) {
		struct kfsw_ftp_entry visited;

		result = fs_readdir(&directory, &entry);
		if ((result != 0) || (entry.name[0] == '\0')) {
			break;
		}
		if (strnlen(entry.name, KFSW_FTP_MAX_PATH_SIZE + 1U) > KFSW_FTP_MAX_PATH_SIZE) {
			result = -ENAMETOOLONG;
			break;
		}
		if ((entry.type == FS_DIR_ENTRY_FILE) && (entry.size > UINT32_MAX)) {
			result = -EFBIG;
			break;
		}
		visited.name = entry.name;
		visited.type = (entry.type == FS_DIR_ENTRY_DIR) ? KFSW_FTP_ENTRY_DIRECTORY
								: KFSW_FTP_ENTRY_FILE;
		visited.size = (entry.type == FS_DIR_ENTRY_FILE) ? (uint32_t)entry.size : 0U;
		if (!visitor(&visited, context)) {
			listing_root = false;
			break;
		}
	}
	close_result = fs_closedir(&directory);
	if (result != 0) {
		return result;
	}
	if ((close_result == 0) && listing_root) {
		(void)kfsw_ftp_list_roots(visitor, context);
	}
	return close_result;
}

/* CRC covers only the requested bytes; reject short reads, including a file
 * truncated after the server checked its size. No offset+length arithmetic. */
int kfsw_ftp_range_crc(const char *path, struct kfsw_ftp_workspace *workspace, uint32_t offset,
		       uint32_t length, uint32_t *crc32)
{
	struct fs_file_t file;
	uint32_t crc = 0;
	int result;
	fs_file_t_init(&file);
	result = fs_open(&file, path, FS_O_READ);
	if (result != 0) {
		return result;
	}
	result = fs_seek(&file, offset, FS_SEEK_SET);
	while (result == 0 && length != 0U) {
		ssize_t n = fs_read(&file, workspace->chunk, MIN(length, sizeof(workspace->chunk)));
		if (n <= 0) {
			result = n < 0 ? (int)n : -EIO;
			break;
		}
		crc = crc32_ieee_update(crc, workspace->chunk, n);
		length -= n;
	}
	int closed = fs_close(&file);
	if (result == 0) {
		result = closed;
	}
	if (result == 0) {
		*crc32 = crc;
	}
	return result;
}
