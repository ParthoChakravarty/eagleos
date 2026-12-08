#ifndef EAGLEOS_TARFS_H
#define EAGLEOS_TARFS_H

#include <stdbool.h>
#include <stddef.h>

bool tarfs_unpack(
    const void *archive,
    size_t archive_size,
    size_t *files_out,
    size_t *dirs_out
);

#endif
