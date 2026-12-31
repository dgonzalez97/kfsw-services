#ifndef KFSW_SERVICES_SNAPSHOT_FILE_H
#define KFSW_SERVICES_SNAPSHOT_FILE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Read a whole saved file. size is set only on success, and the caller checks it
 * against its own format. A missing file gives -ENOENT, a directory -EISDIR and a
 * file larger than capacity -EFBIG. Otherwise the first filesystem error is
 * returned, the one from closing included. The buffer may be changed on an error.
 */
int kfsw_snapshot_read(const char *path, uint8_t *buffer, size_t capacity, size_t *size);

#endif
