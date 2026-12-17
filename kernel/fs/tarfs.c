#include <eagleos/tarfs.h>
#include <eagleos/errno.h>
#include <eagleos/string.h>
#include <eagleos/vfs.h>

#include <stddef.h>
#include <stdint.h>

#define TAR_BLOCK_SIZE 512U

static bool is_zero_block(const uint8_t *block)
{
    for (size_t i = 0; i < TAR_BLOCK_SIZE; i++) {
        if (block[i] != 0U) {
            return false;
        }
    }
    return true;
}

static uint64_t parse_octal(const uint8_t *field, size_t len)
{
    uint64_t value = 0;
    size_t i = 0;

    while (i < len && (field[i] == ' ' || field[i] == '\0')) {
        i++;
    }

    while (i < len && field[i] >= '0' && field[i] <= '7') {
        value = (value << 3) | (uint64_t)(field[i] - '0');
        i++;
    }

    return value;
}

static size_t bounded_strlen(const char *s, size_t max_len)
{
    size_t len = 0;
    while (len < max_len && s[len] != '\0') {
        len++;
    }
    return len;
}

static void ensure_parent_dirs(const char *full_path)
{
    char partial[VFS_PATH_MAX];
    size_t len = strlen(full_path);
    if (len >= sizeof(partial)) {
        return;
    }

    for (size_t i = 1U; i < len; i++) {
        if (full_path[i] == '/') {
            memcpy(partial, full_path, i);
            partial[i] = '\0';
            (void)vfs_mkdir("/", partial, 0755U);
        }
    }
}

bool tarfs_unpack(
    const void *archive,
    size_t archive_size,
    size_t *files_out,
    size_t *dirs_out
)
{
    if (!vfs_is_initialized() || archive == NULL || archive_size < TAR_BLOCK_SIZE) {
        return false;
    }

    const uint8_t *bytes = (const uint8_t *)archive;
    size_t offset = 0;
    size_t files = 0;
    size_t dirs = 0;

    while (offset + TAR_BLOCK_SIZE <= archive_size) {
        const uint8_t *hdr = bytes + offset;
        if (is_zero_block(hdr)) {
            break;
        }

        /* Verify ustar magic ("ustar" at offset 257). */
        if (memcmp(hdr + 257, "ustar", 5U) != 0) {
            break;
        }

        uint64_t file_size = parse_octal(hdr + 124, 12U);
        uint32_t file_mtime = (uint32_t)parse_octal(hdr + 136, 12U);
        uint32_t mode = (uint32_t)parse_octal(hdr + 100, 8U);
        uint8_t typeflag = hdr[156];

        offset += TAR_BLOCK_SIZE;
        if (file_size > (uint64_t)(archive_size - offset)) {
            break;
        }

        const uint8_t *payload = bytes + offset;
        uint64_t padded = (file_size + (TAR_BLOCK_SIZE - 1U)) & ~(uint64_t)(TAR_BLOCK_SIZE - 1U);
        if (padded > (uint64_t)(archive_size - offset)) {
            offset = archive_size;
        } else {
            offset += (size_t)padded;
        }

        /* Skip PAX extended headers. */
        if (typeflag == 'x' || typeflag == 'g') {
            continue;
        }

        /* Assemble path from optional ustar prefix (345..499) + name (0..99). */
        char raw_path[VFS_PATH_MAX];
        size_t pos = 0;

        const char *prefix = (const char *)(hdr + 345);
        size_t prefix_len = bounded_strlen(prefix, 155U);
        const char *name = (const char *)hdr;
        size_t name_len = bounded_strlen(name, 100U);

        if (prefix_len > 0 && prefix_len + 1U < sizeof(raw_path)) {
            memcpy(raw_path + pos, prefix, prefix_len);
            pos += prefix_len;
            if (raw_path[pos - 1U] != '/') {
                raw_path[pos++] = '/';
            }
        }

        if (pos + name_len >= sizeof(raw_path)) {
            continue;
        }
        memcpy(raw_path + pos, name, name_len);
        pos += name_len;
        raw_path[pos] = '\0';

        /* Normalize against root "/". */
        char full_path[VFS_PATH_MAX];
        if (vfs_normalize_path("/", raw_path, full_path, sizeof(full_path)) < 0) {
            continue;
        }

        if (full_path[0] == '/' && full_path[1] == '\0') {
            continue;
        }

        if (typeflag == '5') {
            ensure_parent_dirs(full_path);
            int rc = vfs_mkdir("/", full_path, mode == 0 ? 0755U : mode);
            if (rc == 0) {
                if (file_mtime != 0U) { (void)vfs_set_mtime("/", full_path, file_mtime); }
                dirs++;
            }
        } else if (typeflag == '0' || typeflag == '\0') {
            ensure_parent_dirs(full_path);
            struct vfs_fd_table *fds = vfs_kernel_fd_table();
            int fd = vfs_open(
                fds,
                "/",
                full_path,
                VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC,
                mode == 0 ? 0644U : mode
            );
            if (fd >= 0) {
                if (file_size > 0) {
                    (void)vfs_write(fds, fd, payload, (size_t)file_size);
                }
                (void)vfs_close(fds, fd);
                if (file_mtime != 0U) { (void)vfs_set_mtime("/", full_path, file_mtime); }
                files++;
            }
        } else if (typeflag == '1') {
            /* USTAR hard link: linkname lives at header offset 157 (100 bytes max). */
            const char *link_raw = (const char *)(hdr + 157);
            size_t link_len = bounded_strlen(link_raw, 100U);
            if (link_len > 0U && link_len < VFS_PATH_MAX) {
                char link_copy[VFS_PATH_MAX];
                memcpy(link_copy, link_raw, link_len);
                link_copy[link_len] = '\0';

                char target_path[VFS_PATH_MAX];
                if (vfs_normalize_path("/", link_copy, target_path, sizeof(target_path)) == 0) {
                    ensure_parent_dirs(full_path);
                    (void)vfs_unlink("/", full_path);
                    if (vfs_link("/", target_path, full_path) == 0) {
                        files++;
                    }
                }
            }
        }
    }

    if (files_out != NULL) {
        *files_out = files;
    }
    if (dirs_out != NULL) {
        *dirs_out = dirs;
    }

    return true;
}
