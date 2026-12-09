/*
 * EagleOS v0.10.0-10.4 Native Package Manager (/bin/pkg)
 *
 * Format: .pkg (uncompressed POSIX USTAR with mandatory entry #1 PKGINFO)
 * Supports:
 *   - Unified backend for CLI tools (/mnt/bin + /mnt/var/lib/pkg/installed/)
 *     and self-contained .app bundles (/mnt/Applications/<Name>.app/PKGINFO)
 *   - Strict fail-closed validation (rejects macOS xar!, FreeBSD Zstd/XZ,
 *     missing PKGINFO, wrong os/arch, and path traversal)
 *   - Developer tooling: pkg init, pkg init --template, pkg build
 *   - Consumer tooling:  pkg update, search, info, list, install, remove, verify, run
 */
#include "../net/tls_client.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define PKG_FORMAT_ID   "eagleos-pkg-v1"
#define PKG_TARGET_OS   "eagleos"
#define PKG_TARGET_ARCH "x86_64"
#define PKG_TARGET_ABI  "mlibc-0.10"

#define PKG_MAX_DEPS    16U
#define PKG_MAX_ASSETS  32U
#define PKG_MAX_INDEX   128U
#define PKG_MAX_FILES   256U
#define PKG_MAX_DEPTH   16
#define PKG_DEFAULT_REPO "http://10.0.2.2:8000"
#define PKG_DEFAULT_ROOT "/mnt"
#define PKG_DEFAULT_CONF "/etc/pkg.conf"

/* Global runtime paths (overridable via EAGLEOS_PKG_ROOT / EAGLEOS_PKG_REPO / /etc/pkg.conf) */
static char g_root[256] = PKG_DEFAULT_ROOT;
static char g_repo[512] = PKG_DEFAULT_REPO;

/* -------------------------------------------------------------------------
 * Utility helpers
 * ------------------------------------------------------------------------- */
static int ascii_strncasecmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb || ca == 0) { return ca - cb; }
    }
    return 0;
}

static bool ascii_contains_ci(const char *hay, const char *needle)
{
    if (!needle || needle[0] == '\0') { return true; }
    if (!hay) { return false; }
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        if (ascii_strncasecmp(p, needle, nlen) == 0) { return true; }
    }
    return false;
}

/* Numeric semver comparison (major.minor.patch[-pre]): returns <0, 0, or >0. */
static int cmp_semver(const char *a, const char *b)
{
    if (!a) { a = ""; }
    if (!b) { b = ""; }
    const char *pa = a;
    const char *pb = b;

    while ((*pa != '\0' && *pa != '-') || (*pb != '\0' && *pb != '-')) {
        unsigned long va = 0UL;
        unsigned long vb = 0UL;
        while (*pa >= '0' && *pa <= '9') {
            va = va * 10UL + (unsigned long)(*pa - '0');
            pa++;
        }
        while (*pb >= '0' && *pb <= '9') {
            vb = vb * 10UL + (unsigned long)(*pb - '0');
            pb++;
        }
        if (va != vb) { return (va < vb) ? -1 : 1; }
        if (*pa == '.') { pa++; }
        if (*pb == '.') { pb++; }
        /* Guard against non-numeric characters before '-' */
        if (*pa != '\0' && *pa != '-' && (*pa < '0' || *pa > '9')) {
            return strcmp(pa, pb);
        }
        if (*pb != '\0' && *pb != '-' && (*pb < '0' || *pb > '9')) {
            return strcmp(pa, pb);
        }
    }

    /* Pre-release (-alpha/-rc1) sorts lower than final release */
    bool a_pre = (*pa == '-');
    bool b_pre = (*pb == '-');
    if (a_pre && !b_pre) { return -1; }
    if (!a_pre && b_pre) { return 1; }
    if (a_pre && b_pre) { return strcmp(pa + 1, pb + 1); }
    return 0;
}


static void trim_inplace(char *s)
{
    if (!s) { return; }
    char *start = s;
    while (*start && isspace((unsigned char)*start)) { start++; }
    if (start != s) { memmove(s, start, strlen(start) + 1U); }
    size_t len = strlen(s);
    while (len > 0U && isspace((unsigned char)s[len - 1U])) {
        s[--len] = '\0';
    }
}

static void strip_toml_comment(char *line)
{
    bool in_quote = false;
    for (char *p = line; *p != '\0'; p++) {
        if (*p == '"' && (p == line || p[-1] != '\\')) {
            in_quote = !in_quote;
        } else if (*p == '#' && !in_quote) {
            *p = '\0';
            break;
        }
    }
}

static bool parse_quoted_string(const char *val, char *out, size_t cap)
{
    while (*val && isspace((unsigned char)*val)) { val++; }
    if (*val != '"') { return false; }
    val++;
    size_t pos = 0U;
    while (*val && *val != '"') {
        if (*val == '\\' && val[1] != '\0') {
            val++;
            char c = *val;
            if (c == 'n') { c = '\n'; }
            else if (c == 't') { c = '\t'; }
            if (pos + 1U < cap) { out[pos++] = c; }
        } else {
            if (pos + 1U < cap) { out[pos++] = *val; }
        }
        val++;
    }
    if (*val != '"') { return false; }
    out[pos] = '\0';
    return true;
}

static size_t parse_string_array(const char *val, char out[][128], size_t max_items)
{
    const char *p = strchr(val, '[');
    if (!p) { return 0U; }
    p++;
    size_t count = 0U;
    while (*p != '\0' && *p != ']' && count < max_items) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) { p++; }
        if (*p == ']' || *p == '\0') { break; }
        if (*p == '"') {
            p++;
            size_t pos = 0U;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1] != '\0') { p++; }
                if (pos + 1U < 128U) { out[count][pos++] = *p; }
                p++;
            }
            out[count][pos] = '\0';
            if (*p == '"') { p++; }
            if (out[count][0] != '\0') { count++; }
        } else {
            while (*p && *p != ',' && *p != ']') { p++; }
        }
    }
    return count;
}

static bool is_valid_pkg_name(const char *name)
{
    if (!name || name[0] == '\0' || strlen(name) > 63U) { return false; }
    if (name[0] == '.' || name[0] == '-') { return false; }
    for (const char *p = name; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.')) {
            return false;
        }
    }
    if (strstr(name, "..") != NULL) { return false; }
    return true;
}

static bool is_safe_rel_path(const char *path)
{
    if (!path || path[0] == '\0' || path[0] == '/') { return false; }
    const char *p = path;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 2U && p[0] == '.' && p[1] == '.') { return false; }
        if (!slash) { break; }
        p = slash + 1;
    }
    return true;
}

static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static bool mkdir_p(const char *path)
{
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0U || len >= sizeof(tmp)) { return false; }
    memcpy(tmp, path, len + 1U);

    for (size_t i = 1U; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return false;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool mkdir_parents(const char *filepath)
{
    char tmp[512];
    size_t len = strlen(filepath);
    if (len == 0U || len >= sizeof(tmp)) { return false; }
    memcpy(tmp, filepath, len + 1U);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) { return true; }
    *slash = '\0';
    return mkdir_p(tmp);
}

static bool rm_rf(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return (errno == ENOENT);
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0;
    }

    /*
     * Snapshot all directory entries and close DIR* BEFORE unlinking anything.
     * Index-based filesystems (such as ext2 readdir) shift remaining entries
     * when an entry is unlinked mid-iteration; also delete PKGINFO last so a
     * partial failure never orphans an installed .app bundle.
     */
    DIR *d = opendir(path);
    if (!d) { return false; }

    size_t cap = 16U;
    size_t count = 0U;
    char **names = (char **)malloc(cap * sizeof(char *));
    if (!names) { closedir(d); return false; }

    bool ok = true;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (count == cap) {
            size_t new_cap = cap * 2U;
            char **grown = (char **)realloc(names, new_cap * sizeof(char *));
            if (!grown) { ok = false; break; }
            names = grown;
            cap = new_cap;
        }
        size_t nlen = strlen(ent->d_name) + 1U;
        names[count] = (char *)malloc(nlen);
        if (!names[count]) { ok = false; break; }
        memcpy(names[count], ent->d_name, nlen);
        count++;
    }
    closedir(d);

    bool has_pkginfo = false;
    char child[512];
    for (size_t i = 0U; i < count; i++) {
        if (strcmp(names[i], "PKGINFO") == 0) {
            has_pkginfo = true;
            free(names[i]);
            continue;
        }
        int n = snprintf(child, sizeof(child), "%.255s/%.250s", path, names[i]);
        free(names[i]);
        if (n <= 0 || (size_t)n >= sizeof(child)) { ok = false; continue; }
        if (!rm_rf(child)) { ok = false; }
    }
    free(names);

    if (ok && has_pkginfo) {
        int n = snprintf(child, sizeof(child), "%.255s/PKGINFO", path);
        if (n <= 0 || (size_t)n >= sizeof(child) || unlink(child) != 0) {
            ok = false;
        }
    }

    if (ok && rmdir(path) != 0) { ok = false; }
    return ok;
}

static bool path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static void load_config(void)
{
    FILE *fp = fopen(PKG_DEFAULT_CONF, "r");
    if (fp != NULL) {
        char line[512];
        while (fgets(line, sizeof(line), fp) != NULL) {
            strip_toml_comment(line);
            trim_inplace(line);
            if (line[0] == '\0' || line[0] == '[') { continue; }
            char *eq = strchr(line, '=');
            if (!eq) { continue; }
            *eq = '\0';
            char *key = line;
            char *val = eq + 1;
            trim_inplace(key);
            trim_inplace(val);
            if (strcmp(key, "repo") == 0) {
                (void)parse_quoted_string(val, g_repo, sizeof(g_repo));
            } else if (strcmp(key, "root") == 0) {
                (void)parse_quoted_string(val, g_root, sizeof(g_root));
            }
        }
        fclose(fp);
    }

    const char *env_root = getenv("EAGLEOS_PKG_ROOT");
    if (env_root && env_root[0] != '\0') {
        snprintf(g_root, sizeof(g_root), "%.255s", env_root);
    }
    const char *env_repo = getenv("EAGLEOS_PKG_REPO");
    if (env_repo && env_repo[0] != '\0') {
        snprintf(g_repo, sizeof(g_repo), "%.511s", env_repo);
    }
}

/* -------------------------------------------------------------------------
 * Metadata Structures (PKGINFO / EaglePkg.toml / INDEX.toml)
 * ------------------------------------------------------------------------- */
struct pkg_meta {
    char format[64];
    char os[32];
    char arch[32];
    char abi[32];
    char name[64];
    char version[32];
    char type[16];        /* "cli" or "app" */
    char description[256];
    char bundle[128];     /* app only, e.g. "HelloApp.app" */
    char entry[256];      /* binary path in manifest or relative entry in PKGINFO */
    char icon[256];       /* optional icon path */
    char filename[128];   /* INDEX.toml archive filename */
    uint64_t size;        /* INDEX.toml archive size */
    char requires[PKG_MAX_DEPS][128];
    size_t requires_count;
    char assets[PKG_MAX_ASSETS][128];
    size_t assets_count;
};

static bool parse_pkg_toml_text(const char *text, struct pkg_meta *m)
{
    memset(m, 0, sizeof(*m));
    char section[64] = "";

    const char *cur = text;
    while (*cur != '\0') {
        const char *nl = strchr(cur, '\n');
        size_t len = nl ? (size_t)(nl - cur) : strlen(cur);
        char line[512];
        if (len >= sizeof(line)) { len = sizeof(line) - 1U; }
        memcpy(line, cur, len);
        line[len] = '\0';
        cur = nl ? (nl + 1) : (cur + len);

        strip_toml_comment(line);
        trim_inplace(line);
        if (line[0] == '\0') { continue; }

        if (line[0] == '[') {
            char *rb = strchr(line, ']');
            if (rb) {
                *rb = '\0';
                snprintf(section, sizeof(section), "%.63s", line + 1);
                trim_inplace(section);
            }
            continue;
        }

        char *eq = strchr(line, '=');
        if (!eq) { continue; }
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_inplace(key);
        trim_inplace(val);

        if (strcmp(key, "format") == 0) {
            (void)parse_quoted_string(val, m->format, sizeof(m->format));
        } else if (strcmp(key, "os") == 0) {
            (void)parse_quoted_string(val, m->os, sizeof(m->os));
        } else if (strcmp(key, "arch") == 0) {
            (void)parse_quoted_string(val, m->arch, sizeof(m->arch));
        } else if (strcmp(key, "abi") == 0) {
            (void)parse_quoted_string(val, m->abi, sizeof(m->abi));
        } else if (strcmp(key, "name") == 0) {
            (void)parse_quoted_string(val, m->name, sizeof(m->name));
        } else if (strcmp(key, "version") == 0) {
            (void)parse_quoted_string(val, m->version, sizeof(m->version));
        } else if (strcmp(key, "type") == 0) {
            (void)parse_quoted_string(val, m->type, sizeof(m->type));
        } else if (strcmp(key, "description") == 0) {
            (void)parse_quoted_string(val, m->description, sizeof(m->description));
        } else if (strcmp(key, "bundle") == 0) {
            (void)parse_quoted_string(val, m->bundle, sizeof(m->bundle));
        } else if (strcmp(key, "binary") == 0 || strcmp(key, "entry") == 0) {
            (void)parse_quoted_string(val, m->entry, sizeof(m->entry));
        } else if (strcmp(key, "icon") == 0) {
            (void)parse_quoted_string(val, m->icon, sizeof(m->icon));
        } else if (strcmp(key, "filename") == 0) {
            (void)parse_quoted_string(val, m->filename, sizeof(m->filename));
        } else if (strcmp(key, "size") == 0) {
            m->size = (uint64_t)strtoull(val, NULL, 10);
        } else if (strcmp(key, "requires") == 0) {
            m->requires_count = parse_string_array(val, m->requires, PKG_MAX_DEPS);
        } else if (strcmp(key, "assets") == 0) {
            m->assets_count = parse_string_array(val, m->assets, PKG_MAX_ASSETS);
        }
    }

    return true;
}

static bool parse_pkg_toml_file(const char *path, struct pkg_meta *m)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) { return false; }
    char buf[8192];
    size_t n = fread(buf, 1U, sizeof(buf) - 1U, fp);
    fclose(fp);
    buf[n] = '\0';
    return parse_pkg_toml_text(buf, m);
}

static bool validate_pkginfo_strict(const struct pkg_meta *m, const char *source_label)
{
    if (strcmp(m->format, PKG_FORMAT_ID) != 0) {
        fprintf(stderr, "pkg: %s: invalid or missing format='%s' (expected '%s')\n",
                source_label, m->format, PKG_FORMAT_ID);
        return false;
    }
    if (strcmp(m->os, PKG_TARGET_OS) != 0) {
        fprintf(stderr, "pkg: %s: package is for os='%s', not '%s'\n",
                source_label, m->os, PKG_TARGET_OS);
        return false;
    }
    if (strcmp(m->arch, PKG_TARGET_ARCH) != 0 && strcmp(m->arch, "any") != 0) {
        fprintf(stderr, "pkg: %s: unsupported architecture '%s' (expected '%s' or 'any')\n",
                source_label, m->arch, PKG_TARGET_ARCH);
        return false;
    }
    if (!is_valid_pkg_name(m->name)) {
        fprintf(stderr, "pkg: %s: invalid package name '%s'\n", source_label, m->name);
        return false;
    }
    if (m->version[0] == '\0') {
        fprintf(stderr, "pkg: %s: missing package version\n", source_label);
        return false;
    }
    if (strcmp(m->type, "cli") != 0 && strcmp(m->type, "app") != 0) {
        fprintf(stderr, "pkg: %s: invalid package type '%s' (must be 'cli' or 'app')\n",
                source_label, m->type);
        return false;
    }
    if (strcmp(m->type, "app") == 0) {
        size_t blen = strlen(m->bundle);
        if (blen < 5U || strcmp(m->bundle + blen - 4U, ".app") != 0 ||
            strchr(m->bundle, '/') != NULL || strstr(m->bundle, "..") != NULL) {
            fprintf(stderr, "pkg: %s: app package has invalid bundle name '%s'\n",
                    source_label, m->bundle);
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * USTAR Reader / Writer & Strict Fail-Closed Validator
 * ------------------------------------------------------------------------- */
struct ustar_header {
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char chksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
    char uname[32];
    char gname[32];
    char devmajor[8];
    char devminor[8];
    char prefix[155];
    char pad[12];
};

static bool is_zero_block(const uint8_t blk[512])
{
    for (size_t i = 0U; i < 512U; i++) {
        if (blk[i] != 0U) { return false; }
    }
    return true;
}

static uint64_t parse_octal(const char *s, size_t n)
{
    uint64_t val = 0ULL;
    size_t i = 0U;
    while (i < n && (s[i] == ' ' || s[i] == '\0')) { i++; }
    while (i < n && s[i] >= '0' && s[i] <= '7') {
        val = (val << 3) | (uint64_t)(s[i] - '0');
        i++;
    }
    return val;
}

static bool ustar_verify_checksum(const uint8_t blk[512])
{
    const struct ustar_header *h = (const struct ustar_header *)blk;
    uint64_t stored = parse_octal(h->chksum, sizeof(h->chksum));
    uint64_t sum = 0ULL;
    for (size_t i = 0U; i < 512U; i++) {
        if (i >= 148U && i < 156U) { sum += ' '; }
        else { sum += blk[i]; }
    }
    return sum == stored;
}

static void ustar_full_path(const struct ustar_header *h, char out[260])
{
    char pfx[156];
    char nm[101];
    memcpy(pfx, h->prefix, 155U); pfx[155] = '\0';
    memcpy(nm, h->name, 100U);    nm[100] = '\0';
    if (pfx[0] != '\0') {
        snprintf(out, 260, "%s/%s", pfx, nm);
    } else {
        snprintf(out, 260, "%s", nm);
    }
    /* Normalize leading "./" */
    while (strncmp(out, "./", 2) == 0) {
        memmove(out, out + 2, strlen(out + 2) + 1U);
    }
}

static void ustar_fill_header(struct ustar_header *h, const char *rel_path,
                              uint32_t mode, uint64_t size, char typeflag)
{
    memset(h, 0, sizeof(*h));
    size_t plen = strlen(rel_path);
    if (plen <= 99U) {
        memcpy(h->name, rel_path, plen);
    } else {
        /* Split across prefix/name if > 99 chars */
        const char *split = strchr(rel_path + (plen - 99U), '/');
        if (split && (size_t)(split - rel_path) <= 155U) {
            size_t p_len = (size_t)(split - rel_path);
            memcpy(h->prefix, rel_path, p_len);
            snprintf(h->name, sizeof(h->name), "%.99s", split + 1);
        } else {
            snprintf(h->name, sizeof(h->name), "%.99s", rel_path);
        }
    }
    snprintf(h->mode, sizeof(h->mode), "%07o", (unsigned)(mode & 07777U));
    snprintf(h->uid, sizeof(h->uid), "%07o", 0U);
    snprintf(h->gid, sizeof(h->gid), "%07o", 0U);
    snprintf(h->size, sizeof(h->size), "%011llo", (unsigned long long)size);
    snprintf(h->mtime, sizeof(h->mtime), "%011o", 0U);
    memset(h->chksum, ' ', sizeof(h->chksum));
    h->typeflag = typeflag;
    memcpy(h->magic, "ustar", 6U);
    h->version[0] = '0';
    h->version[1] = '0';
    snprintf(h->uname, sizeof(h->uname), "root");
    snprintf(h->gname, sizeof(h->gname), "root");

    const uint8_t *raw = (const uint8_t *)h;
    uint32_t sum = 0U;
    for (size_t i = 0U; i < 512U; i++) { sum += raw[i]; }
    snprintf(h->chksum, sizeof(h->chksum), "%06o", (unsigned)sum);
    h->chksum[6] = '\0';
    h->chksum[7] = ' ';
}

static bool ustar_write_buffer_entry(FILE *out, const char *rel_path,
                                     const void *data, size_t len, uint32_t mode)
{
    struct ustar_header h;
    ustar_fill_header(&h, rel_path, mode, (uint64_t)len, '0');
    if (fwrite(&h, 1U, 512U, out) != 512U) { return false; }
    if (len > 0U && fwrite(data, 1U, len, out) != len) { return false; }
    size_t pad = (512U - (len % 512U)) % 512U;
    if (pad > 0U) {
        uint8_t zeros[512];
        memset(zeros, 0, pad);
        if (fwrite(zeros, 1U, pad, out) != pad) { return false; }
    }
    return true;
}

static bool ustar_write_dir_entry(FILE *out, const char *rel_path, uint32_t mode)
{
    char dpath[260];
    size_t len = strlen(rel_path);
    if (len == 0U || len >= sizeof(dpath) - 2U) { return false; }
    memcpy(dpath, rel_path, len);
    if (dpath[len - 1U] != '/') { dpath[len++] = '/'; }
    dpath[len] = '\0';

    struct ustar_header h;
    ustar_fill_header(&h, dpath, mode, 0ULL, '5');
    return fwrite(&h, 1U, 512U, out) == 512U;
}

static bool ustar_write_file_entry(FILE *out, const char *rel_path,
                                   const char *src_path, uint32_t mode)
{
    struct stat st;
    if (stat(src_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "pkg: cannot stat regular file '%s'\n", src_path);
        return false;
    }
    FILE *in = fopen(src_path, "rb");
    if (!in) {
        fprintf(stderr, "pkg: cannot open '%s': %s\n", src_path, strerror(errno));
        return false;
    }

    uint64_t fsize = (uint64_t)st.st_size;
    struct ustar_header h;
    ustar_fill_header(&h, rel_path, mode, fsize, '0');
    if (fwrite(&h, 1U, 512U, out) != 512U) { fclose(in); return false; }

    uint8_t buf[4096];
    uint64_t rem = fsize;
    while (rem > 0ULL) {
        size_t want = (rem < sizeof(buf)) ? (size_t)rem : sizeof(buf);
        size_t got = fread(buf, 1U, want, in);
        if (got != want) { fclose(in); return false; }
        if (fwrite(buf, 1U, got, out) != got) { fclose(in); return false; }
        rem -= (uint64_t)got;
    }
    fclose(in);

    size_t pad = (size_t)((512ULL - (fsize % 512ULL)) % 512ULL);
    if (pad > 0U) {
        uint8_t zeros[512];
        memset(zeros, 0, pad);
        if (fwrite(zeros, 1U, pad, out) != pad) { return false; }
    }
    return true;
}

static bool ustar_finish(FILE *out)
{
    uint8_t zeros[1024];
    memset(zeros, 0, sizeof(zeros));
    return fwrite(zeros, 1U, sizeof(zeros), out) == sizeof(zeros);
}

static bool detect_foreign_pkg(const uint8_t hdr[512], const char *pkg_path)
{
    /* macOS XAR installer .pkg: "xar!" */
    if (hdr[0] == 'x' && hdr[1] == 'a' && hdr[2] == 'r' && hdr[3] == '!') {
        fprintf(stderr, "pkg: REJECTED '%s' — macOS XAR .pkg archive detected (not an EagleOS .pkg)\n", pkg_path);
        return true;
    }
    /* FreeBSD / Zstandard compressed archive: 28 B5 2F FD */
    if (hdr[0] == 0x28U && hdr[1] == 0xB5U && hdr[2] == 0x2FU && hdr[3] == 0xFDU) {
        fprintf(stderr, "pkg: REJECTED '%s' — Zstandard archive detected (likely FreeBSD .pkg, not EagleOS)\n", pkg_path);
        return true;
    }
    /* FreeBSD / XZ compressed archive: FD 37 7A 58 5A 00 */
    if (hdr[0] == 0xFDU && hdr[1] == '7' && hdr[2] == 'z' && hdr[3] == 'X' && hdr[4] == 'Z' && hdr[5] == 0x00U) {
        fprintf(stderr, "pkg: REJECTED '%s' — XZ archive detected (likely FreeBSD .pkg, not EagleOS)\n", pkg_path);
        return true;
    }
    /* Gzip archive: 1F 8B */
    if (hdr[0] == 0x1FU && hdr[1] == 0x8BU) {
        fprintf(stderr, "pkg: REJECTED '%s' — gzip archive detected (EagleOS v1 .pkg requires uncompressed USTAR)\n", pkg_path);
        return true;
    }
    /* ZIP / APK / JAR: PK\x03\x04 */
    if (hdr[0] == 'P' && hdr[1] == 'K' && hdr[2] == 0x03U && hdr[3] == 0x04U) {
        fprintf(stderr, "pkg: REJECTED '%s' — ZIP archive detected (not an EagleOS .pkg)\n", pkg_path);
        return true;
    }
    return false;
}

static bool inspect_and_validate_pkg(const char *pkg_path, struct pkg_meta *meta_out,
                                     size_t *payload_entries_out)
{
    FILE *fp = fopen(pkg_path, "rb");
    if (!fp) {
        fprintf(stderr, "pkg: cannot open '%s': %s\n", pkg_path, strerror(errno));
        return false;
    }

    uint8_t hdr[512];
    if (fread(hdr, 1U, 512U, fp) != 512U) {
        fprintf(stderr, "pkg: REJECTED '%s' — file too small to be an EagleOS .pkg\n", pkg_path);
        fclose(fp);
        return false;
    }

    if (detect_foreign_pkg(hdr, pkg_path)) {
        fclose(fp);
        return false;
    }

    const struct ustar_header *uh = (const struct ustar_header *)hdr;
    if (memcmp(uh->magic, "ustar", 5U) != 0 || !ustar_verify_checksum(hdr)) {
        fprintf(stderr, "pkg: REJECTED '%s' — not a valid USTAR archive\n", pkg_path);
        fclose(fp);
        return false;
    }

    char first_name[260];
    ustar_full_path(uh, first_name);
    if (strcmp(first_name, "PKGINFO") != 0) {
        if (strcmp(first_name, "+COMPACT_MANIFEST") == 0 || strcmp(first_name, "+MANIFEST") == 0) {
            fprintf(stderr, "pkg: REJECTED '%s' — FreeBSD manifest ('%s') detected, not EagleOS\n",
                    pkg_path, first_name);
        } else {
            fprintf(stderr, "pkg: REJECTED '%s' — mandatory entry #1 must be 'PKGINFO' (found '%s')\n",
                    pkg_path, first_name);
        }
        fclose(fp);
        return false;
    }

    uint64_t info_size = parse_octal(uh->size, sizeof(uh->size));
    if (info_size == 0ULL || info_size >= 8192ULL) {
        fprintf(stderr, "pkg: REJECTED '%s' — invalid PKGINFO size (%llu)\n",
                pkg_path, (unsigned long long)info_size);
        fclose(fp);
        return false;
    }

    char info_buf[8192];
    if (fread(info_buf, 1U, (size_t)info_size, fp) != (size_t)info_size) {
        fprintf(stderr, "pkg: REJECTED '%s' — truncated PKGINFO\n", pkg_path);
        fclose(fp);
        return false;
    }
    info_buf[info_size] = '\0';

    size_t info_pad = (size_t)((512ULL - (info_size % 512ULL)) % 512ULL);
    if (info_pad > 0U && fseek(fp, (long)info_pad, SEEK_CUR) != 0) {
        fclose(fp);
        return false;
    }

    struct pkg_meta m;
    parse_pkg_toml_text(info_buf, &m);
    if (!validate_pkginfo_strict(&m, pkg_path)) {
        fclose(fp);
        return false;
    }

    char app_prefix[160] = "";
    if (strcmp(m.type, "app") == 0) {
        snprintf(app_prefix, sizeof(app_prefix), "Applications/%s/", m.bundle);
    }

    size_t entries = 0U;
    for (;;) {
        size_t got = fread(hdr, 1U, 512U, fp);
        if (got == 0U) { break; }
        if (got != 512U) {
            fprintf(stderr, "pkg: REJECTED '%s' — truncated tar header\n", pkg_path);
            fclose(fp);
            return false;
        }
        if (is_zero_block(hdr)) { break; }

        uh = (const struct ustar_header *)hdr;
        if (memcmp(uh->magic, "ustar", 5U) != 0 || !ustar_verify_checksum(hdr)) {
            fprintf(stderr, "pkg: REJECTED '%s' — corrupt USTAR entry header\n", pkg_path);
            fclose(fp);
            return false;
        }

        char epath[260];
        ustar_full_path(uh, epath);
        if (!is_safe_rel_path(epath)) {
            fprintf(stderr, "pkg: REJECTED '%s' — unsafe archive path '%s'\n", pkg_path, epath);
            fclose(fp);
            return false;
        }

        char tf = uh->typeflag;
        if (tf != '0' && tf != '\0' && tf != '5') {
            fprintf(stderr, "pkg: REJECTED '%s' — unsupported tar entry type '%c' for '%s'\n",
                    pkg_path, tf, epath);
            fclose(fp);
            return false;
        }

        if (strcmp(m.type, "app") == 0) {
            size_t ap_len = strlen(app_prefix);
            /* Allow Applications/<Bundle>.app/ or Applications/<Bundle>.app */
            bool ok_app = (strncmp(epath, app_prefix, ap_len) == 0) ||
                          (strlen(epath) + 1U == ap_len && strncmp(epath, app_prefix, ap_len - 1U) == 0);
            if (!ok_app) {
                fprintf(stderr, "pkg: REJECTED '%s' — app bundle entry '%s' escapes '%s'\n",
                        pkg_path, epath, app_prefix);
                fclose(fp);
                return false;
            }
        }

        uint64_t esize = parse_octal(uh->size, sizeof(uh->size));
        uint64_t skip = ((esize + 511ULL) / 512ULL) * 512ULL;
        if (skip > 0ULL && fseek(fp, (long)skip, SEEK_CUR) != 0) {
            fprintf(stderr, "pkg: REJECTED '%s' — truncated entry '%s'\n", pkg_path, epath);
            fclose(fp);
            return false;
        }
        entries++;
    }

    fclose(fp);
    if (entries == 0U) {
        fprintf(stderr, "pkg: REJECTED '%s' — package contains no payload entries\n", pkg_path);
        return false;
    }

    if (meta_out) { *meta_out = m; }
    if (payload_entries_out) { *payload_entries_out = entries; }
    return true;
}

/* -------------------------------------------------------------------------
 * Built-in HTTP/1.1 Downloader (same proven TCP logic as /bin/fetch)
 * ------------------------------------------------------------------------- */
struct http_reader {
    struct eagle_tls_conn *conn;
    uint8_t buf[4096];
    size_t pos;
    size_t len;
};

static int hr_getc(struct http_reader *hr)
{
    if (hr->pos >= hr->len) {
        ssize_t n = eagle_tls_recv(hr->conn, hr->buf, sizeof(hr->buf));
        if (n <= 0) { return -1; }
        hr->pos = 0U;
        hr->len = (size_t)n;
    }
    return (int)hr->buf[hr->pos++];
}

static bool hr_readline(struct http_reader *hr, char *line, size_t cap)
{
    size_t i = 0U;
    for (;;) {
        int c = hr_getc(hr);
        if (c < 0) {
            if (i == 0U) { return false; }
            break;
        }
        if (c == '\n') { break; }
        if (c != '\r' && i + 1U < cap) { line[i++] = (char)c; }
    }
    line[i] = '\0';
    return true;
}

static size_t hr_read(struct http_reader *hr, uint8_t *dst, size_t count)
{
    if (hr->pos < hr->len) {
        size_t avail = hr->len - hr->pos;
        size_t take = (avail < count) ? avail : count;
        memcpy(dst, hr->buf + hr->pos, take);
        hr->pos += take;
        return take;
    }
    ssize_t n = eagle_tls_recv(hr->conn, dst, count);
    return (n > 0) ? (size_t)n : 0U;
}

static bool http_download(const char *start_url, const char *dest_path)
{
    char cur_url[1024];
    snprintf(cur_url, sizeof(cur_url), "%.1023s", start_url);

    for (int hop = 0; hop <= 5; hop++) {
        bool is_https = false;
        const char *p = NULL;
        if (strncmp(cur_url, "https://", 8) == 0) {
            is_https = true;
            p = cur_url + 8;
        } else if (strncmp(cur_url, "http://", 7) == 0) {
            is_https = false;
            p = cur_url + 7;
        } else {
            fprintf(stderr, "pkg: URL must start with http:// or https:// (got '%s')\n", cur_url);
            return false;
        }

        const char *slash = strchr(p, '/');
        size_t auth_len = slash ? (size_t)(slash - p) : strlen(p);
        if (auth_len == 0U || auth_len >= 255U) { return false; }

        char host[256], port_str[16], path[768];
        const char *colon = memchr(p, ':', auth_len);
        if (colon) {
            size_t hlen = (size_t)(colon - p);
            size_t plen = auth_len - hlen - 1U;
            if (hlen == 0U || plen == 0U || plen >= sizeof(port_str)) { return false; }
            memcpy(host, p, hlen); host[hlen] = '\0';
            memcpy(port_str, colon + 1, plen); port_str[plen] = '\0';
        } else {
            memcpy(host, p, auth_len); host[auth_len] = '\0';
            snprintf(port_str, sizeof(port_str), "%s", is_https ? "443" : "80");
        }
        if (slash) { snprintf(path, sizeof(path), "%.767s", slash); }
        else { snprintf(path, sizeof(path), "/"); }

        struct sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons((uint16_t)strtoul(port_str, NULL, 10));

        if (inet_pton(AF_INET, host, &sin.sin_addr) != 1) {
            struct addrinfo hints, *res = NULL;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
                fprintf(stderr, "pkg: DNS lookup failed for '%s'\n", host);
                return false;
            }
            sin.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
            freeaddrinfo(res);
        }

        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { perror("pkg: socket"); return false; }

        struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
            fprintf(stderr, "pkg: cannot connect to %s:%s (%s)\n", host, port_str, strerror(errno));
            close(fd);
            return false;
        }

        struct eagle_tls_conn conn;
        eagle_tls_init(&conn, fd);
        if (is_https) {
            if (!eagle_tls_handshake(&conn, host, NULL, false, false, "pkg")) {
                eagle_tls_close(&conn);
                return false;
            }
        }

        char req[1280];
        bool def_port = (is_https && strcmp(port_str, "443") == 0) ||
                        (!is_https && strcmp(port_str, "80") == 0);
        int rlen = def_port
            ? snprintf(req, sizeof(req),
                "GET %s HTTP/1.1\r\n"
                "Host: %s\r\n"
                "User-Agent: EagleOS-pkg/0.20.0\r\n"
                "Accept: */*\r\n"
                "Connection: close\r\n\r\n",
                path, host)
            : snprintf(req, sizeof(req),
                "GET %s HTTP/1.1\r\n"
                "Host: %s:%s\r\n"
                "User-Agent: EagleOS-pkg/0.20.0\r\n"
                "Accept: */*\r\n"
                "Connection: close\r\n\r\n",
                path, host, port_str);
        if (rlen <= 0 || (size_t)rlen >= sizeof(req)) { eagle_tls_close(&conn); return false; }

        if (!eagle_tls_send_all(&conn, req, (size_t)rlen)) {
            eagle_tls_close(&conn);
            return false;
        }

        struct http_reader hr;
        memset(&hr, 0, sizeof(hr));
        hr.conn = &conn;

        char status_line[256];
        if (!hr_readline(&hr, status_line, sizeof(status_line))) {
            fprintf(stderr, "pkg: empty HTTP response from %s\n", cur_url);
            eagle_tls_close(&conn);
            return false;
        }
        int status = 0;
        const char *sp = strchr(status_line, ' ');
        if (sp) { status = atoi(sp + 1); }

        bool has_cl = false, is_chunked = false;
        uint64_t content_len = 0ULL;
        char location[768] = { 0 };
        char hline[512];
        while (hr_readline(&hr, hline, sizeof(hline))) {
            if (hline[0] == '\0') { break; }
            if (ascii_strncasecmp(hline, "Content-Length:", 15) == 0) {
                const char *v = hline + 15;
                while (*v == ' ' || *v == '\t') { v++; }
                content_len = (uint64_t)strtoull(v, NULL, 10);
                has_cl = true;
            } else if (ascii_strncasecmp(hline, "Transfer-Encoding:", 18) == 0) {
                if (ascii_contains_ci(hline + 18, "chunked")) { is_chunked = true; }
            } else if (ascii_strncasecmp(hline, "Location:", 9) == 0) {
                const char *v = hline + 9;
                while (*v == ' ' || *v == '\t') { v++; }
                snprintf(location, sizeof(location), "%.767s", v);
            }
        }

        if ((status == 301 || status == 302 || status == 303 ||
             status == 307 || status == 308) && location[0] != '\0') {
            eagle_tls_close(&conn);
            if (hop == 5) {
                fprintf(stderr, "pkg: too many redirects fetching %s\n", start_url);
                return false;
            }
            const char *scheme = is_https ? "https" : "http";
            if (strncmp(location, "http://", 7) == 0 || strncmp(location, "https://", 8) == 0) {
                snprintf(cur_url, sizeof(cur_url), "%.1023s", location);
            } else if (location[0] == '/') {
                snprintf(cur_url, sizeof(cur_url), "%s://%.255s:%.15s%.700s", scheme, host, port_str, location);
            } else {
                snprintf(cur_url, sizeof(cur_url), "%s://%.255s:%.15s/%.700s", scheme, host, port_str, location);
            }
            continue;
        }

        if (status < 200 || status >= 300) {
            fprintf(stderr, "pkg: HTTP %d fetching %s\n", status, cur_url);
            eagle_tls_close(&conn);
            return false;
        }

        if (!mkdir_parents(dest_path)) {
            eagle_tls_close(&conn);
            return false;
        }
        (void)unlink(dest_path);
        FILE *out = fopen(dest_path, "wb");
        if (!out) {
            fprintf(stderr, "pkg: cannot write '%s': %s\n", dest_path, strerror(errno));
            eagle_tls_close(&conn);
            return false;
        }

        bool ok = true;
        uint8_t tmp[4096];
        if (is_chunked) {
            char cline[128];
            for (;;) {
                if (!hr_readline(&hr, cline, sizeof(cline))) { ok = false; break; }
                char *semi = strchr(cline, ';');
                if (semi) { *semi = '\0'; }
                unsigned long csz = strtoul(cline, NULL, 16);
                if (csz == 0UL) { break; }
                size_t rem = (size_t)csz;
                while (rem > 0U) {
                    size_t want = (rem < sizeof(tmp)) ? rem : sizeof(tmp);
                    size_t got = hr_read(&hr, tmp, want);
                    if (got == 0U || fwrite(tmp, 1U, got, out) != got) { ok = false; break; }
                    rem -= got;
                }
                if (!ok) { break; }
                (void)hr_readline(&hr, cline, sizeof(cline));
            }
        } else if (has_cl) {
            uint64_t rem = content_len;
            while (rem > 0ULL) {
                size_t want = (rem < sizeof(tmp)) ? (size_t)rem : sizeof(tmp);
                size_t got = hr_read(&hr, tmp, want);
                if (got == 0U || fwrite(tmp, 1U, got, out) != got) { ok = false; break; }
                rem -= (uint64_t)got;
            }
        } else {
            for (;;) {
                size_t got = hr_read(&hr, tmp, sizeof(tmp));
                if (got == 0U) { break; }
                if (fwrite(tmp, 1U, got, out) != got) { ok = false; break; }
            }
        }

        fclose(out);
        eagle_tls_close(&conn);
        if (!ok) {
            (void)unlink(dest_path);
            fprintf(stderr, "pkg: truncated download from %s\n", cur_url);
        }
        return ok;
    }
    return false;
}

/* -------------------------------------------------------------------------
 * Unified Installed Package Database (CLI DB + Live /mnt/Applications Scan)
 * ------------------------------------------------------------------------- */
static bool find_installed(const char *name, struct pkg_meta *out, char app_dir_out[512])
{
    if (app_dir_out) { app_dir_out[0] = '\0'; }

    /* 1. Check CLI installed database: <root>/var/lib/pkg/installed/<name>/PKGINFO */
    char pinfo[512];
    snprintf(pinfo, sizeof(pinfo), "%s/var/lib/pkg/installed/%s/PKGINFO", g_root, name);
    if (path_exists(pinfo) && parse_pkg_toml_file(pinfo, out)) {
        return true;
    }

    /* 2. Scan live <root>/Applications/ (.app bundles are source of truth) */
    char apps_dir[512];
    snprintf(apps_dir, sizeof(apps_dir), "%s/Applications", g_root);
    DIR *d = opendir(apps_dir);
    if (!d) { return false; }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') { continue; }
        size_t nlen = strlen(ent->d_name);
        if (nlen < 5U || strcmp(ent->d_name + nlen - 4U, ".app") != 0) {
            continue;
        }
        char ap[1024];
        snprintf(ap, sizeof(ap), "%.511s/%.255s/PKGINFO", apps_dir, ent->d_name);
        struct pkg_meta m;
        if (path_exists(ap) && parse_pkg_toml_file(ap, &m)) {
            if (strcmp(m.name, name) == 0 || ascii_strncasecmp(m.bundle, name, strlen(name) + 1U) == 0) {
                if (out) { *out = m; }
                if (app_dir_out) {
                    snprintf(app_dir_out, 512U, "%.255s/%.250s", apps_dir, ent->d_name);
                }
                closedir(d);
                return true;
            }
        }
    }
    closedir(d);
    return false;
}


static size_t collect_installed(struct pkg_meta *out, size_t max_items)
{
    size_t count = 0U;

    char cli_dir[512];
    snprintf(cli_dir, sizeof(cli_dir), "%s/var/lib/pkg/installed", g_root);
    DIR *d = opendir(cli_dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && count < max_items) {
            if (ent->d_name[0] == '.') { continue; }
            char pi[1024];
            snprintf(pi, sizeof(pi), "%.511s/%.255s/PKGINFO", cli_dir, ent->d_name);
            if (path_exists(pi) && parse_pkg_toml_file(pi, &out[count])) {
                count++;
            }
        }
        closedir(d);
    }

    char apps_dir[512];
    snprintf(apps_dir, sizeof(apps_dir), "%s/Applications", g_root);
    d = opendir(apps_dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && count < max_items) {
            if (ent->d_name[0] == '.') { continue; }
            size_t nlen = strlen(ent->d_name);
            if (nlen < 5U || strcmp(ent->d_name + nlen - 4U, ".app") != 0) { continue; }
            char pi[1024];
            snprintf(pi, sizeof(pi), "%.511s/%.255s/PKGINFO", apps_dir, ent->d_name);
            if (path_exists(pi) && parse_pkg_toml_file(pi, &out[count])) {
                count++;
            }
        }
        closedir(d);
    }

    return count;
}

/* -------------------------------------------------------------------------
 * Repository INDEX.toml Loader
 * ------------------------------------------------------------------------- */
static size_t load_index(struct pkg_meta *out, size_t max_items)
{
    char idx_path[512];
    snprintf(idx_path, sizeof(idx_path), "%s/var/lib/pkg/INDEX.toml", g_root);
    FILE *fp = fopen(idx_path, "r");
    if (!fp) { return 0U; }

    size_t count = 0U;
    bool in_pkg = false;
    char line[512];

    while (fgets(line, sizeof(line), fp) != NULL) {
        strip_toml_comment(line);
        trim_inplace(line);
        if (line[0] == '\0') { continue; }

        if (strcmp(line, "[[package]]") == 0) {
            if (in_pkg && out[count].name[0] != '\0') {
                count++;
                if (count >= max_items) { in_pkg = false; break; }
            }
            memset(&out[count], 0, sizeof(out[count]));
            in_pkg = true;
            continue;
        }
        if (!in_pkg) { continue; }

        char *eq = strchr(line, '=');
        if (!eq) { continue; }
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_inplace(key);
        trim_inplace(val);

        struct pkg_meta *m = &out[count];
        if (strcmp(key, "name") == 0) { (void)parse_quoted_string(val, m->name, sizeof(m->name)); }
        else if (strcmp(key, "version") == 0) { (void)parse_quoted_string(val, m->version, sizeof(m->version)); }
        else if (strcmp(key, "type") == 0) { (void)parse_quoted_string(val, m->type, sizeof(m->type)); }
        else if (strcmp(key, "arch") == 0) { (void)parse_quoted_string(val, m->arch, sizeof(m->arch)); }
        else if (strcmp(key, "description") == 0) { (void)parse_quoted_string(val, m->description, sizeof(m->description)); }
        else if (strcmp(key, "filename") == 0) { (void)parse_quoted_string(val, m->filename, sizeof(m->filename)); }
        else if (strcmp(key, "bundle") == 0) { (void)parse_quoted_string(val, m->bundle, sizeof(m->bundle)); }
        else if (strcmp(key, "size") == 0) { m->size = (uint64_t)strtoull(val, NULL, 10); }
        else if (strcmp(key, "requires") == 0) { m->requires_count = parse_string_array(val, m->requires, PKG_MAX_DEPS); }
    }
    if (in_pkg && count < max_items && out[count].name[0] != '\0') {
        count++;
    }
    fclose(fp);
    return count;
}

/* -------------------------------------------------------------------------
 * Install, Upgrade & Remove Engine (Unified CLI + .app)
 * ------------------------------------------------------------------------- */
static int install_package_by_name_or_file(const char *target, int depth);

static size_t read_file_lines(const char *path, char out[][260], size_t max_lines)
{
    FILE *fp = fopen(path, "r");
    if (!fp) { return 0U; }
    size_t count = 0U;
    char line[260];
    while (count < max_lines && fgets(line, sizeof(line), fp) != NULL) {
        trim_inplace(line);
        if (line[0] == '\0' || !is_safe_rel_path(line)) { continue; }
        snprintf(out[count], 260U, "%s", line);
        count++;
    }
    fclose(fp);
    return count;
}

static bool list_contains_path(char arr[][260], size_t count, const char *needle)
{
    for (size_t i = 0U; i < count; i++) {
        if (strcmp(arr[i], needle) == 0) { return true; }
    }
    return false;
}

static int extract_validated_pkg(const char *pkg_path, const struct pkg_meta *m,
                                 const char *prev_version)
{
    FILE *fp = fopen(pkg_path, "rb");
    if (!fp) { return 1; }

    /* Ensure base directories exist */
    char dirbuf[512];
    snprintf(dirbuf, sizeof(dirbuf), "%s/Applications", g_root);
    (void)mkdir_p(dirbuf);
    snprintf(dirbuf, sizeof(dirbuf), "%s/var/lib/pkg/installed", g_root);
    (void)mkdir_p(dirbuf);

    /* Read entry #1 (PKGINFO) verbatim */
    uint8_t hdr[512];
    if (fread(hdr, 1U, 512U, fp) != 512U) { fclose(fp); return 1; }
    const struct ustar_header *uh = (const struct ustar_header *)hdr;
    uint64_t info_size = parse_octal(uh->size, sizeof(uh->size));
    char info_raw[8192];
    if (info_size >= sizeof(info_raw) || fread(info_raw, 1U, (size_t)info_size, fp) != (size_t)info_size) {
        fclose(fp);
        return 1;
    }
    info_raw[info_size] = '\0';
    size_t info_pad = (size_t)((512ULL - (info_size % 512ULL)) % 512ULL);
    if (info_pad > 0U) { (void)fseek(fp, (long)info_pad, SEEK_CUR); }

    bool is_app = (strcmp(m->type, "app") == 0);
    bool is_upgrade = (prev_version != NULL && prev_version[0] != '\0');

    /* For .app upgrades, move existing bundle aside first so failure rolls back cleanly */
    char app_live[640] = "";
    char app_backup[640] = "";
    bool have_app_backup = false;
    if (is_app) {
        snprintf(app_live, sizeof(app_live), "%s/Applications/%s", g_root, m->bundle);
        snprintf(app_backup, sizeof(app_backup), "%s/Applications/.%s.old", g_root, m->bundle);
        if (path_exists(app_live)) {
            if (path_exists(app_backup)) { (void)rm_rf(app_backup); }
            if (rename(app_live, app_backup) == 0) {
                have_app_backup = true;
            }
        }
    }

    /* For CLI upgrades, snapshot old FILES manifest before overwriting */
    char (*old_files)[260] = NULL;
    char (*new_files)[260] = NULL;
    size_t old_file_count = 0U;
    size_t new_file_count = 0U;
    FILE *files_db = NULL;
    char cli_db_dir[512] = "";
    if (!is_app) {
        snprintf(cli_db_dir, sizeof(cli_db_dir), "%s/var/lib/pkg/installed/%s", g_root, m->name);
        if (!mkdir_p(cli_db_dir)) { fclose(fp); return 1; }

        char flist_dst[560];
        snprintf(flist_dst, sizeof(flist_dst), "%s/FILES", cli_db_dir);
        if (is_upgrade && path_exists(flist_dst)) {
            old_files = (char (*)[260])calloc(PKG_MAX_FILES, 260U);
            new_files = (char (*)[260])calloc(PKG_MAX_FILES, 260U);
            if (old_files && new_files) {
                old_file_count = read_file_lines(flist_dst, old_files, PKG_MAX_FILES);
            }
        }

        char pinfo_dst[560];
        snprintf(pinfo_dst, sizeof(pinfo_dst), "%s/PKGINFO", cli_db_dir);
        FILE *pf = fopen(pinfo_dst, "wb");
        if (!pf) {
            free(old_files); free(new_files);
            fclose(fp);
            return 1;
        }
        fwrite(info_raw, 1U, (size_t)info_size, pf);
        fclose(pf);

        files_db = fopen(flist_dst, "w");
        if (!files_db) {
            free(old_files); free(new_files);
            fclose(fp);
            return 1;
        }
    }

    uint8_t copy_buf[4096];
    size_t file_count = 0U;
    bool extract_ok = true;

    for (;;) {
        size_t got = fread(hdr, 1U, 512U, fp);
        if (got == 0U || is_zero_block(hdr)) { break; }
        uh = (const struct ustar_header *)hdr;

        char epath[260];
        ustar_full_path(uh, epath);
        uint32_t mode = (uint32_t)parse_octal(uh->mode, sizeof(uh->mode)) & 0777U;
        if (mode == 0U) { mode = 0644U; }
        uint64_t esize = parse_octal(uh->size, sizeof(uh->size));

        char dst[640];
        snprintf(dst, sizeof(dst), "%s/%s", g_root, epath);

        if (uh->typeflag == '5') {
            if (!mkdir_p(dst)) {
                fprintf(stderr, "pkg: mkdir failed for '%s'\n", dst);
                extract_ok = false;
                break;
            }
        } else {
            if (!mkdir_parents(dst)) {
                fprintf(stderr, "pkg: mkdir_parents failed for '%s'\n", dst);
                extract_ok = false;
                break;
            }
            /* Unlink before O_CREAT so ext2/ramfs applies the fresh mode (e.g. 0755) */
            (void)unlink(dst);
            int out_fd = open(dst, O_CREAT | O_WRONLY | O_TRUNC, (mode_t)mode);
            if (out_fd < 0) {
                fprintf(stderr, "pkg: cannot create '%s': %s\n", dst, strerror(errno));
                extract_ok = false;
                break;
            }
            uint64_t rem = esize;
            while (rem > 0ULL) {
                size_t want = (rem < sizeof(copy_buf)) ? (size_t)rem : sizeof(copy_buf);
                size_t r = fread(copy_buf, 1U, want, fp);
                if (r != want) { extract_ok = false; break; }
                ssize_t w = write(out_fd, copy_buf, r);
                if (w != (ssize_t)r) { extract_ok = false; break; }
                rem -= (uint64_t)r;
            }
            close(out_fd);
            if (!extract_ok) { break; }

            size_t pad = (size_t)((512ULL - (esize % 512ULL)) % 512ULL);
            if (pad > 0U) { (void)fseek(fp, (long)pad, SEEK_CUR); }

            if (files_db) {
                fprintf(files_db, "%s\n", epath);
                if (new_files && new_file_count < PKG_MAX_FILES) {
                    snprintf(new_files[new_file_count++], 260U, "%s", epath);
                }
            }
            file_count++;
        }
    }

    if (files_db) { fclose(files_db); }
    fclose(fp);

    if (!extract_ok) {
        if (have_app_backup) {
            (void)rm_rf(app_live);
            (void)rename(app_backup, app_live);
        }
        free(old_files);
        free(new_files);
        return 1;
    }

    if (is_app) {
        char app_pinfo[640];
        snprintf(app_pinfo, sizeof(app_pinfo), "%s/Applications/%s/PKGINFO", g_root, m->bundle);
        if (!path_exists(app_pinfo)) {
            FILE *pf = fopen(app_pinfo, "wb");
            if (pf) {
                fwrite(info_raw, 1U, (size_t)info_size, pf);
                fclose(pf);
            }
        }
        if (have_app_backup) {
            (void)rm_rf(app_backup);
        }
        if (is_upgrade) {
            printf("Upgraded app %s %s -> %s (%s/Applications/%s, %zu files)\n",
                   m->name, prev_version, m->version, g_root, m->bundle, file_count);
        } else {
            printf("Installed app %s %s -> %s/Applications/%s (%zu files)\n",
                   m->name, m->version, g_root, m->bundle, file_count);
        }
    } else {
        size_t pruned = 0U;
        if (old_files && new_files && old_file_count > 0U) {
            for (size_t i = 0U; i < old_file_count; i++) {
                if (!list_contains_path(new_files, new_file_count, old_files[i])) {
                    char stale[640];
                    snprintf(stale, sizeof(stale), "%s/%s", g_root, old_files[i]);
                    if (unlink(stale) == 0) { pruned++; }
                }
            }
        }
        free(old_files);
        free(new_files);
        if (is_upgrade) {
            if (pruned > 0U) {
                printf("Upgraded cli %s %s -> %s (%zu files, %zu stale pruned)\n",
                       m->name, prev_version, m->version, file_count, pruned);
            } else {
                printf("Upgraded cli %s %s -> %s (%zu files)\n",
                       m->name, prev_version, m->version, file_count);
            }
        } else {
            printf("Installed cli %s %s (%zu files)\n", m->name, m->version, file_count);
        }
    }
    return 0;
}

static int install_local_pkg_file(const char *pkg_path, int depth, bool allow_upgrade, bool force)
{
    struct pkg_meta m;
    size_t entries = 0U;
    if (!inspect_and_validate_pkg(pkg_path, &m, &entries)) {
        return 1;
    }

    struct pkg_meta existing;
    bool was_installed = find_installed(m.name, &existing, NULL);
    const char *prev_ver = was_installed ? existing.version : NULL;

    if (was_installed && allow_upgrade && !force) {
        if (cmp_semver(m.version, existing.version) <= 0) {
            printf("pkg: '%s' (%s) is already up to date (archive is %s)\n",
                   m.name, existing.version, m.version);
            return 0;
        }
    }

    /* Resolve dependencies first */
    for (size_t i = 0U; i < m.requires_count; i++) {
        struct pkg_meta dep;
        if (!find_installed(m.requires[i], &dep, NULL)) {
            printf("Resolving dependency: %s -> %s\n", m.name, m.requires[i]);
            if (install_package_by_name_or_file(m.requires[i], depth + 1) != 0) {
                fprintf(stderr, "pkg: failed to satisfy dependency '%s' for '%s'\n",
                        m.requires[i], m.name);
                return 1;
            }
        }
    }

    return extract_validated_pkg(pkg_path, &m, prev_ver);
}

static int download_and_install_entry(const struct pkg_meta *chosen, int depth,
                                      bool allow_upgrade, bool force)
{
    /* Resolve missing dependencies declared in INDEX.toml before downloading */
    for (size_t i = 0U; i < chosen->requires_count; i++) {
        struct pkg_meta dep;
        if (!find_installed(chosen->requires[i], &dep, NULL)) {
            printf("Resolving dependency: %s -> %s\n", chosen->name, chosen->requires[i]);
            if (install_package_by_name_or_file(chosen->requires[i], depth + 1) != 0) {
                return 1;
            }
        }
    }

    char cache_dir[512];
    snprintf(cache_dir, sizeof(cache_dir), "%s/var/lib/pkg/cache", g_root);
    (void)mkdir_p(cache_dir);

    char cache_file[640];
    snprintf(cache_file, sizeof(cache_file), "%s/%s", cache_dir, chosen->filename);

    char url[768];
    snprintf(url, sizeof(url), "%s/%s", g_repo, chosen->filename);
    printf("Fetching %s ...\n", url);
    if (!http_download(url, cache_file)) {
        return 1;
    }

    return install_local_pkg_file(cache_file, depth, allow_upgrade, force);
}

static int install_package_by_name_or_file(const char *target, int depth)
{
    if (depth > PKG_MAX_DEPTH) {
        fprintf(stderr, "pkg: dependency cycle detected at '%s'\n", target);
        return 1;
    }

    /* Local .pkg file path? */
    size_t tlen = strlen(target);
    bool looks_like_file = (strchr(target, '/') != NULL) ||
                           (tlen > 4U && strcmp(target + tlen - 4U, ".pkg") == 0);
    if (looks_like_file && path_exists(target)) {
        return install_local_pkg_file(target, depth, false, true);
    }

    struct pkg_meta *idx = (struct pkg_meta *)calloc(PKG_MAX_INDEX, sizeof(struct pkg_meta));
    if (!idx) { return 1; }
    size_t n = load_index(idx, PKG_MAX_INDEX);

    /* Check if already installed when installing by repo name */
    struct pkg_meta inst;
    if (find_installed(target, &inst, NULL)) {
        for (size_t i = 0U; i < n; i++) {
            if (strcmp(idx[i].name, inst.name) == 0 &&
                cmp_semver(idx[i].version, inst.version) > 0) {
                printf("pkg: '%s' (%s) is already installed (%s available — run 'pkg upgrade %s')\n",
                       inst.name, inst.version, idx[i].version, inst.name);
                free(idx);
                return 0;
            }
        }
        printf("pkg: '%s' (%s) is already installed\n", inst.name, inst.version);
        free(idx);
        return 0;
    }

    if (n == 0U) {
        free(idx);
        fprintf(stderr, "pkg: package index is empty — run 'pkg update' first\n");
        return 1;
    }

    int match = -1;
    for (size_t i = 0U; i < n; i++) {
        if (strcmp(idx[i].name, target) == 0) {
            match = (int)i;
            break;
        }
    }
    if (match < 0) {
        free(idx);
        fprintf(stderr, "pkg: package '%s' not found in repository index\n", target);
        return 1;
    }

    struct pkg_meta chosen = idx[match];
    free(idx);
    return download_and_install_entry(&chosen, depth, false, false);
}

static int cmd_upgrade(int argc, char **argv)
{
    bool force = false;
    const char *targets[64];
    size_t target_count = 0U;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0 || strcmp(argv[i], "-f") == 0) {
            force = true;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Usage: pkg upgrade [--force] [name | file.pkg ...]\n");
            return 1;
        } else if (target_count < 64U) {
            targets[target_count++] = argv[i];
        }
    }

    struct pkg_meta *idx = (struct pkg_meta *)calloc(PKG_MAX_INDEX, sizeof(struct pkg_meta));
    if (!idx) { return 1; }
    size_t idx_n = load_index(idx, PKG_MAX_INDEX);

    /* Case 1: upgrade all installed packages against cached INDEX.toml */
    if (target_count == 0U) {
        if (idx_n == 0U) {
            free(idx);
            fprintf(stderr, "pkg: package index is empty — run 'pkg update' first\n");
            return 1;
        }
        struct pkg_meta *inst = (struct pkg_meta *)calloc(PKG_MAX_INDEX, sizeof(struct pkg_meta));
        if (!inst) { free(idx); return 1; }
        size_t inst_n = collect_installed(inst, PKG_MAX_INDEX);

        if (inst_n == 0U) {
            printf("No packages installed.\n");
            free(inst);
            free(idx);
            return 0;
        }

        size_t upgraded = 0U;
        int rc = 0;
        for (size_t i = 0U; i < inst_n; i++) {
            for (size_t j = 0U; j < idx_n; j++) {
                if (strcmp(idx[j].name, inst[i].name) != 0) { continue; }
                int cmp = cmp_semver(idx[j].version, inst[i].version);
                if (cmp > 0 || force) {
                    if (download_and_install_entry(&idx[j], 0, true, force) != 0) {
                        rc = 1;
                    } else {
                        upgraded++;
                    }
                }
                break;
            }
        }
        free(inst);
        free(idx);
        if (upgraded == 0U && rc == 0) {
            printf("All %zu installed package(s) are up to date.\n", inst_n);
        } else if (upgraded > 0U) {
            printf("Upgraded %zu package(s).\n", upgraded);
        }
        return rc;
    }

    /* Case 2: upgrade specific package name(s) or local .pkg file(s) */
    int rc = 0;
    for (size_t t = 0U; t < target_count; t++) {
        const char *target = targets[t];
        size_t tlen = strlen(target);
        bool looks_like_file = (strchr(target, '/') != NULL) ||
                               (tlen > 4U && strcmp(target + tlen - 4U, ".pkg") == 0);
        if (looks_like_file && path_exists(target)) {
            if (install_local_pkg_file(target, 0, true, force) != 0) {
                rc = 1;
                break;
            }
            continue;
        }

        struct pkg_meta cur;
        if (!find_installed(target, &cur, NULL)) {
            fprintf(stderr, "pkg: '%s' is not installed (use 'pkg install %s')\n", target, target);
            rc = 1;
            break;
        }
        if (idx_n == 0U) {
            fprintf(stderr, "pkg: package index is empty — run 'pkg update' first\n");
            rc = 1;
            break;
        }

        int match = -1;
        for (size_t j = 0U; j < idx_n; j++) {
            if (strcmp(idx[j].name, cur.name) == 0) {
                match = (int)j;
                break;
            }
        }
        if (match < 0) {
            fprintf(stderr, "pkg: '%s' not found in repository index\n", cur.name);
            rc = 1;
            break;
        }

        if (!force && cmp_semver(idx[match].version, cur.version) <= 0) {
            printf("pkg: '%s' (%s) is already up to date\n", cur.name, cur.version);
            continue;
        }

        if (download_and_install_entry(&idx[match], 0, true, force) != 0) {
            rc = 1;
            break;
        }
    }

    free(idx);
    return rc;
}

static int remove_one(const char *name)
{
    struct pkg_meta m;
    char app_dir[512] = "";
    if (!find_installed(name, &m, app_dir)) {
        fprintf(stderr, "pkg: package '%s' is not installed\n", name);
        return 1;
    }

    if (strcmp(m.type, "app") == 0 && app_dir[0] != '\0') {
        if (!rm_rf(app_dir)) {
            fprintf(stderr, "pkg: failed to remove app bundle '%s'\n", app_dir);
            return 1;
        }
        printf("Removed app %s %s (%s)\n", m.name, m.version, app_dir);
        return 0;
    }

    /* CLI package: unlink every recorded file, then remove DB dir */
    char flist[512];
    snprintf(flist, sizeof(flist), "%s/var/lib/pkg/installed/%s/FILES", g_root, m.name);
    FILE *fp = fopen(flist, "r");
    size_t removed = 0U;
    if (fp) {
        char rel[260];
        while (fgets(rel, sizeof(rel), fp) != NULL) {
            trim_inplace(rel);
            if (rel[0] == '\0' || !is_safe_rel_path(rel)) { continue; }
            char full[640];
            snprintf(full, sizeof(full), "%s/%s", g_root, rel);
            if (unlink(full) == 0) { removed++; }
        }
        fclose(fp);
    }

    char db_dir[512];
    snprintf(db_dir, sizeof(db_dir), "%s/var/lib/pkg/installed/%s", g_root, m.name);
    (void)rm_rf(db_dir);
    printf("Removed cli %s %s (%zu files deleted)\n", m.name, m.version, removed);
    return 0;
}

static bool name_in_batch(const char *name, const char **batch, size_t batch_count)
{
    for (size_t i = 0U; i < batch_count; i++) {
        if (strcmp(batch[i], name) == 0) { return true; }
    }
    return false;
}

static int cmd_remove_many(int argc, char **argv)
{
    bool force = false;
    const char *targets[64];
    size_t target_count = 0U;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0 || strcmp(argv[i], "-f") == 0) {
            force = true;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Usage: pkg remove [--force] <name> [name2 ...]\n");
            return 1;
        } else if (target_count < 64U) {
            targets[target_count++] = argv[i];
        }
    }

    if (target_count == 0U) {
        fprintf(stderr, "Usage: pkg remove [--force] <name> [name2 ...]\n");
        return 1;
    }

    /* Resolve canonical names so reverse-dep checks work with .app bundle aliases too */
    char resolved_names[64][64];
    const char *resolved_ptrs[64];
    for (size_t t = 0U; t < target_count; t++) {
        struct pkg_meta m;
        if (!find_installed(targets[t], &m, NULL)) {
            fprintf(stderr, "pkg: package '%s' is not installed\n", targets[t]);
            return 1;
        }
        snprintf(resolved_names[t], sizeof(resolved_names[t]), "%s", m.name);
        resolved_ptrs[t] = resolved_names[t];
    }

    /* Check reverse dependencies against all remaining installed packages */
    if (!force) {
        struct pkg_meta *inst = (struct pkg_meta *)calloc(PKG_MAX_INDEX, sizeof(struct pkg_meta));
        if (!inst) { return 1; }
        size_t inst_n = collect_installed(inst, PKG_MAX_INDEX);
        bool blocked = false;
        for (size_t i = 0U; i < inst_n; i++) {
            if (name_in_batch(inst[i].name, resolved_ptrs, target_count)) {
                continue;
            }
            for (size_t d = 0U; d < inst[i].requires_count; d++) {
                if (name_in_batch(inst[i].requires[d], resolved_ptrs, target_count)) {
                    fprintf(stderr,
                            "pkg: cannot remove '%s' — required by installed package '%s' "
                            "(remove '%s' too or pass --force)\n",
                            inst[i].requires[d], inst[i].name, inst[i].name);
                    blocked = true;
                }
            }
        }
        free(inst);
        if (blocked) { return 1; }
    }

    int rc = 0;
    for (size_t t = 0U; t < target_count; t++) {
        if (remove_one(resolved_ptrs[t]) != 0) { rc = 1; }
    }
    return rc;
}

/* -------------------------------------------------------------------------
 * Consumer Commands: update, search, list, info, verify, run
 * ------------------------------------------------------------------------- */
static int cmd_update(void)
{
    char url[768];
    snprintf(url, sizeof(url), "%s/INDEX.toml", g_repo);
    char idx_path[512];
    snprintf(idx_path, sizeof(idx_path), "%s/var/lib/pkg/INDEX.toml", g_root);

    printf("Updating package index from %s ...\n", url);
    if (!http_download(url, idx_path)) {
        return 1;
    }

    struct pkg_meta *idx = (struct pkg_meta *)calloc(PKG_MAX_INDEX, sizeof(struct pkg_meta));
    if (!idx) { return 1; }
    size_t n = load_index(idx, PKG_MAX_INDEX);
    free(idx);
    printf("Index updated: %zu package(s) available.\n", n);
    return 0;
}

static int cmd_search(const char *query)
{
    struct pkg_meta *idx = (struct pkg_meta *)calloc(PKG_MAX_INDEX, sizeof(struct pkg_meta));
    if (!idx) { return 1; }
    size_t n = load_index(idx, PKG_MAX_INDEX);
    if (n == 0U) {
        free(idx);
        fprintf(stderr, "pkg: no cached index — run 'pkg update' first\n");
        return 1;
    }

    printf("%-16s %-10s %-5s %-11s %s\n", "NAME", "VERSION", "TYPE", "STATUS", "DESCRIPTION");
    size_t shown = 0U;
    for (size_t i = 0U; i < n; i++) {
        if (query && query[0] != '\0' &&
            !ascii_contains_ci(idx[i].name, query) &&
            !ascii_contains_ci(idx[i].description, query)) {
            continue;
        }
        struct pkg_meta inst;
        bool is_inst = find_installed(idx[i].name, &inst, NULL);
        const char *st_label = "available";
        if (is_inst) {
            st_label = (cmp_semver(idx[i].version, inst.version) > 0) ? "upgradable" : "installed";
        }
        printf("%-16s %-10s %-5s %-11s %s\n",
               idx[i].name, idx[i].version, idx[i].type,
               st_label,
               idx[i].description);
        shown++;
    }
    free(idx);
    if (shown == 0U) {
        printf("(no packages matched '%s')\n", query ? query : "");
    }
    return 0;
}

static int cmd_list(void)
{
    printf("%-16s %-10s %-5s %-28s %s\n", "NAME", "VERSION", "TYPE", "LOCATION", "DESCRIPTION");
    size_t count = 0U;

    /* 1. CLI packages */
    char cli_dir[512];
    snprintf(cli_dir, sizeof(cli_dir), "%s/var/lib/pkg/installed", g_root);
    DIR *d = opendir(cli_dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') { continue; }
            char pi[1024];
            snprintf(pi, sizeof(pi), "%.511s/%.255s/PKGINFO", cli_dir, ent->d_name);
            struct pkg_meta m;
            if (path_exists(pi) && parse_pkg_toml_file(pi, &m)) {
                printf("%-16s %-10s %-5s %-28s %s\n",
                       m.name, m.version, m.type, "/mnt/bin", m.description);
                count++;
            }
        }
        closedir(d);
    }

    /* 2. Live .app bundles in <root>/Applications */
    char apps_dir[512];
    snprintf(apps_dir, sizeof(apps_dir), "%s/Applications", g_root);
    d = opendir(apps_dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') { continue; }
            size_t nlen = strlen(ent->d_name);
            if (nlen < 5U || strcmp(ent->d_name + nlen - 4U, ".app") != 0) { continue; }
            char pi[1024];
            snprintf(pi, sizeof(pi), "%.511s/%.255s/PKGINFO", apps_dir, ent->d_name);
            struct pkg_meta m;
            if (path_exists(pi) && parse_pkg_toml_file(pi, &m)) {
                char loc[160];
                snprintf(loc, sizeof(loc), "Applications/%.140s", ent->d_name);
                printf("%-16s %-10s %-5s %-28s %s\n",
                       m.name, m.version, m.type, loc, m.description);
                count++;
            }
        }
        closedir(d);
    }

    if (count == 0U) {
        printf("(no packages installed)\n");
    }
    return 0;
}

static void print_meta_details(const struct pkg_meta *m, const char *origin)
{
    printf("Name:        %s\n", m->name);
    printf("Version:     %s\n", m->version);
    printf("Type:        %s\n", m->type);
    printf("OS / Arch:   %s / %s (%s)\n",
           m->os[0] ? m->os : PKG_TARGET_OS,
           m->arch[0] ? m->arch : PKG_TARGET_ARCH,
           m->abi[0] ? m->abi : PKG_TARGET_ABI);
    if (m->bundle[0] != '\0') { printf("Bundle:      Applications/%s\n", m->bundle); }
    if (m->entry[0] != '\0')  { printf("Entry:       %s\n", m->entry); }
    printf("Description: %s\n", m->description[0] ? m->description : "(none)");
    printf("Requires:    ");
    if (m->requires_count == 0U) {
        printf("(none)\n");
    } else {
        for (size_t i = 0U; i < m->requires_count; i++) {
            printf("%s%s", (i > 0U) ? ", " : "", m->requires[i]);
        }
        printf("\n");
    }
    printf("Source:      %s\n", origin);
}

static int cmd_info(const char *target)
{
    size_t tlen = strlen(target);
    if ((strchr(target, '/') != NULL || (tlen > 4U && strcmp(target + tlen - 4U, ".pkg") == 0)) &&
        path_exists(target)) {
        struct pkg_meta m;
        size_t entries = 0U;
        if (!inspect_and_validate_pkg(target, &m, &entries)) { return 1; }
        print_meta_details(&m, target);
        printf("Payload:     %zu entries (valid EagleOS .pkg)\n", entries);
        return 0;
    }

    struct pkg_meta m;
    char app_dir[512] = "";
    if (find_installed(target, &m, app_dir)) {
        print_meta_details(&m, app_dir[0] ? app_dir : "installed (cli)");
        return 0;
    }

    struct pkg_meta *idx = (struct pkg_meta *)calloc(PKG_MAX_INDEX, sizeof(struct pkg_meta));
    if (!idx) { return 1; }
    size_t n = load_index(idx, PKG_MAX_INDEX);
    for (size_t i = 0U; i < n; i++) {
        if (strcmp(idx[i].name, target) == 0) {
            print_meta_details(&idx[i], g_repo);
            free(idx);
            return 0;
        }
    }
    free(idx);
    fprintf(stderr, "pkg: package '%s' not found\n", target);
    return 1;
}

static int cmd_verify(const char *pkg_path)
{
    struct pkg_meta m;
    size_t entries = 0U;
    if (!inspect_and_validate_pkg(pkg_path, &m, &entries)) {
        return 1;
    }
    printf("VALID EagleOS .pkg: %s %s (%s, %s/%s, %zu payload entries)\n",
           m.name, m.version, m.type, m.os, m.arch, entries);
    return 0;
}

static int cmd_run(const char *name, int argc, char **argv)
{
    struct pkg_meta m;
    char app_dir[512] = "";
    if (!find_installed(name, &m, app_dir)) {
        fprintf(stderr, "pkg: '%s' is not installed\n", name);
        return 1;
    }

    char exec_path[640];
    if (strcmp(m.type, "app") == 0 && app_dir[0] != '\0') {
        snprintf(exec_path, sizeof(exec_path), "%s/%s", g_root, m.entry);
    } else if (m.entry[0] != '\0') {
        snprintf(exec_path, sizeof(exec_path), "%s/%s", g_root, m.entry);
    } else {
        snprintf(exec_path, sizeof(exec_path), "%s/bin/%s", g_root, m.name);
    }

    if (!path_exists(exec_path)) {
        fprintf(stderr, "pkg: executable not found: %s\n", exec_path);
        return 1;
    }

    char *child_argv[32];
    int c = 0;
    child_argv[c++] = exec_path;
    for (int i = 0; i < argc && c < 31; i++) {
        child_argv[c++] = argv[i];
    }
    child_argv[c] = NULL;

    pid_t pid = fork();
    if (pid < 0) { perror("pkg: fork"); return 1; }
    if (pid == 0) {
        execv(exec_path, child_argv);
        perror("pkg: execv");
        _exit(127);
    }
    int st = 0;
    (void)waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

/* -------------------------------------------------------------------------
 * Developer Commands: pkg init, pkg init --template, pkg build
 * ------------------------------------------------------------------------- */
static void prompt_line(const char *label, const char *def_val, char *out, size_t cap)
{
    if (def_val && def_val[0] != '\0') {
        printf("%s [%s]: ", label, def_val);
    } else {
        printf("%s: ", label);
    }
    fflush(stdout);

    char line[256];
    if (!fgets(line, sizeof(line), stdin)) {
        snprintf(out, cap, "%s", def_val ? def_val : "");
        return;
    }
    trim_inplace(line);
    if (line[0] == '\0' && def_val) {
        snprintf(out, cap, "%s", def_val);
    } else {
        snprintf(out, cap, "%s", line);
    }
}

static int cmd_init(int argc, char **argv)
{
    bool template_mode = false;
    bool force = false;
    const char *out_path = "EaglePkg.toml";

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--template") == 0) { template_mode = true; }
        else if (strcmp(argv[i], "--force") == 0 || strcmp(argv[i], "-f") == 0) { force = true; }
        else if (argv[i][0] != '-') { out_path = argv[i]; }
    }

    if (path_exists(out_path) && !force) {
        fprintf(stderr, "pkg: '%s' already exists (pass --force to overwrite)\n", out_path);
        return 1;
    }

    if (template_mode) {
        FILE *fp = fopen(out_path, "w");
        if (!fp) {
            fprintf(stderr, "pkg: cannot write '%s': %s\n", out_path, strerror(errno));
            return 1;
        }
        fprintf(fp,
            "# EagleOS Package Manifest — edit fields below, then run: pkg build\n"
            "format = \"%s\"\n\n"
            "[package]\n"
            "name = \"\"             # required: lowercase package name (e.g. \"hello\")\n"
            "version = \"\"          # required: semver (e.g. \"0.1.0\")\n"
            "type = \"cli\"          # required: \"cli\" or \"app\"\n"
            "description = \"\"      # optional: short one-line summary\n"
            "arch = \"%s\"       # target architecture (default: x86_64, or \"any\")\n"
            "bundle = \"\"           # app only: bundle directory name (e.g. \"HelloApp.app\")\n\n"
            "[entry]\n"
            "binary = \"\"           # required: path to compiled ELF64 binary (e.g. \"hello\")\n"
            "icon = \"\"             # app only: optional icon asset path (leave \"\" for cli)\n"
            "assets = []           # optional: extra files to bundle (e.g. [\"README.txt\"])\n\n"
            "[dependencies]\n"
            "requires = []         # optional: package names (e.g. [\"lua\"])\n",
            PKG_FORMAT_ID, PKG_TARGET_ARCH);
        fclose(fp);
        printf("Created blank manifest template: %s\n", out_path);
        printf("Edit the fields and run: pkg build %s\n", out_path);
        return 0;
    }

    /* Guided interactive wizard */
    char cwd[256] = "myapp";
    if (getcwd(cwd, sizeof(cwd)) == NULL) { snprintf(cwd, sizeof(cwd), "myapp"); }
    const char *def_name = path_basename(cwd);
    if (!is_valid_pkg_name(def_name)) { def_name = "myapp"; }

    char name[64], version[32], type[16], desc[256], binary[256], bundle[128], icon[256], deps_raw[256];
    printf("=== EagleOS Package Manifest Wizard ===\n");
    prompt_line("Package name (lowercase a-z, 0-9, -, _)", def_name, name, sizeof(name));
    if (!is_valid_pkg_name(name)) {
        fprintf(stderr, "pkg: invalid package name '%s'\n", name);
        return 1;
    }
    prompt_line("Version (semver)", "0.1.0", version, sizeof(version));
    prompt_line("Type (cli / app)", "cli", type, sizeof(type));
    if (strcmp(type, "cli") != 0 && strcmp(type, "app") != 0) {
        fprintf(stderr, "pkg: type must be 'cli' or 'app'\n");
        return 1;
    }
    prompt_line("Description", "EagleOS package", desc, sizeof(desc));

    char def_bin[128];
    snprintf(def_bin, sizeof(def_bin), "./%s", name);
    prompt_line("Entry binary path", def_bin, binary, sizeof(binary));

    bundle[0] = '\0';
    icon[0] = '\0';
    if (strcmp(type, "app") == 0) {
        char def_bundle[128];
        snprintf(def_bundle, sizeof(def_bundle), "%s.app", name);
        if (def_bundle[0] >= 'a' && def_bundle[0] <= 'z') {
            def_bundle[0] = (char)(def_bundle[0] - 'a' + 'A');
        }
        prompt_line("App bundle name (must end with .app)", def_bundle, bundle, sizeof(bundle));
        prompt_line("Icon path (optional, blank for none)", "", icon, sizeof(icon));
    }
    prompt_line("Dependencies (comma-separated, blank for none)", "", deps_raw, sizeof(deps_raw));

    FILE *fp = fopen(out_path, "w");
    if (!fp) {
        fprintf(stderr, "pkg: cannot write '%s': %s\n", out_path, strerror(errno));
        return 1;
    }
    fprintf(fp,
        "# Generated by EagleOS pkg init\n"
        "format = \"%s\"\n\n"
        "[package]\n"
        "name = \"%s\"\n"
        "version = \"%s\"\n"
        "type = \"%s\"\n"
        "description = \"%s\"\n"
        "arch = \"%s\"\n",
        PKG_FORMAT_ID, name, version, type, desc, PKG_TARGET_ARCH);
    if (bundle[0] != '\0') {
        fprintf(fp, "bundle = \"%s\"\n", bundle);
    }
    fprintf(fp,
        "\n[entry]\n"
        "binary = \"%s\"\n"
        "icon = \"%s\"\n"
        "assets = []\n\n"
        "[dependencies]\n"
        "requires = [",
        binary, icon);

    bool first_dep = true;
    char *tok = strtok(deps_raw, ",");
    while (tok != NULL) {
        trim_inplace(tok);
        if (tok[0] != '\0') {
            fprintf(fp, "%s\"%s\"", first_dep ? "" : ", ", tok);
            first_dep = false;
        }
        tok = strtok(NULL, ",");
    }
    fprintf(fp, "]\n");
    fclose(fp);

    printf("Created %s — run 'pkg build' to create your .pkg archive.\n", out_path);
    return 0;
}

static bool verify_elf64_x86_64(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "pkg build: cannot open entry binary '%s': %s\n", path, strerror(errno));
        return false;
    }
    uint8_t ehdr[20];
    size_t n = fread(ehdr, 1U, sizeof(ehdr), fp);
    fclose(fp);
    if (n < 20U || ehdr[0] != 0x7FU || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F') {
        fprintf(stderr, "pkg build: '%s' is not an ELF binary (set arch = \"any\" for scripts)\n", path);
        return false;
    }
    if (ehdr[4] != 2U || ehdr[5] != 1U) {
        fprintf(stderr, "pkg build: '%s' is not 64-bit little-endian ELF\n", path);
        return false;
    }
    uint16_t machine = (uint16_t)((uint16_t)ehdr[18] | ((uint16_t)ehdr[19] << 8));
    if (machine != 62U) {
        fprintf(stderr, "pkg build: '%s' has ELF machine %u (expected 62 = x86_64)\n", path, (unsigned)machine);
        return false;
    }
    return true;
}

static int cmd_build(int argc, char **argv)
{
    const char *manifest_path = "EaglePkg.toml";
    const char *explicit_out = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            explicit_out = argv[++i];
        } else if (argv[i][0] != '-') {
            manifest_path = argv[i];
        }
    }

    struct pkg_meta m;
    if (!parse_pkg_toml_file(manifest_path, &m)) {
        fprintf(stderr, "pkg build: cannot read manifest '%s'\n", manifest_path);
        return 1;
    }

    /* Friendly field-by-field validation (catches blank template fields clearly) */
    if (m.format[0] == '\0') { snprintf(m.format, sizeof(m.format), "%s", PKG_FORMAT_ID); }
    if (strcmp(m.format, PKG_FORMAT_ID) != 0) {
        fprintf(stderr, "pkg build: %s: unsupported format '%s' (expected '%s')\n",
                manifest_path, m.format, PKG_FORMAT_ID);
        return 1;
    }
    if (m.name[0] == '\0') {
        fprintf(stderr, "pkg build: %s: package.name is empty\n", manifest_path);
        return 1;
    }
    if (!is_valid_pkg_name(m.name)) {
        fprintf(stderr, "pkg build: %s: package.name '%s' contains invalid characters\n",
                manifest_path, m.name);
        return 1;
    }
    if (m.version[0] == '\0') {
        fprintf(stderr, "pkg build: %s: package.version is empty\n", manifest_path);
        return 1;
    }
    if (strcmp(m.type, "cli") != 0 && strcmp(m.type, "app") != 0) {
        fprintf(stderr, "pkg build: %s: package.type must be \"cli\" or \"app\" (got '%s')\n",
                manifest_path, m.type);
        return 1;
    }
    if (m.arch[0] == '\0') { snprintf(m.arch, sizeof(m.arch), "%s", PKG_TARGET_ARCH); }
    if (m.entry[0] == '\0') {
        fprintf(stderr, "pkg build: %s: entry.binary is empty\n", manifest_path);
        return 1;
    }
    if (strcmp(m.arch, "any") != 0 && !verify_elf64_x86_64(m.entry)) {
        return 1;
    }

    bool is_app = (strcmp(m.type, "app") == 0);
    if (is_app) {
        if (m.bundle[0] == '\0') {
            snprintf(m.bundle, sizeof(m.bundle), "%s.app", m.name);
        }
        size_t blen = strlen(m.bundle);
        if (blen < 5U || strcmp(m.bundle + blen - 4U, ".app") != 0 || strchr(m.bundle, '/') != NULL) {
            fprintf(stderr, "pkg build: %s: package.bundle '%s' must end with .app\n",
                    manifest_path, m.bundle);
            return 1;
        }
    }

    char out_pkg[256];
    if (explicit_out) {
        snprintf(out_pkg, sizeof(out_pkg), "%.255s", explicit_out);
    } else {
        snprintf(out_pkg, sizeof(out_pkg), "%s-%s.pkg", m.name, m.version);
    }

    const char *bin_base = path_basename(m.entry);
    char rel_entry[256];
    if (is_app) {
        snprintf(rel_entry, sizeof(rel_entry), "Applications/%s/%s", m.bundle, bin_base);
    } else {
        snprintf(rel_entry, sizeof(rel_entry), "bin/%s", bin_base);
    }

    /* Render canonical PKGINFO */
    char pkginfo[4096];
    int ppos = snprintf(pkginfo, sizeof(pkginfo),
        "format = \"%s\"\n"
        "os = \"%s\"\n"
        "arch = \"%s\"\n"
        "abi = \"%s\"\n\n"
        "[package]\n"
        "name = \"%s\"\n"
        "version = \"%s\"\n"
        "type = \"%s\"\n"
        "description = \"%s\"\n"
        "entry = \"%s\"\n",
        PKG_FORMAT_ID, PKG_TARGET_OS, m.arch, PKG_TARGET_ABI,
        m.name, m.version, m.type, m.description, rel_entry);
    if (is_app) {
        ppos += snprintf(pkginfo + ppos, sizeof(pkginfo) - (size_t)ppos,
                         "bundle = \"%s\"\n", m.bundle);
    }
    ppos += snprintf(pkginfo + ppos, sizeof(pkginfo) - (size_t)ppos,
                     "\n[dependencies]\nrequires = [");
    for (size_t i = 0U; i < m.requires_count; i++) {
        ppos += snprintf(pkginfo + ppos, sizeof(pkginfo) - (size_t)ppos,
                         "%s\"%s\"", (i > 0U) ? ", " : "", m.requires[i]);
    }
    ppos += snprintf(pkginfo + ppos, sizeof(pkginfo) - (size_t)ppos, "]\n");

    FILE *out = fopen(out_pkg, "wb");
    if (!out) {
        fprintf(stderr, "pkg build: cannot create '%s': %s\n", out_pkg, strerror(errno));
        return 1;
    }

    size_t written_entries = 0U;
    bool ok = ustar_write_buffer_entry(out, "PKGINFO", pkginfo, (size_t)ppos, 0644U);

    if (ok && is_app) {
        char adir[200], apinfo[240];
        snprintf(adir, sizeof(adir), "Applications/%s", m.bundle);
        snprintf(apinfo, sizeof(apinfo), "Applications/%s/PKGINFO", m.bundle);
        ok = ustar_write_dir_entry(out, adir, 0755U) &&
             ustar_write_buffer_entry(out, apinfo, pkginfo, (size_t)ppos, 0644U);
        written_entries += 2U;
    }

    if (ok) {
        ok = ustar_write_file_entry(out, rel_entry, m.entry, 0755U);
        written_entries++;
    }

    if (ok && is_app && m.icon[0] != '\0') {
        char icon_rel[256];
        snprintf(icon_rel, sizeof(icon_rel), "Applications/%s/%s", m.bundle, path_basename(m.icon));
        ok = ustar_write_file_entry(out, icon_rel, m.icon, 0644U);
        written_entries++;
    }

    for (size_t i = 0U; ok && i < m.assets_count; i++) {
        char asset_rel[256];
        if (is_app) {
            snprintf(asset_rel, sizeof(asset_rel), "Applications/%s/%s", m.bundle, path_basename(m.assets[i]));
        } else {
            snprintf(asset_rel, sizeof(asset_rel), "share/%s/%s", m.name, path_basename(m.assets[i]));
        }
        ok = ustar_write_file_entry(out, asset_rel, m.assets[i], 0644U);
        written_entries++;
    }

    if (ok) { ok = ustar_finish(out); }
    fclose(out);

    if (!ok) {
        (void)unlink(out_pkg);
        fprintf(stderr, "pkg build: failed to write '%s'\n", out_pkg);
        return 1;
    }

    struct stat st;
    uint64_t pkg_bytes = (stat(out_pkg, &st) == 0) ? (uint64_t)st.st_size : 0ULL;
    printf("Built %s (%llu bytes, %s, %zu payload entries)\n",
           out_pkg, (unsigned long long)pkg_bytes, m.type, written_entries);
    return 0;
}

/* -------------------------------------------------------------------------
 * Entry Point & CLI Dispatch
 * ------------------------------------------------------------------------- */
static void usage(void)
{
    printf("EagleOS Package Manager (pkg v0.10.1) — format: .pkg (%s)\n", PKG_FORMAT_ID);
    printf("Usage:\n");
    printf("  pkg update                              Download repository INDEX.toml\n");
    printf("  pkg search [query]                      Search available packages\n");
    printf("  pkg list                                List installed CLI packages and .app bundles\n");
    printf("  pkg info <name | file.pkg>              Show package metadata\n");
    printf("  pkg verify <file.pkg>                   Strictly validate an EagleOS .pkg archive\n");
    printf("  pkg install <name|file.pkg> [...]       Install one or more packages (resolves deps)\n");
    printf("  pkg upgrade [--force] [name|file ...]   Upgrade installed package(s) or all packages\n");
    printf("  pkg remove [--force] <name> [...]       Uninstall one or more packages (checks rdeps)\n");
    printf("  pkg run <name> [args...]                Launch an installed .app or CLI package\n");
    printf("  pkg init [--force]                      Interactive wizard to create EaglePkg.toml\n");
    printf("  pkg init --template [file]              Create blank valid EaglePkg.toml template\n");
    printf("  pkg build [manifest] [-o out.pkg]       Build a .pkg from EaglePkg.toml\n");
}

int main(int argc, char **argv)
{
    load_config();

    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return (argc < 2) ? 1 : 0;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "update") == 0) {
        return cmd_update();
    }
    if (strcmp(cmd, "search") == 0) {
        return cmd_search((argc >= 3) ? argv[2] : NULL);
    }
    if (strcmp(cmd, "list") == 0) {
        return cmd_list();
    }
    if (strcmp(cmd, "info") == 0) {
        if (argc < 3) { fprintf(stderr, "Usage: pkg info <name | file.pkg>\n"); return 1; }
        return cmd_info(argv[2]);
    }
    if (strcmp(cmd, "verify") == 0) {
        if (argc < 3) { fprintf(stderr, "Usage: pkg verify <file.pkg>\n"); return 1; }
        return cmd_verify(argv[2]);
    }
    if (strcmp(cmd, "install") == 0) {
        if (argc < 3) { fprintf(stderr, "Usage: pkg install <name | file.pkg>\n"); return 1; }
        int rc = 0;
        for (int i = 2; i < argc; i++) {
            if (install_package_by_name_or_file(argv[i], 0) != 0) { rc = 1; break; }
        }
        return rc;
    }
    if (strcmp(cmd, "upgrade") == 0) {
        return cmd_upgrade(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "remove") == 0 || strcmp(cmd, "uninstall") == 0) {
        return cmd_remove_many(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "run") == 0) {
        if (argc < 3) { fprintf(stderr, "Usage: pkg run <name> [args...]\n"); return 1; }
        return cmd_run(argv[2], argc - 3, argv + 3);
    }
    if (strcmp(cmd, "init") == 0) {
        return cmd_init(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "build") == 0) {
        return cmd_build(argc - 2, argv + 2);
    }

    fprintf(stderr, "pkg: unknown command '%s'\n", cmd);
    usage();
    return 1;
}
