#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

VER="0.8.15"
TARBALL="toybox-${VER}.tar.gz"
SRC="${CACHE_DIR}/toybox-${VER}"
COMPAT="${CACHE_DIR}/toybox-compat"

echo "=== [Port] Dynamic Toybox ${VER} ==="
port_fetch "https://landley.net/toybox/downloads/${TARBALL}" "${TARBALL}"

rm -rf "${SRC}" "${COMPAT}"
tar -xf "${CACHE_DIR}/${TARBALL}" -C "${CACHE_DIR}"

mkdir -p "${COMPAT}/sys"

cat > "${COMPAT}/sys/statfs.h" <<'H'
#ifndef _EAGLE_COMPAT_SYS_STATFS_H
#define _EAGLE_COMPAT_SYS_STATFS_H
#include <errno.h>
#include <sys/types.h>
struct statfs {
    long f_type, f_bsize, f_frsize;
    unsigned long f_blocks, f_bfree, f_bavail, f_files, f_ffree;
};
static inline int statfs(const char *p, struct statfs *b) { (void)p; (void)b; errno = ENOSYS; return -1; }
static inline int fstatfs(int fd, struct statfs *b) { (void)fd; (void)b; errno = ENOSYS; return -1; }
#endif
H

cat > "${COMPAT}/sys/mount.h" <<'H'
#ifndef _EAGLE_COMPAT_SYS_MOUNT_H
#define _EAGLE_COMPAT_SYS_MOUNT_H
#include <sys/statfs.h>
#endif
H

cat > "${COMPAT}/sys/vfs.h" <<'H'
#ifndef _EAGLE_COMPAT_SYS_VFS_H
#define _EAGLE_COMPAT_SYS_VFS_H
#include <sys/statfs.h>
#endif
H

cat > "${COMPAT}/sys/syscall.h" <<'H'
#ifndef _EAGLE_COMPAT_SYS_SYSCALL_H
#define _EAGLE_COMPAT_SYS_SYSCALL_H
#include <errno.h>
static inline long syscall(long n, ...) { (void)n; errno = ENOSYS; return -1; }
#endif
H

cat > "${COMPAT}/sys/sysmacros.h" <<'H'
#ifndef _EAGLE_COMPAT_SYS_SYSMACROS_H
#define _EAGLE_COMPAT_SYS_SYSMACROS_H
#define major(dev) (((dev) >> 8) & 0xff)
#define minor(dev) ((dev) & 0xff)
#define makedev(maj, min) ((((maj) & 0xff) << 8) | ((min) & 0xff))
#endif
H

cat > "${COMPAT}/pty.h" <<'H'
#ifndef _EAGLE_COMPAT_PTY_H
#define _EAGLE_COMPAT_PTY_H
#include <termios.h>
#include <sys/ioctl.h>
#ifndef TIOCNOTTY
#define TIOCNOTTY 0x5422
#endif
static inline int cfsetspeed(struct termios *t, speed_t s) {
    return (cfsetispeed(t, s) == 0 && cfsetospeed(t, s) == 0) ? 0 : -1;
}
#include <errno.h>
#include <sys/types.h>
static inline ssize_t xattr_get(const char *p, const char *n, void *v, size_t s) { (void)p;(void)n;(void)v;(void)s; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_lget(const char *p, const char *n, void *v, size_t s) { (void)p;(void)n;(void)v;(void)s; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_fget(int fd, const char *n, void *v, size_t s) { (void)fd;(void)n;(void)v;(void)s; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_list(const char *p, char *v, size_t s) { (void)p;(void)v;(void)s; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_llist(const char *p, char *v, size_t s) { (void)p;(void)v;(void)s; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_flist(int fd, char *v, size_t s) { (void)fd;(void)v;(void)s; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_set(const char *p, const char *n, const void *v, size_t s, int f) { (void)p;(void)n;(void)v;(void)s;(void)f; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_lset(const char *p, const char *n, const void *v, size_t s, int f) { (void)p;(void)n;(void)v;(void)s;(void)f; errno = ENOTSUP; return -1; }
static inline ssize_t xattr_fset(int fd, const char *n, const void *v, size_t s, int f) { (void)fd;(void)n;(void)v;(void)s;(void)f; errno = ENOTSUP; return -1; }
#endif
H

cat > "${COMPAT}/mntent.h" <<'H'
#ifndef _EAGLE_COMPAT_MNTENT_H
#define _EAGLE_COMPAT_MNTENT_H
#include <stdio.h>
struct mntent {
    char *mnt_fsname, *mnt_dir, *mnt_type, *mnt_opts;
    int mnt_freq, mnt_passno;
};
static inline FILE *setmntent(const char *f, const char *t) { (void)f; (void)t; return NULL; }
static inline struct mntent *getmntent(FILE *f) { (void)f; return NULL; }
static inline int endmntent(FILE *f) { (void)f; return 1; }
#endif
H

python3 - "${SRC}/lib/portability.c" <<'PYEOF'
import sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()

# 1. xgetmountlist() stub
s = s.replace(
    "  endmntent(fp);\n\n  return mtlist;\n}\n#else\n#error\n#endif",
    "  endmntent(fp);\n\n  return mtlist;\n}\n#elif defined(__eagleos__)\n"
    "struct mtab_list *xgetmountlist(char *path) { (void)path; return 0; }\n#else\n#error\n#endif",
    1,
)

# 2. xnotify_*() stubs
s = s.replace(
    "      return not->fds[2*i+1];\n    }\n  }\n}\n#else\n#error\n#endif",
    "      return not->fds[2*i+1];\n    }\n  }\n}\n#elif defined(__eagleos__)\n"
    "struct xnotify *xnotify_init(int max) { (void)max; return 0; }\n"
    "int xnotify_add(struct xnotify *not, int fd, char *path) { (void)not; (void)fd; (void)path; return -1; }\n"
    "int xnotify_wait(struct xnotify *not, char **path) { (void)not; (void)path; return -1; }\n#else\n#error\n#endif",
    1,
)

# 3. No xattr on EagleOS (same as BSD branch)
s = s.replace(
    "#elif defined(__IsBSD__)\n#warning no xattr support in BSD",
    "#elif defined(__IsBSD__) || defined(__eagleos__)",
    1,
)

# 4. dev_minor / dev_major / dev_makedev already have portable fallbacks right after #error
s = s.replace("#else\n#error\n  return dev&0xff;", "#else\n  return dev&0xff;", 1)
s = s.replace("#else\n#error\n  return dev>>8;", "#else\n  return dev>>8;", 1)
s = s.replace("#else\n#error\n  return (major<<8)|minor;", "#else\n  return (major<<8)|minor;", 1)

# 5. fs_type_name() fallback
s = s.replace(
    "  if (!s) sprintf(s = libbuf, \"0x%x\", (unsigned)statfs->f_type);\n  return s;\n#else\n#error\n#endif",
    "  if (!s) sprintf(s = libbuf, \"0x%x\", (unsigned)statfs->f_type);\n  return s;\n#else\n  (void)statfs;\n  return \"unknown\";\n#endif",
    1,
)

open(p, "w", encoding="utf-8", newline="\n").write(s)
PYEOF

cd "${SRC}"
make allnoconfig

for sym in \
    CONFIG_TOYBOX CONFIG_TOYBOX_HELP CONFIG_TOYBOX_HELP_DASHDASH \
    CONFIG_TOYBOX_FLOAT CONFIG_TOYBOX_FORK \
    CONFIG_BASENAME CONFIG_CAT CONFIG_CMP CONFIG_CUT CONFIG_DATE CONFIG_DIRNAME \
    CONFIG_ECHO CONFIG_ENV CONFIG_FALSE CONFIG_GREP CONFIG_HEAD CONFIG_HELP \
    CONFIG_LS CONFIG_MKDIR CONFIG_MV CONFIG_OD CONFIG_PRINTF CONFIG_PWD CONFIG_RM \
    CONFIG_RMDIR CONFIG_SED CONFIG_SEQ CONFIG_SLEEP CONFIG_SORT CONFIG_SORT_FLOAT \
    CONFIG_STRINGS CONFIG_TAIL CONFIG_TEE CONFIG_TEST CONFIG_TR CONFIG_TRUE \
    CONFIG_UNAME CONFIG_UNIQ CONFIG_WC CONFIG_XARGS CONFIG_YES; do
    sed -i "s/^# ${sym} is not set/${sym}=y/" .config
done

set +o pipefail
yes "" | make oldconfig >/dev/null
set -o pipefail

CROSS_COMPILE="${PREFIX}/bin/${TARGET}-" \
CC=gcc \
HOSTCC=gcc \
CFLAGS="--sysroot=${SYSROOT} -I${COMPAT} -O2 -D_GNU_SOURCE -fPIE" \
LDFLAGS="--sysroot=${SYSROOT} -pie -Wl,-z,noexecstack" \
make -j"${JOBS}"

port_install_bin "${SRC}/toybox" "${REPO_ROOT}/initramfs/bin/toybox"
