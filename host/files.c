/* Files: Windows paths over host directories, file handles, directory
 * enumeration and file mappings.
 *
 * The guest sees one drive. PORT_GAME_ROOT (port_game.h) is the read-mostly game
 * installation; profile folders and the rest of C: are writable directories
 * under the host data root. Every component is resolved case-insensitively,
 * as NTFS lookups are.
 *
 * Shared storage (/sdcard) is a FUSE file system: each lookup, open and
 * directory read is a round trip to the media provider, and a mapped page
 * fault is another. A game may probe every UI/data file as a loose file before it
 * reads its .pak archives (hundreds of misses per screen) and reads archive
 * entries through small mapped windows. Listings of the game's directories
 * are therefore kept in memory (they change only through this file), archive
 * windows are read in one call, and the guest machine is released while the
 * host waits on the file system, so FMOD keeps mixing. */
#define _GNU_SOURCE
#include "host.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define WIN_MAX_PATH 260

/* zipmount.c: the launcher base's reader of a stored ZIP (its header, inlined there). */
#define ZM_SIDECAR 1u
typedef struct zm_entry {
    uint64_t offset;          /* data offset in the archive (stored entries) */
    uint64_t size;            /* the file's size */
    uint32_t crc;             /* CRC-32 of its bytes */
    uint32_t flags;           /* ZM_SIDECAR: read it from the sidecar folder instead */
    uint64_t time;            /* modification time, ms since 1970; 0 unknown */
    const char *path;         /* relative, '/' separated, not terminated: see length */
    uint16_t length;
} zm_entry;
typedef struct zm_mount zm_mount;
zm_mount *zm_from_env(const char *part);
const zm_entry *zm_find(const zm_mount *mount, const char *path);
long long zm_pread(const zm_mount *mount, const zm_entry *entry, void *buffer, size_t size, uint64_t at);
int zm_list(const zm_mount *mount, const char *folder, int (*visit)(const zm_entry *entry, void *user), void *user);
size_t zm_count(const zm_mount *mount);

typedef struct { const char *win; char host[1024]; } mount_t;
static mount_t mounts[8];
static int mount_count;
static char game_root[1024], data_root[1024], overlay_root[1024];
static zm_mount *game_zip;    /* the game part played straight from a stored ZIP */
static int zip_lookup(const char *windows_path, const zm_entry **entry);
static char cwd[WIN_MAX_PATH] = PORT_GAME_ROOT "\\" PORT_GAME_BIN;
static pthread_mutex_t cwd_lock = PTHREAD_MUTEX_INITIALIZER;

const char *void_root_dir(void) { return game_root; }
const char *void_data_dir(void) { return data_root; }

/* ---------------------------------------------------- directory listings */
typedef struct {
    char *name;
    uint32_t folded;            /* hash of the ASCII-case-folded name */
    unsigned char kind;         /* DT_DIR, DT_REG or DT_UNKNOWN */
    unsigned char stat_valid;
    struct stat st;
} listed_entry;

typedef struct dir_listing {
    struct dir_listing *next;
    uint64_t key;
    char *path;
    int count;
    listed_entry *entries;
} dir_listing;

#define LISTING_BUCKETS 2048u
static dir_listing *listings[LISTING_BUCKETS];
static pthread_mutex_t listing_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t listing_hits, listing_loads;

static uint64_t path_key(const char *path, size_t length)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < length; ++i) h = (h ^ (uint8_t)path[i]) * 1099511628211ull;
    return h;
}

static uint32_t folded_hash(const char *name)
{
    uint32_t h = 2166136261u;
    for (const char *p = name; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
        h = (h ^ c) * 16777619u;
    }
    return h;
}

static int under(const char *path, const char *root)
{
    size_t n = strlen(root);
    return n && !strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

/* Only the installation and the port's overlay: profiles and saves change
 * outside this cache's view (the game's own writes go there). */
static int cacheable(const char *dir)
{
    return under(dir, game_root) || under(dir, overlay_root);
}

/* Installation archives are immutable during normal play. A writer opts this
 * process out of read-ahead, including while writable mapped views stay open. */
static int archive_cache_disabled;
static int archive_path(const char *path)
{
    size_t n = path ? strlen(path) : 0;
    return n >= 4 && cacheable(path) && !strcasecmp(path + n - 4, ".pak");
}
static void archive_changed(const char *path)
{
    if (archive_path(path)) __atomic_store_n(&archive_cache_disabled, 1, __ATOMIC_RELEASE);
}

static void listing_free(dir_listing *l)
{
    for (int i = 0; i < l->count; ++i) free(l->entries[i].name);
    free(l->entries);
    free(l->path);
    free(l);
}

/* Caller holds listing_lock. NULL when the directory cannot be read. */
static dir_listing *listing_get(const char *dir, int load)
{
    size_t length = strlen(dir);
    uint64_t key = path_key(dir, length);
    dir_listing **slot = &listings[key % LISTING_BUCKETS];
    for (dir_listing *l = *slot; l; l = l->next)
        if (l->key == key && !strcmp(l->path, dir)) { ++listing_hits; return l; }
    if (!load) return NULL;
    DIR *d = opendir(length ? dir : "/");
    if (!d) return NULL;
    dir_listing *l = (dir_listing *)calloc(1, sizeof *l);
    int capacity = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (l->count == capacity) {
            capacity = capacity ? capacity * 2 : 32;
            l->entries = (listed_entry *)realloc(l->entries, sizeof *l->entries * (size_t)capacity);
        }
        listed_entry *entry = &l->entries[l->count++];
        memset(entry, 0, sizeof *entry);
        entry->name = strdup(e->d_name);
        entry->folded = folded_hash(e->d_name);
        entry->kind = e->d_type == DT_DIR ? DT_DIR : e->d_type == DT_REG ? DT_REG : DT_UNKNOWN;
    }
    closedir(d);
    l->key = key;
    l->path = strdup(dir);
    l->next = *slot;
    *slot = l;
    ++listing_loads;
    return l;
}

static listed_entry *listing_find(dir_listing *l, const char *name)
{
    uint32_t folded = folded_hash(name);
    for (int i = 0; i < l->count; ++i)
        if (l->entries[i].folded == folded && !strcasecmp(l->entries[i].name, name)) return &l->entries[i];
    return NULL;
}

/* A directory's contents changed through this host (created, removed, renamed). */
static void listing_forget(const char *dir)
{
    size_t length = strlen(dir);
    uint64_t key = path_key(dir, length);
    pthread_mutex_lock(&listing_lock);
    for (dir_listing **slot = &listings[key % LISTING_BUCKETS]; *slot;) {
        dir_listing *l = *slot;
        if (l->key == key && !strcmp(l->path, dir)) { *slot = l->next; listing_free(l); }
        else slot = &l->next;
    }
    pthread_mutex_unlock(&listing_lock);
}

/* A file's parent listing; a removed or renamed directory also drops its subtree. */
static void listing_forget_parent(const char *path, int subtree)
{
    archive_changed(path);
    char parent[2048];
    snprintf(parent, sizeof parent, "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash) *slash = 0;
    listing_forget(parent);
    if (!subtree) return;
    pthread_mutex_lock(&listing_lock);
    for (unsigned b = 0; b < LISTING_BUCKETS; ++b) {
        for (dir_listing **slot = &listings[b]; *slot;) {
            dir_listing *l = *slot;
            if (under(l->path, path)) { *slot = l->next; listing_free(l); }
            else slot = &l->next;
        }
    }
    pthread_mutex_unlock(&listing_lock);
}

/* 1 present (actual spelling and kind returned), 0 absent, -1 not answerable. */
static int listing_lookup(const char *dir, const char *name, char *actual, size_t cap, unsigned char *kind, int load)
{
    if (!cacheable(dir)) return -1;
    pthread_mutex_lock(&listing_lock);
    dir_listing *l = listing_get(dir, load);
    int result = -1;
    if (l) {
        listed_entry *entry = listing_find(l, name);
        result = entry != NULL;
        if (entry) {
            snprintf(actual, cap, "%s", entry->name);
            if (kind) *kind = entry->kind;
        }
    }
    pthread_mutex_unlock(&listing_lock);
    return result;
}

/* stat through the listing: archive enumeration stats every map file. */
static int cached_stat(const char *path, struct stat *out)
{
    char dir[2048];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash || !cacheable(path)) return stat(path, out);
    *slash = 0;
    const char *name = slash + 1;
    pthread_mutex_lock(&listing_lock);
    dir_listing *l = listing_get(dir, 1);
    listed_entry *entry = l ? listing_find(l, name) : NULL;
    int result;
    if (l && !entry) {
        errno = ENOENT;
        result = -1;
    } else if (entry && entry->stat_valid) {
        *out = entry->st;
        result = 0;
    } else {
        result = stat(path, out);
        int e = errno;
        if (!result && entry) { entry->st = *out; entry->stat_valid = 1; }
        errno = e;
    }
    pthread_mutex_unlock(&listing_lock);
    return result;
}

void void_files_set_overlay(const char *dir)
{
    snprintf(overlay_root, sizeof overlay_root, "%s", dir ? dir : "");
}

/* The app's private, fast storage for derived data (program binaries). */
static char cache_root[1024];
void void_files_set_cache(const char *dir) { snprintf(cache_root, sizeof cache_root, "%s", dir ? dir : ""); }
const char *void_cache_dir(void) { return cache_root[0] ? cache_root : NULL; }

/* "[files] ..." counters for the hitch log. */
void void_files_stats(uint64_t *hits, uint64_t *loads)
{
    pthread_mutex_lock(&listing_lock);
    *hits = listing_hits; *loads = listing_loads;
    pthread_mutex_unlock(&listing_lock);
}

static void mkdirs(const char *path)
{
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0775); *p = '/'; }
    }
    mkdir(tmp, 0775);
}

static void add_mount(const char *win, const char *host_fmt, const char *base)
{
    mount_t *m = &mounts[mount_count++];
    m->win = win;
    snprintf(m->host, sizeof m->host, host_fmt, base);
    mkdirs(m->host);
}

int void_files_init(const char *game, const char *data)
{
    snprintf(game_root, sizeof game_root, "%s", game);
    snprintf(data_root, sizeof data_root, "%s", data);
    /* Longest prefixes first. */
    add_mount("C:\\Users\\Player\\AppData\\Local\\Temp", "%s/Temp", data);
    add_mount("C:\\Users\\Player\\Documents", "%s/Documents", data);
    add_mount("C:\\Users\\Player\\AppData", "%s/AppData", data);
    add_mount("C:\\Users\\Public\\Documents", "%s/PublicDocuments", data);
    add_mount("C:\\ProgramData", "%s/ProgramData", data);
    add_mount(PORT_GAME_ROOT, "%s", game);
    add_mount("C:", "%s/drive_c", data);
    /* PORT_MOUNT_GAME: the folder is the archive's sidecar, which may not exist yet. */
    game_zip = zm_from_env("game");
    if (game_zip) {
        mkdirs(game_root);
        void_log("[void] game archive: %zu files, unpacked ones in %s", zm_count(game_zip), game_root);
    } else if (getenv("PORT_MOUNT_GAME") && *getenv("PORT_MOUNT_GAME")) {
        void_log("[void] game archive index %s unreadable or not this archive's", getenv("PORT_MOUNT_GAME"));
    }
    struct stat st;
    if (stat(game_root, &st) || !S_ISDIR(st.st_mode)) {
        void_log("[void] game root %s is missing", game_root);
        return 0;
    }
    return 1;
}

/* Normalize a Windows path to "C:\a\b" (no trailing separator, no . or ..).
 * Returns 0 if it cannot be represented. */
static int normalize(const char *in, char *out, size_t cap)
{
    char work[1024];
    size_t n = 0;
    const char *p = in;
    if (!strncmp(p, "\\\\?\\", 4)) p += 4;
    if (((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':') {
        if (p[2] == '\\' || p[2] == '/') {
            snprintf(work, sizeof work, "C:%s", p + 2);
        } else {
            pthread_mutex_lock(&cwd_lock);
            snprintf(work, sizeof work, "%s\\%s", cwd, p + 2);
            pthread_mutex_unlock(&cwd_lock);
        }
    } else if (p[0] == '\\' || p[0] == '/') {
        snprintf(work, sizeof work, "C:%s", p);
    } else {
        pthread_mutex_lock(&cwd_lock);
        snprintf(work, sizeof work, "%s\\%s", cwd, p);
        pthread_mutex_unlock(&cwd_lock);
    }
    /* Split and rebuild. */
    char *parts[128];
    int count = 0;
    for (char *s = work; *s; ++s) if (*s == '/') *s = '\\';
    char *save = NULL;
    char *tok = strtok_r(work + 2, "\\", &save);
    while (tok) {
        if (!strcmp(tok, ".") || !*tok) {
        } else if (!strcmp(tok, "..")) {
            if (count) --count;
        } else {
            /* Windows strips trailing dots and spaces from components. */
            size_t len = strlen(tok);
            while (len > 1 && (tok[len - 1] == '.' || tok[len - 1] == ' ')) tok[--len] = 0;
            if (count == 128) return 0;
            parts[count++] = tok;
        }
        tok = strtok_r(NULL, "\\", &save);
    }
    n = (size_t)snprintf(out, cap, "C:");
    for (int i = 0; i < count; ++i) {
        n += (size_t)snprintf(out + n, n < cap ? cap - n : 0, "\\%s", parts[i]);
        if (n >= cap) return 0;
    }
    if (count == 0) snprintf(out, cap, "C:\\");
    return 1;
}

/* Append component `name` to host path `base`, matching an existing entry
 * case-insensitively. Returns 1 if the entry exists, 0 if it does not. */
static int resolve_component(char *base, size_t cap, const char *name, unsigned char *kind, int cache_only)
{
    size_t len = strlen(base);
    char actual[512];
    int listed = listing_lookup(base, name, actual, sizeof actual, kind, !cache_only);
    if (listed >= 0) {
        snprintf(base + len, cap - len, "/%s", listed ? actual : name);
        return listed;
    }
    if (cache_only) return -1;
    if (kind) *kind = DT_UNKNOWN;
    snprintf(base + len, cap - len, "/%s", name);
    struct stat st;
    if (!lstat(base, &st)) {
        if (kind) *kind = S_ISDIR(st.st_mode) ? DT_DIR : DT_REG;
        return 1;
    }
    base[len] = 0;
    DIR *d = opendir(len ? base : "/");
    int found = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcasecmp(e->d_name, name)) {
                snprintf(base + len, cap - len, "/%s", e->d_name);
                found = 1;
                break;
            }
        }
        closedir(d);
    }
    if (!found) snprintf(base + len, cap - len, "/%s", name);
    return found;
}

/* Resolution flags: the port's overlay shadows game files for reading. */
#define RESOLVE_OVERLAY 1
#define RESOLVE_CACHED_ONLY 2

/* The path below a mount, resolved component by component under `root`.
 * Returns 1 if the leaf exists, 0 if not, with *parent_ok as below. */
static int resolve_below(char *host, size_t cap, const char *root, const char *rest, int *parent_ok,
                         unsigned char *leaf_kind, int cache_only)
{
    snprintf(host, cap, "%s", root);
    int ok = 1, leaf = 1;
    char component[512];
    if (leaf_kind) *leaf_kind = DT_DIR;
    while (*rest) {
        while (*rest == '\\') ++rest;
        if (!*rest) break;
        size_t k = 0;
        while (rest[k] && rest[k] != '\\' && k < sizeof component - 1) { component[k] = rest[k]; ++k; }
        component[k] = 0;
        rest += k;
        int last = !*rest || (rest[0] == '\\' && !rest[1]);
        if (!ok) {
            size_t len = strlen(host);
            snprintf(host + len, cap - len, "/%s", component);
            leaf = 0;
        } else {
            unsigned char kind = DT_UNKNOWN;
            int exists = resolve_component(host, cap, component, &kind, cache_only);
            if (exists < 0) return -1;
            if (!exists && !last) ok = 0;
            if (last) { leaf = exists; if (leaf_kind) *leaf_kind = kind; }
        }
    }
    if (parent_ok) *parent_ok = ok;
    return ok && leaf;
}

/* Windows path (UTF-8) -> host path. *exists_parent reports whether every
 * component but the last exists (ERROR_PATH_NOT_FOUND vs FILE_NOT_FOUND);
 * *leaf reports the last one: 1 present, 0 absent. */
static char *to_host_ex(const char *windows_path, int flags, int *parent_exists, int *leaf, char *normalized_out)
{
    char norm[1024];
    if (!windows_path || !normalize(windows_path, norm, sizeof norm)) return NULL;
    if (normalized_out) snprintf(normalized_out, 1024, "%s", norm);
    const mount_t *best = NULL;
    size_t best_len = 0;
    for (int i = 0; i < mount_count; ++i) {
        size_t l = strlen(mounts[i].win);
        if (!strncasecmp(norm, mounts[i].win, l) && (norm[l] == 0 || norm[l] == '\\') && l > best_len) {
            best = &mounts[i];
            best_len = l;
        }
    }
    if (!best) return NULL;
    int cache_only = (flags & RESOLVE_CACHED_ONLY) != 0;
    if (cache_only && !cacheable(best->host)) return NULL;
    char *host = (char *)malloc(2048);
    const char *rest = norm + best_len;
    /* A regular file of the overlay replaces the installation's for reading. */
    if ((flags & RESOLVE_OVERLAY) && overlay_root[0] && !strcmp(best->host, game_root) && *rest) {
        int overlay_parent = 0;
        unsigned char kind = DT_UNKNOWN;
        int present = resolve_below(host, 2048, overlay_root, rest, &overlay_parent, &kind, cache_only);
        if (present < 0) { free(host); return NULL; }
        if (present && kind != DT_DIR) {
            if (parent_exists) *parent_exists = 1;
            if (leaf) *leaf = 1;
            return host;
        }
    }
    int ok = 1;
    int present = resolve_below(host, 2048, best->host, rest, &ok, NULL, cache_only);
    if (present < 0) { free(host); return NULL; }
    if (parent_exists) *parent_exists = ok;
    if (leaf) *leaf = present;
    return host;
}

static char *to_host(const char *windows_path, int *parent_exists, char *normalized_out)
{
    return to_host_ex(windows_path, 0, parent_exists, NULL, normalized_out);
}

char *void_path_to_host(const char *windows_path) { return to_host(windows_path, NULL, NULL); }

/* The overlay's twin of an installation directory, for merged listings. */
static char *overlay_dir(const char *windows_dir)
{
    char norm[1024];
    if (!overlay_root[0] || !normalize(windows_dir, norm, sizeof norm)) return NULL;
    static const char game_mount[] = PORT_GAME_ROOT;
    size_t l = sizeof game_mount - 1;
    if (strncasecmp(norm, game_mount, l) || (norm[l] && norm[l] != '\\')) return NULL;
    char *host = (char *)malloc(2048);
    int parent_ok = 0;
    unsigned char kind = DT_UNKNOWN;
    if (!resolve_below(host, 2048, overlay_root, norm + l, &parent_ok, &kind, 0) || kind == DT_REG) {
        free(host);
        return NULL;
    }
    return host;
}

uint32_t void_cwd_get(char *out, uint32_t cap)
{
    pthread_mutex_lock(&cwd_lock);
    uint32_t n = (uint32_t)snprintf(out, cap, "%s", cwd);
    pthread_mutex_unlock(&cwd_lock);
    return n;
}

int void_cwd_set(const char *windows_path)
{
    char norm[1024];
    if (!normalize(windows_path, norm, sizeof norm)) return 0;
    char *host = to_host(norm, NULL, NULL);
    struct stat st;
    int ok = host && !stat(host, &st) && S_ISDIR(st.st_mode);
    free(host);
    if (!ok) ok = zip_lookup(norm, NULL) == 2;
    if (!ok) return 0;
    pthread_mutex_lock(&cwd_lock);
    snprintf(cwd, sizeof cwd, "%s", norm);
    pthread_mutex_unlock(&cwd_lock);
    return 1;
}

uint32_t void_errno_to_win32(int e)
{
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND_;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND_;
    case EACCES: case EPERM: case EROFS: return ERROR_ACCESS_DENIED_;
    case EEXIST: return ERROR_FILE_EXISTS_;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY_;
    case EBADF: return ERROR_INVALID_HANDLE_;
    case EINVAL: return ERROR_INVALID_PARAMETER_;
    case ENOSPC: return 112u;          /* ERROR_DISK_FULL */
    case ENOTEMPTY: return 145u;       /* ERROR_DIR_NOT_EMPTY */
    default: return ERROR_ACCESS_DENIED_;
    }
}

/* ------------------------------------------------------ game from a ZIP */
/* The launcher plays the game part straight from a ZIP whose files are stored
 * without compression (launcher/native/port_env.h, PORT_MOUNT_GAME). The
 * installation folder is then the archive's sidecar: its few compressed files,
 * unpacked, and whatever the game writes. A path that the folder and the port's
 * overlay lack is looked up in the archive's index: a stored file is read in
 * place, a directory exists while a file lies below it. A file the archive alone
 * has is copied into the folder before it is written. */
static int zip_any(const zm_entry *e, void *user) { (void)e; (void)user; return 1; }

/* 1: a stored file of the archive (*entry), 2: one of its directories, 0: neither. */
static int zip_lookup(const char *windows_path, const zm_entry **entry)
{
    static const char game_mount[] = PORT_GAME_ROOT;
    const size_t l = sizeof game_mount - 1;
    char norm[1024];
    if (!game_zip || !windows_path || !normalize(windows_path, norm, sizeof norm) ||
        strncasecmp(norm, game_mount, l) || (norm[l] && norm[l] != '\\')) return 0;
    const zm_entry *e = zm_find(game_zip, norm + l);
    if (e) {
        if (e->flags & ZM_SIDECAR) return 0;    /* unpacked into the folder: absent if not there */
        if (entry) *entry = e;
        return 1;
    }
    return zm_list(game_zip, norm + l, zip_any, NULL) ? 2 : 0;
}

/* A stored file (e) or a directory (NULL) as stat reports one of the folder. */
static void zip_stat(const zm_entry *e, struct stat *st)
{
    memset(st, 0, sizeof *st);
    st->st_mode = e ? S_IFREG | 0644 : S_IFDIR | 0755;
    st->st_nlink = 1;
    if (!e) return;
    st->st_ino = (ino_t)(uintptr_t)e;   /* distinct per file, as GetFileInformationByHandle reports */
    st->st_size = (off_t)e->size;
    st->st_mtim.tv_sec = (time_t)(e->time / 1000u);
    st->st_mtim.tv_nsec = (long)(e->time % 1000u) * 1000000L;
    st->st_atim = st->st_ctim = st->st_mtim;
}

/* A whole file of the installation by its path below it ('/' separated): the folder's (any case), else a
 * stored one of the archive the game plays from; NULL with errno. The PE images (pe_images.c). */
uint8_t *void_files_read_game(const char *relative, size_t *size)
{
    char windows[1024];
    int n = snprintf(windows, sizeof windows, PORT_GAME_ROOT "\\%s", relative);
    if (n < 0 || n >= (int)sizeof windows) { errno = ENAMETOOLONG; return NULL; }
    for (char *p = windows; *p; ++p) if (*p == '/') *p = '\\';
    int leaf = 0, error = ENOENT;
    char *host = to_host_ex(windows, 0, NULL, &leaf, NULL);
    const zm_entry *e = NULL;
    uint8_t *data = NULL;
    if (host && leaf) {
        FILE *f = fopen(host, "rb");
        long length = -1;
        if (f && !fseek(f, 0, SEEK_END)) length = ftell(f);
        if (f && length >= 0 && !fseek(f, 0, SEEK_SET) && (data = (uint8_t *)malloc(length ? (size_t)length : 1)) &&
            fread(data, 1, (size_t)length, f) == (size_t)length) *size = (size_t)length;
        else { error = f ? EIO : errno; free(data); data = NULL; }
        if (f) fclose(f);
    } else if (zip_lookup(windows, &e) == 1) {
        error = EIO;
        data = (uint8_t *)malloc(e->size ? (size_t)e->size : 1);
        for (uint64_t done = 0; data && done < e->size;) {
            long long got = zm_pread(game_zip, e, data + done, (size_t)(e->size - done), done);
            if (got > 0) done += (uint64_t)got;
            else { free(data); data = NULL; }
        }
        if (data) *size = (size_t)e->size;
    }
    free(host);
    if (!data) errno = error;
    return data;
}

/* The folder's missing directories down to host_dir, as the archive implies them. */
static void zip_materialize(const char *host_dir)
{
    char path[2048];
    if (!under(host_dir, game_root) || snprintf(path, sizeof path, "%s", host_dir) >= (int)sizeof path) return;
    size_t length = strlen(path);
    for (size_t i = strlen(game_root) + 1; i <= length; ++i) {
        if (path[i] != '/' && path[i]) continue;
        char c = path[i];
        path[i] = 0;
        if (!mkdir(path, 0775)) listing_forget_parent(path, 0);
        path[i] = c;
    }
}

/* A virtual ZIP parent already exists for Windows, even before its sidecar directory does. */
static int zip_materialize_parent(const char *windows_path, char *host)
{
    char parent[1024];
    char *cut = normalize(windows_path, parent, sizeof parent) ? strrchr(parent, '\\') : NULL;
    char *last = strrchr(host, '/');
    if (!cut || !last) return 0;
    *cut = 0;
    if (zip_lookup(parent, NULL) != 2) return 0;
    *last = 0;
    zip_materialize(host);
    *last = '/';
    return 1;
}

/* A file only the archive has, about to be written: its bytes (unless truncated
 * anyway) go to the folder first. 0 or the Win32 error. */
static uint32_t zip_copy_up(const zm_entry *e, const char *host, int copy)
{
    char dir[2048];
    snprintf(dir, sizeof dir, "%s", host);
    char *slash = strrchr(dir, '/');
    if (!slash) return ERROR_PATH_NOT_FOUND_;
    *slash = 0;
    zip_materialize(dir);
    int out = open(host, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
    if (out < 0) return errno == EEXIST ? 0 : void_errno_to_win32(errno);
    uint8_t buffer[65536];
    uint32_t error = 0;
    for (uint64_t at = 0; copy && at < e->size && !error;) {
        long long got = zm_pread(game_zip, e, buffer, sizeof buffer, at);
        if (got <= 0) { error = got ? void_errno_to_win32(errno) : 30u; break; }   /* ERROR_READ_FAULT */
        for (long long done = 0; done < got && !error;) {
            ssize_t put = write(out, buffer + done, (size_t)(got - done));
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) error = put ? void_errno_to_win32(errno) : 29u;           /* ERROR_WRITE_FAULT */
            else done += put;
        }
        at += (uint64_t)got;
    }
    if (close(out) && !error) error = void_errno_to_win32(errno);
    if (error) unlink(host);
    listing_forget_parent(host, 0);
    return error;
}

/* ----------------------------------------------------------- file objects */
typedef struct {
    int fd;
    uint32_t granted_access;
    int std_stream;       /* 0 none, 1 stdin, 2 stdout, 3 stderr */
    int is_dir;
    char *host_path;
    int delete_on_close;
    char line[512];       /* buffered guest console output */
    size_t line_len;
    unsigned keep_times;
    struct timespec kept_times[2]; /* SetFileTime(-1) suppresses this handle's updates */
    const zm_entry *zip;  /* a stored file of the game archive (fd -1), read in place */
    uint64_t zip_position;
} file_t;

static int file_restore_kept_times(file_t *f)
{
    if (!f->keep_times) return 0;
    struct timespec times[2] = { {0, UTIME_OMIT}, {0, UTIME_OMIT} };
    for (unsigned i = 0; i < 2; ++i) if (f->keep_times & (1u << i)) times[i] = f->kept_times[i];
    int result;
    do { result = futimens(f->fd, times); } while (result && errno == EINTR);
    return result;
}

static void listing_forget_parent(const char *path, int subtree);

static void file_destroy(void_object *o)
{
    file_t *f = (file_t *)o->data;
    if (f->fd >= 0 && !f->std_stream) { file_restore_kept_times(f); close(f->fd); }
    if (f->delete_on_close && f->host_path) unlink(f->host_path);
    /* A written file's size and times changed under its cached listing. */
    if (f->host_path && (f->delete_on_close || (f->granted_access & 0x50000006u)))
        listing_forget_parent(f->host_path, 0);
    free(f->host_path);
}

static uint32_t file_handle(int fd, const char *host_path, int std_stream)
{
    void_object *o = void_object_new(VOID_OBJ_FILE, sizeof(file_t));
    file_t *f = (file_t *)o->data;
    f->fd = fd;
    f->std_stream = std_stream;
    f->host_path = host_path ? strdup(host_path) : NULL;
    o->destroy = file_destroy;
    o->signaled = 1;
    return void_handle_new(o);
}

static file_t *file_get(uint32_t h)
{
    void_object *o = void_handle_get(h, VOID_OBJ_FILE);
    return o ? (file_t *)o->data : NULL;
}

int void_file_host_fd(uint32_t h)
{
    file_t *f = file_get(h);
    return f ? f->fd : -1;
}

/* A read-only handle of a stored file of the game archive: no descriptor of its own. */
static uint32_t zip_handle(const zm_entry *e, uint32_t access)
{
    uint32_t h = file_handle(-1, NULL, 0);
    file_t *f = file_get(h);
    f->zip = e;
    f->granted_access = access;
    return h;
}

/* SetFilePointer(Ex) of such a handle: -1 for a position before the start. */
static off_t zip_seek(file_t *f, int64_t distance, int whence)
{
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)f->zip_position : (int64_t)f->zip->size;
    if (distance > 0 && base > INT64_MAX - distance) return -1;
    if (base + distance < 0) return -1;
    f->zip_position = (uint64_t)(base + distance);
    return (off_t)f->zip_position;
}

static uint32_t std_handles[3];

void void_files_std_init(void)
{
    std_handles[0] = file_handle(0, NULL, 1);
    std_handles[1] = file_handle(1, NULL, 2);
    std_handles[2] = file_handle(2, NULL, 3);
}

#define GENERIC_READ_ 0x80000000u
#define GENERIC_WRITE_ 0x40000000u
#define FILE_WRITE_DATA_ 0x0002u
#define FILE_APPEND_DATA_ 0x0004u
#define CREATE_NEW_ 1u
#define CREATE_ALWAYS_ 2u
#define OPEN_EXISTING_ 3u
#define OPEN_ALWAYS_ 4u
#define TRUNCATE_EXISTING_ 5u
#define FILE_FLAG_DELETE_ON_CLOSE_ 0x04000000u
#define FILE_FLAG_BACKUP_SEMANTICS_ 0x02000000u

/* Files the game hides (port_game_hidden_file), e.g. startup movies: a missing one is passed over. */
static int skipped_movie(const char *path)
{
    const char *name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    const char *slash = strrchr(name, '/');
    if (slash) name = slash + 1;
    return port_game_hidden_file(name);
}

/* Host side of CreateFile: runs with the guest machine released, so it only
 * touches host state; *error is the thread's next last-error value. */
static uint32_t create_file(const char *path, uint32_t access, uint32_t disposition, uint32_t flags, uint32_t *error)
{
    *error = 0;
    if (!path || !*path) { *error = ERROR_PATH_NOT_FOUND_; return WIN_INVALID_HANDLE; }
    if (disposition == OPEN_EXISTING_ && skipped_movie(path)) {
        VLOG("[void] CreateFile(%s): startup movie skipped", path);
        *error = ERROR_FILE_NOT_FOUND_;
        return WIN_INVALID_HANDLE;
    }
    if (!strncasecmp(path, "\\\\.\\", 4) || !strcasecmp(path, "CONOUT$") || !strcasecmp(path, "CONIN$")) {
        void_log("[void] CreateFile(%s): device paths are not supported", path);
        *error = ERROR_FILE_NOT_FOUND_;
        return WIN_INVALID_HANDLE;
    }
    int write = (access & (GENERIC_WRITE_ | FILE_WRITE_DATA_ | FILE_APPEND_DATA_ | 0x10000000u)) != 0;
    int read = (access & (GENERIC_READ_ | 0x0001u | 0x10000000u)) != 0 || !write;
    int oflags = O_CLOEXEC | (write ? (read ? O_RDWR : O_WRONLY) : O_RDONLY);
    switch (disposition) {
    case CREATE_NEW_: oflags |= O_CREAT | O_EXCL; break;
    case CREATE_ALWAYS_: oflags |= O_CREAT | O_TRUNC; break;
    case OPEN_EXISTING_: break;
    case OPEN_ALWAYS_: oflags |= O_CREAT; break;
    case TRUNCATE_EXISTING_: oflags |= O_TRUNC; break;
    default:
        *error = ERROR_INVALID_PARAMETER_;
        return WIN_INVALID_HANDLE;
    }
    int parent_ok = 0, leaf = -1;
    int plain_read = !write && disposition == OPEN_EXISTING_;
    char *host = to_host_ex(path, plain_read ? RESOLVE_OVERLAY : 0, &parent_ok, &leaf, NULL);
    if (!host) { *error = ERROR_PATH_NOT_FOUND_; return WIN_INVALID_HANDLE; }
    if (game_zip && (!parent_ok || !leaf)) {
        const zm_entry *archived = NULL;
        int kind = zip_lookup(path, &archived);
        if (kind == 1 && disposition == CREATE_NEW_) { free(host); *error = ERROR_FILE_EXISTS_; return WIN_INVALID_HANDLE; }
        if (kind == 1 && !write && !(oflags & O_TRUNC)) {
            free(host);
            *error = disposition == OPEN_ALWAYS_ ? ERROR_ALREADY_EXISTS_ : 0;
            return zip_handle(archived, access);
        }
        if (kind == 1) {
            uint32_t copied = zip_copy_up(archived, host, !(oflags & O_TRUNC));
            if (copied) { free(host); *error = copied; return WIN_INVALID_HANDLE; }
            parent_ok = leaf = 1;
        } else if (kind == 2) {
            if (!(flags & FILE_FLAG_BACKUP_SEMANTICS_)) { free(host); *error = ERROR_ACCESS_DENIED_; return WIN_INVALID_HANDLE; }
            zip_materialize(host);
            parent_ok = leaf = 1;
        } else if (!parent_ok && (oflags & O_CREAT)) {
            parent_ok = zip_materialize_parent(path, host);
        }
    }
    if (write || (oflags & (O_CREAT | O_TRUNC))) archive_changed(host);
    /* A listed directory answers the loose-file probes without a lookup. */
    char parent[2048];
    snprintf(parent, sizeof parent, "%s", host);
    char *slash = strrchr(parent, '/');
    if (slash) *slash = 0;
    int listed = slash && cacheable(parent);
    if (listed && (!parent_ok || (!leaf && !(oflags & O_CREAT)))) {
        *error = parent_ok ? ERROR_FILE_NOT_FOUND_ : ERROR_PATH_NOT_FOUND_;
        VLOG("[void] CreateFile(%s -> %s) failed: not listed", path, host);
        free(host);
        return WIN_INVALID_HANDLE;
    }
    if ((oflags & O_CREAT) && !write) oflags = (oflags & ~O_ACCMODE) | O_RDWR;
    /* Open first: OPEN_ALWAYS/CREATE_ALWAYS still report an existing file. */
    int existed = 0, created = 0, fd = -1;
    if (oflags & O_CREAT) {
        if (!(oflags & O_EXCL)) {
            fd = open(host, oflags & ~(O_CREAT | O_TRUNC), 0664);
            if (fd >= 0) {
                existed = 1;
                if ((oflags & O_TRUNC) && ftruncate(fd, 0)) { int e = errno; close(fd); fd = -1; errno = e; }
            } else if (errno == ENOENT) {
                fd = open(host, oflags | O_EXCL, 0664);
                created = fd >= 0;
            }
        } else {
            fd = open(host, oflags, 0664);
            created = fd >= 0;
        }
    } else {
        fd = open(host, oflags, 0664);
    }
    if (fd < 0 && (errno == EISDIR || errno == EACCES) && (flags & FILE_FLAG_BACKUP_SEMANTICS_))
        fd = open(host, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        uint32_t code = void_errno_to_win32(e);
        if (e == ENOENT && !parent_ok) code = ERROR_PATH_NOT_FOUND_;
        if (e == EISDIR) code = ERROR_ACCESS_DENIED_;
        VLOG("[void] CreateFile(%s -> %s) failed: %s", path, host, strerror(e));
        free(host);
        *error = code;
        return WIN_INVALID_HANDLE;
    }
    struct stat st;
    int is_dir = !fstat(fd, &st) && S_ISDIR(st.st_mode);
    if (is_dir && !(flags & FILE_FLAG_BACKUP_SEMANTICS_)) {
        close(fd);
        free(host);
        *error = ERROR_ACCESS_DENIED_;
        return WIN_INVALID_HANDLE;
    }
    if (write || created) listing_forget(parent);
    uint32_t h = file_handle(fd, host, 0);
    file_t *f = file_get(h);
    f->granted_access = access;
    f->is_dir = is_dir;
    if (flags & FILE_FLAG_DELETE_ON_CLOSE_) f->delete_on_close = 1;
    VLOG("[void] CreateFile(%s) -> %s handle %08X", path, host, h);
    free(host);
    *error = (existed && (disposition == CREATE_ALWAYS_ || disposition == OPEN_ALWAYS_)) ? ERROR_ALREADY_EXISTS_ : 0;
    return h;
}

#define K32 "kernel32.dll"

static uint32_t create_file_guest(char *path)
{
    uint32_t access = ARG(1), disposition = ARG(4), flags = ARG(5), error = 0;
    uint64_t start = void_perf_now_ns();
    /* Cached loose-file misses do no I/O; do not hand the whole guest to another thread for each probe. */
    if (path && *path && strncasecmp(path, "\\\\.\\", 4) &&
        strcasecmp(path, "CONOUT$") && strcasecmp(path, "CONIN$") &&
        disposition == OPEN_EXISTING_ && !(access & (GENERIC_WRITE_ | FILE_WRITE_DATA_ | FILE_APPEND_DATA_ | 0x10000000u))) {
        int parent_ok = 0, leaf = 1;
        char *known = to_host_ex(path, RESOLVE_OVERLAY | RESOLVE_CACHED_ONLY, &parent_ok, &leaf, NULL);
        int missing = known && !leaf && !zip_lookup(path, NULL);
        free(known);
        if (missing) {
            free(path);
            void_set_last_error(parent_ok ? ERROR_FILE_NOT_FOUND_ : ERROR_PATH_NOT_FOUND_);
            void_perf_add(VOID_PERF_FILE_OPEN, void_perf_now_ns() - start, 0);
            return WIN_INVALID_HANDLE;
        }
    }
    void_blocking_begin();
    uint32_t h = create_file(path, access, disposition, flags, &error);
    void_blocking_end();
    void_perf_add(VOID_PERF_FILE_OPEN, void_perf_now_ns() - start, 0);
    free(path);
    void_set_last_error(error);
    return h;
}

WINAPI_EXPORT(K32, CreateFileA, 7) { return create_file_guest(void_astr_utf8(ARG(0))); }
WINAPI_EXPORT(K32, CreateFileW, 7) { return create_file_guest(void_wstr_utf8(ARG(0))); }

static void console_write(file_t *f, const uint8_t *data, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        char c = (char)data[i];
        if (c == '\n' || f->line_len == sizeof f->line - 1) {
            f->line[f->line_len] = 0;
            void_log("[guest-%s] %s", f->std_stream == 3 ? "stderr" : "stdout", f->line);
            f->line_len = 0;
            if (c == '\n') continue;
        }
        if (c != '\r') f->line[f->line_len++] = c;
    }
}

WINAPI_EXPORT(K32, ReadFile, 5)
{
    uint32_t h = ARG(0), buffer = ARG(1), size = ARG(2), read_out = ARG(3), overlapped = ARG(4);
    file_t *f = file_get(h);
    if (read_out) MEM32(read_out) = 0;
    if (!f || f->is_dir) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (f->std_stream) return 1;
    if (size && !void_vm_writable(buffer, size)) { void_set_last_error(998u); return 0; }  /* ERROR_NOACCESS */
    if (f->zip) {
        /* The archive's descriptor and entries live as long as the process. */
        const zm_entry *e = f->zip;
        uint64_t at = overlapped ? (uint64_t)MEM32(overlapped + 8) | ((uint64_t)MEM32(overlapped + 12) << 32) : f->zip_position;
        uint64_t start = void_perf_now_ns(), total = 0;
        int blocking = size >= 16384, failed = 0;
        if (blocking) void_blocking_begin();
        while (total < size) {
            long long r = zm_pread(game_zip, e, (uint8_t *)GPTR(buffer) + total, size - (size_t)total, at + total);
            if (r < 0) { failed = 1; break; }
            if (r == 0) break;
            total += (uint64_t)r;
        }
        int error = errno;
        if (blocking) { void_blocking_end(); f = file_get(h); }
        void_perf_add(VOID_PERF_FILE_READ, void_perf_now_ns() - start, total);
        if (failed) { void_set_last_error(void_errno_to_win32(error)); return 0; }
        if (f && !overlapped) f->zip_position = at + total;
        if (read_out) MEM32(read_out) = (uint32_t)total;
        if (overlapped) { MEM32(overlapped) = 0; MEM32(overlapped + 4) = (uint32_t)total; }
        return 1;
    }
    ssize_t got;
    /* Shared storage answers each read through FUSE: let other threads run. The
       read uses its own descriptor (sharing the file position), so a CloseHandle
       from another thread meanwhile cannot free or reuse what it reads from. */
    int fd = f->fd, blocking = size >= 16384;
    if (blocking) {
        fd = dup(f->fd);
        if (fd < 0) { fd = f->fd; blocking = 0; }
    }
    uint64_t start = void_perf_now_ns();
    if (blocking) void_blocking_begin();
    if (overlapped) {
        off_t offset = (off_t)MEM32(overlapped + 8) | ((off_t)MEM32(overlapped + 12) << 32);
        got = pread(fd, GPTR(buffer), size, offset);
    } else {
        size_t total = 0;
        got = 0;
        while (total < size) {
            ssize_t r = read(fd, (uint8_t *)GPTR(buffer) + total, size - total);
            if (r < 0) { if (errno == EINTR) continue; got = -1; break; }
            if (r == 0) break;
            total += (size_t)r;
        }
        if (got >= 0) got = (ssize_t)total;
    }
    int e = errno;
    if (blocking) {
        void_blocking_end();
        close(fd);
        f = file_get(h);              /* closed meanwhile: the read itself still happened */
    }
    if (f && file_restore_kept_times(f) && got >= 0) { got = -1; e = errno; }
    void_perf_add(VOID_PERF_FILE_READ, void_perf_now_ns() - start, got > 0 ? (uint64_t)got : 0);
    if (got < 0) { void_set_last_error(void_errno_to_win32(e)); return 0; }
    if (read_out) MEM32(read_out) = (uint32_t)got;
    if (overlapped) { MEM32(overlapped) = 0; MEM32(overlapped + 4) = (uint32_t)got; }
    return 1;
}

WINAPI_EXPORT(K32, WriteFile, 5)
{
    uint32_t h = ARG(0), buffer = ARG(1), size = ARG(2), written_out = ARG(3), overlapped = ARG(4);
    file_t *f = file_get(h);
    if (written_out) MEM32(written_out) = 0;
    if (!f || f->is_dir) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (f->std_stream) {
        console_write(f, (const uint8_t *)GPTR(buffer), size);
        if (written_out) MEM32(written_out) = size;
        return 1;
    }
    if (f->zip) { void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
    ssize_t put;
    if (overlapped) {
        off_t offset = (off_t)MEM32(overlapped + 8) | ((off_t)MEM32(overlapped + 12) << 32);
        put = pwrite(f->fd, GPTR(buffer), size, offset);
    } else {
        put = write(f->fd, GPTR(buffer), size);
    }
    int e = errno;
    if (file_restore_kept_times(f) && put >= 0) { put = -1; e = errno; }
    if (put < 0) { void_set_last_error(void_errno_to_win32(e)); return 0; }
    if (written_out) MEM32(written_out) = (uint32_t)put;
    return 1;
}

WINAPI_EXPORT(K32, SetFilePointer, 4)
{
    file_t *f = file_get(ARG(0));
    if (!f) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0xFFFFFFFFu; }
    int64_t distance = ARG(2) ? (int64_t)(((uint64_t)MEM32(ARG(2)) << 32) | ARG(1)) : (int64_t)(int32_t)ARG(1);
    int whence = ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END;
    if (f->std_stream) return 0;
    off_t pos = f->zip ? zip_seek(f, distance, whence) : lseek(f->fd, (off_t)distance, whence);
    if (pos < 0) { void_set_last_error(131u); return 0xFFFFFFFFu; }   /* ERROR_NEGATIVE_SEEK */
    if (ARG(2)) MEM32(ARG(2)) = (uint32_t)((uint64_t)pos >> 32);
    void_set_last_error(0);
    return (uint32_t)pos;
}

WINAPI_EXPORT(K32, SetFilePointerEx, 5)
{
    file_t *f = file_get(ARG(0));
    if (!f) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    int64_t distance = (int64_t)(((uint64_t)ARG(2) << 32) | ARG(1));
    int whence = ARG(4) == 0 ? SEEK_SET : ARG(4) == 1 ? SEEK_CUR : SEEK_END;
    off_t pos = f->zip ? zip_seek(f, distance, whence) : lseek(f->fd, (off_t)distance, whence);
    if (pos < 0) { void_set_last_error(131u); return 0; }
    if (ARG(3)) { MEM32(ARG(3)) = (uint32_t)pos; MEM32(ARG(3) + 4) = (uint32_t)((uint64_t)pos >> 32); }
    return 1;
}

/* A handle's metadata: fstat, or the archive's for a stored file of the game. */
static int file_stat(const file_t *f, struct stat *st)
{
    if (!f->zip) return fstat(f->fd, st);
    zip_stat(f->zip, st);
    return 0;
}

WINAPI_EXPORT(K32, GetFileSize, 2)
{
    file_t *f = file_get(ARG(0));
    struct stat st;
    if (!f || file_stat(f, &st)) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0xFFFFFFFFu; }
    if (ARG(1)) MEM32(ARG(1)) = (uint32_t)((uint64_t)st.st_size >> 32);
    void_set_last_error(0);
    return (uint32_t)st.st_size;
}

WINAPI_EXPORT(K32, GetFileSizeEx, 2)
{
    file_t *f = file_get(ARG(0));
    struct stat st;
    if (!f || file_stat(f, &st)) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    MEM32(ARG(1)) = (uint32_t)st.st_size;
    MEM32(ARG(1) + 4) = (uint32_t)((uint64_t)st.st_size >> 32);
    return 1;
}

WINAPI_EXPORT(K32, GetFileType, 1)
{
    file_t *f = file_get(ARG(0));
    if (!f) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    return f->std_stream ? 2u : 1u;    /* FILE_TYPE_CHAR / FILE_TYPE_DISK */
}

WINAPI_EXPORT(K32, FlushFileBuffers, 1) { return file_get(ARG(0)) ? 1u : 0u; }

WINAPI_EXPORT(K32, SetEndOfFile, 1)
{
    file_t *f = file_get(ARG(0));
    if (!f) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (f->zip) { void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
    off_t pos = lseek(f->fd, 0, SEEK_CUR);
    if (pos < 0 || ftruncate(f->fd, pos)) { void_set_last_error(void_errno_to_win32(errno)); return 0; }
    if (file_restore_kept_times(f)) { void_set_last_error(void_errno_to_win32(errno)); return 0; }
    return 1;
}

WINAPI_EXPORT(K32, LockFile, 5) { return 1; }
WINAPI_EXPORT(K32, UnlockFile, 5) { return 1; }
WINAPI_EXPORT(K32, LockFileEx, 6) { return 1; }

WINAPI_EXPORT(K32, GetStdHandle, 1)
{
    switch (ARG(0)) {
    case 0xFFFFFFF6u: return std_handles[0];
    case 0xFFFFFFF5u: return std_handles[1];
    case 0xFFFFFFF4u: return std_handles[2];
    default: void_set_last_error(ERROR_INVALID_HANDLE_); return WIN_INVALID_HANDLE;
    }
}

WINAPI_EXPORT(K32, SetStdHandle, 2)
{
    switch (ARG(0)) {
    case 0xFFFFFFF6u: std_handles[0] = ARG(1); return 1;
    case 0xFFFFFFF5u: std_handles[1] = ARG(1); return 1;
    case 0xFFFFFFF4u: std_handles[2] = ARG(1); return 1;
    default: return 0;
    }
}

static uint64_t unix_to_filetime(time_t t, long ns)
{
    return (uint64_t)t * 10000000ull + (uint64_t)ns / 100u + 116444736000000000ull;
}

/* The first 36 bytes are shared by GET_FILEEX_INFO_STANDARD and find data. */
static void fill_file_metadata(const struct stat *st, uint32_t out)
{
    /* As GetFileAttributes reports them: ARCHIVE, READONLY without write bits. */
    MEM32(out) = S_ISDIR(st->st_mode) ? 0x10u : (st->st_mode & 0222) ? 0x20u : 0x21u;
    MEM64(out + 4) = unix_to_filetime(st->st_ctim.tv_sec, st->st_ctim.tv_nsec);
    MEM64(out + 12) = unix_to_filetime(st->st_atim.tv_sec, st->st_atim.tv_nsec);
    MEM64(out + 20) = unix_to_filetime(st->st_mtim.tv_sec, st->st_mtim.tv_nsec);
    MEM32(out + 28) = S_ISDIR(st->st_mode) ? 0 : (uint32_t)((uint64_t)st->st_size >> 32);
    MEM32(out + 32) = S_ISDIR(st->st_mode) ? 0 : (uint32_t)st->st_size;
}

/* The host stat of a guest path, with the machine released; 0 on success,
 * else the Win32 error. */
static uint32_t stat_guest_path(const char *path, struct stat *st)
{
    if (!path) return ERROR_PATH_NOT_FOUND_;
    void_blocking_begin();
    int parent_ok = 0, leaf = -1;
    char *host = to_host_ex(path, RESOLVE_OVERLAY, &parent_ok, &leaf, NULL);
    uint32_t error = 0;
    if (!host) error = ERROR_PATH_NOT_FOUND_;
    else if (!parent_ok) error = ERROR_PATH_NOT_FOUND_;
    else if (cached_stat(host, st)) error = errno == ENOENT ? ERROR_FILE_NOT_FOUND_ : void_errno_to_win32(errno);
    if (error == ERROR_PATH_NOT_FOUND_ || error == ERROR_FILE_NOT_FOUND_) {
        const zm_entry *archived = NULL;
        int kind = zip_lookup(path, &archived);
        if (kind) { zip_stat(kind == 1 ? archived : NULL, st); error = 0; }
    }
    free(host);
    void_blocking_end();
    return error;
}

static uint32_t attributes_of(const char *path)
{
    struct stat st;
    uint32_t error = stat_guest_path(path, &st);
    if (error) {
        void_set_last_error(error);
        VLOG("[void] GetFileAttributes(%s): missing", path ? path : "(null)");
        return 0xFFFFFFFFu;
    }
    if (S_ISDIR(st.st_mode)) return 0x10u;
    return (st.st_mode & 0222) ? 0x20u : 0x21u;   /* FILE_ATTRIBUTE_ARCHIVE (| READONLY) */
}

WINAPI_EXPORT(K32, GetFileAttributesA, 1)
{
    char *path = void_astr_utf8(ARG(0));
    uint32_t r = attributes_of(path);
    free(path);
    return r;
}

WINAPI_EXPORT(K32, GetFileAttributesW, 1)
{
    char *path = void_wstr_utf8(ARG(0));
    uint32_t r = attributes_of(path);
    free(path);
    return r;
}

static uint32_t attributes_ex(int wide)
{
    if (ARG(1) != 0 || !void_vm_writable(ARG(2), 36)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    char *path = wide ? void_wstr_utf8(ARG(0)) : void_astr_utf8(ARG(0));
    struct stat st;
    uint32_t error = stat_guest_path(path, &st);
    if (!error) fill_file_metadata(&st, ARG(2));
    else void_set_last_error(error);
    free(path);
    return !error;
}
WINAPI_EXPORT(K32, GetFileAttributesExA, 3) { return attributes_ex(0); }
WINAPI_EXPORT(K32, GetFileAttributesExW, 3) { return attributes_ex(1); }

WINAPI_EXPORT(K32, GetFileTime, 4)
{
    file_t *file = file_get(ARG(0));
    struct stat st;
    if (!file || file_stat(file, &st)) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    for (uint32_t i = 1; i < 4; ++i) {
        if (ARG(i) && !void_vm_writable(ARG(i), 8)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    }
    if (ARG(1)) MEM64(ARG(1)) = unix_to_filetime(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    if (ARG(2)) MEM64(ARG(2)) = unix_to_filetime(st.st_atim.tv_sec, st.st_atim.tv_nsec);
    if (ARG(3)) MEM64(ARG(3)) = unix_to_filetime(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    return 1;
}

WINAPI_EXPORT(K32, GetFileInformationByHandle, 2)
{
    file_t *file = file_get(ARG(0));
    uint32_t out = ARG(1);
    struct stat st;
    if (!file || file_stat(file, &st)) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (!void_vm_writable(out, 52)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    MEM32(out) = S_ISDIR(st.st_mode) ? 0x10u : 0x20u;
    MEM64(out + 4) = unix_to_filetime(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    MEM64(out + 12) = unix_to_filetime(st.st_atim.tv_sec, st.st_atim.tv_nsec);
    MEM64(out + 20) = unix_to_filetime(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    MEM32(out + 28) = (uint32_t)st.st_dev;
    MEM32(out + 32) = S_ISDIR(st.st_mode) ? 0 : (uint32_t)((uint64_t)st.st_size >> 32);
    MEM32(out + 36) = S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size;
    MEM32(out + 40) = (uint32_t)st.st_nlink;
    MEM32(out + 44) = (uint32_t)((uint64_t)st.st_ino >> 32);
    MEM32(out + 48) = (uint32_t)st.st_ino;
    return 1;
}

static uint32_t delete_file(const char *path)
{
    char *host = to_host(path, NULL, NULL);
    int ok = host && !unlink(host);
    if (!ok) void_set_last_error(host ? void_errno_to_win32(errno) : ERROR_PATH_NOT_FOUND_);
    if (host) listing_forget_parent(host, 0);
    free(host);
    return ok;
}

WINAPI_EXPORT(K32, DeleteFileA, 1) { char *p = void_astr_utf8(ARG(0)); uint32_t r = delete_file(p); free(p); return r; }
WINAPI_EXPORT(K32, DeleteFileW, 1) { char *p = void_wstr_utf8(ARG(0)); uint32_t r = delete_file(p); free(p); return r; }

/* The random map generator removes its working folder after saving a map. */
static uint32_t remove_directory(const char *path)
{
    char *host = path ? to_host(path, NULL, NULL) : NULL;
    int ok = host && !rmdir(host);
    if (!ok) void_set_last_error(host ? void_errno_to_win32(errno) : ERROR_PATH_NOT_FOUND_);
    if (host) listing_forget_parent(host, 1);
    VLOG("[void] RemoveDirectory(%s) = %d", path ? path : "(null)", ok);
    free(host);
    return ok;
}

WINAPI_EXPORT(K32, RemoveDirectoryA, 1) { char *p = void_astr_utf8(ARG(0)); uint32_t r = remove_directory(p); free(p); return r; }
WINAPI_EXPORT(K32, RemoveDirectoryW, 1) { char *p = void_wstr_utf8(ARG(0)); uint32_t r = remove_directory(p); free(p); return r; }

/* Only READONLY has a representation here (the owner write bit); other
 * attributes are accepted for an existing file, as on FAT-like volumes. */
static uint32_t set_file_attributes(const char *path, uint32_t attributes)
{
    char *host = path ? to_host(path, NULL, NULL) : NULL;
    struct stat st;
    if (!host || stat(host, &st)) {
        void_set_last_error(host ? void_errno_to_win32(errno) : ERROR_PATH_NOT_FOUND_);
        free(host);
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        mode_t mode = (attributes & 1u) ? (st.st_mode & ~(mode_t)0222) : (st.st_mode | 0200);
        /* Shared storage may refuse chmod; the attribute is advisory there. */
        if ((mode & 07777) != (st.st_mode & 07777) && chmod(host, mode & 07777))
            VLOG("[void] SetFileAttributes(%s): chmod: %s", path, strerror(errno));
    }
    listing_forget_parent(host, 0);
    free(host);
    return 1;
}

WINAPI_EXPORT(K32, SetFileAttributesA, 2) { char *p = void_astr_utf8(ARG(0)); uint32_t r = set_file_attributes(p, ARG(1)); free(p); return r; }
WINAPI_EXPORT(K32, SetFileAttributesW, 2) { char *p = void_wstr_utf8(ARG(0)); uint32_t r = set_file_attributes(p, ARG(1)); free(p); return r; }

/* CopyFile uses the same virtual drive/mount resolution as CreateFile. Never
 * pass a guest path directly to POSIX, even when it resembles a host path. */
static uint32_t copy_file(const char *from, const char *to, int fail_if_exists)
{
    int source_parent = 0, dest_parent = 0, in = -1, out = -1;
    uint32_t error = 0;
    char *a = to_host(from, &source_parent, NULL);
    char *b = to_host(to, &dest_parent, NULL);
    struct stat source, dest;
    const zm_entry *archived = NULL;
    uint64_t copied = 0;
    if (!a || !b) { error = ERROR_PATH_NOT_FOUND_; goto done; }
    if (!dest_parent && game_zip) dest_parent = zip_materialize_parent(to, b);
    do { in = open(a, O_RDONLY | O_NONBLOCK | O_CLOEXEC); } while (in < 0 && errno == EINTR);
    if (in < 0 && errno == ENOENT && zip_lookup(from, &archived) == 1) {
        zip_stat(archived, &source);
    } else if (in < 0) {
        error = errno == ENOENT && !source_parent ? ERROR_PATH_NOT_FOUND_ : void_errno_to_win32(errno);
        goto done;
    } else {
        if (fstat(in, &source)) { error = void_errno_to_win32(errno); goto done; }
        if (!S_ISREG(source.st_mode)) { error = ERROR_ACCESS_DENIED_; goto done; }
    }
    /* O_EXCL makes fail-if-exists atomic. Without it, defer truncation until
     * identity and read-only checks have accepted the opened destination. */
    do { out = open(b, O_WRONLY | O_CREAT | O_CLOEXEC | (fail_if_exists ? O_EXCL : 0), 0664); }
    while (out < 0 && errno == EINTR);
    if (out < 0) {
        error = errno == ENOENT && !dest_parent ? ERROR_PATH_NOT_FOUND_ : void_errno_to_win32(errno);
        goto done;
    }
    if (fstat(out, &dest)) { error = void_errno_to_win32(errno); goto done; }
    if (!S_ISREG(dest.st_mode) || !(dest.st_mode & 0222)) { error = ERROR_ACCESS_DENIED_; goto done; }
    if (source.st_dev == dest.st_dev && source.st_ino == dest.st_ino) {
        error = 32u;                   /* ERROR_SHARING_VIOLATION (also hard links) */
        goto done;
    }
    int result;
    do { result = ftruncate(out, 0); } while (result < 0 && errno == EINTR);
    if (result) { error = void_errno_to_win32(errno); goto done; }
    uint8_t buffer[16384];
    for (;;) {
        ssize_t got;
        if (archived) got = (ssize_t)zm_pread(game_zip, archived, buffer, sizeof buffer, copied);
        else do { got = read(in, buffer, sizeof buffer); } while (got < 0 && errno == EINTR);
        if (got < 0) { error = void_errno_to_win32(errno); goto done; }
        if (!got) break;
        copied += (uint64_t)got;
        ssize_t offset = 0;
        while (offset < got) {
            ssize_t put = write(out, buffer + offset, (size_t)(got - offset));
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) { error = put ? void_errno_to_win32(errno) : 29u; goto done; } /* ERROR_WRITE_FAULT */
            offset += put;
        }
    }
    /* POSIX permissions represent the supported read-only attribute. Preserve
     * timestamps too; Windows security descriptors/alternate streams have no
     * representation in this host's file model. */
    if ((source.st_mode & 0777) != (dest.st_mode & 0777) && fchmod(out, source.st_mode & 0777)) {
        error = void_errno_to_win32(errno); goto done;
    }
    struct timespec times[2] = { source.st_atim, source.st_mtim };
    if (futimens(out, times)) { error = void_errno_to_win32(errno); goto done; }
done:
    /* Linux/Android close releases the descriptor even on EINTR: do not retry. */
    if (out >= 0 && close(out) && !error) error = void_errno_to_win32(errno);
    if (in >= 0) close(in);
    if (b) listing_forget_parent(b, 0);
    VLOG("[void] CopyFile(%s -> %s, fail_if_exists=%d): %s (%u)",
         from ? from : "(null)", to ? to : "(null)", fail_if_exists, error ? "failed" : "copied", error);
    free(a); free(b);
    if (error) void_set_last_error(error);
    return !error;
}

/* Validate before the shared converters read guest memory. This host supports
 * MAX_PATH paths; longer names fail rather than truncating into another file. */
static int copy_path_valid(uint32_t address, int wide)
{
    if (!address) { void_set_last_error(ERROR_PATH_NOT_FOUND_); return 0; }
    uint32_t unit = wide ? 2u : 1u;
    for (uint32_t i = 0; i < WIN_MAX_PATH; ++i) {
        uint64_t at = (uint64_t)address + i * unit;
        if (at + unit > UINT64_C(0x100000000) || !void_vm_readable((uint32_t)at, unit)) {
            void_set_last_error(998u); return 0; /* ERROR_NOACCESS */
        }
        if (!(wide ? MEM16((uint32_t)at) : MEM8((uint32_t)at))) {
            if (!i) { void_set_last_error(ERROR_PATH_NOT_FOUND_); return 0; }
            return 1;
        }
    }
    void_set_last_error(206u); return 0; /* ERROR_FILENAME_EXCED_RANGE */
}

static uint32_t copy_file_guest(int wide)
{
    if (!copy_path_valid(ARG(0), wide) || !copy_path_valid(ARG(1), wide)) return 0;
    char *a = wide ? void_wstr_utf8(ARG(0)) : void_astr_utf8(ARG(0));
    char *b = wide ? void_wstr_utf8(ARG(1)) : void_astr_utf8(ARG(1));
    uint32_t result = 0;
    if (!a || !b) void_set_last_error(ERROR_NOT_ENOUGH_MEMORY_);
    else result = copy_file(a, b, ARG(2) != 0);
    free(a); free(b);
    return result;
}

WINAPI_EXPORT(K32, CopyFileA, 3) { return copy_file_guest(0); }
WINAPI_EXPORT(K32, CopyFileW, 3) { return copy_file_guest(1); }

static uint32_t move_file(const char *from, const char *to)
{
    char *a = to_host(from, NULL, NULL), *b = to_host(to, NULL, NULL);
    struct stat st;
    int ok = 0;
    if (a && b) {
        if (game_zip) zip_materialize_parent(to, b);
        if (!stat(b, &st)) void_set_last_error(ERROR_ALREADY_EXISTS_);
        else if (rename(a, b)) void_set_last_error(void_errno_to_win32(errno));
        else ok = 1;
        listing_forget_parent(a, 1);
        listing_forget_parent(b, 1);
    }
    free(a); free(b);
    return ok;
}

WINAPI_EXPORT(K32, MoveFileA, 2)
{
    char *a = void_astr_utf8(ARG(0)), *b = void_astr_utf8(ARG(1));
    uint32_t r = move_file(a, b);
    free(a); free(b);
    return r;
}

WINAPI_EXPORT(K32, MoveFileW, 2)
{
    char *a = void_wstr_utf8(ARG(0)), *b = void_wstr_utf8(ARG(1));
    uint32_t r = move_file(a, b);
    free(a); free(b);
    return r;
}

/* MoveFileEx. A replacing move is one rename(), so a reader sees the old or the
 * new file and never a missing one, as programs that save to a temporary name
 * and move it into place expect. MOVEFILE_WRITE_THROUGH needs nothing more. */
static uint32_t move_file_ex(const char *from, const char *to, uint32_t flags)
{
    enum { REPLACE_EXISTING = 1, DELAY_UNTIL_REBOOT = 4 };
    int source_parent = 0, dest_parent = 0;
    char *a = from ? to_host(from, &source_parent, NULL) : NULL;
    char *b = to ? to_host(to, &dest_parent, NULL) : NULL;
    struct stat source, dest;
    uint32_t error = 0;
    if (flags & DELAY_UNTIL_REBOOT) { error = ERROR_ACCESS_DENIED_; goto done; } /* an administrator's call */
    if (!a || !b) { error = ERROR_PATH_NOT_FOUND_; goto done; }
    if (stat(a, &source)) {
        if (errno != ENOENT) error = void_errno_to_win32(errno);
        else if (game_zip && zip_lookup(from, NULL)) error = ERROR_ACCESS_DENIED_; /* the archive is read-only */
        else error = source_parent ? ERROR_FILE_NOT_FOUND_ : ERROR_PATH_NOT_FOUND_;
        goto done;
    }
    if (S_ISDIR(source.st_mode) && strcmp(a, b) && under(b, a)) { error = ERROR_INVALID_PARAMETER_; goto done; } /* into itself */
    int stored = game_zip ? zip_lookup(to, NULL) : 0;
    if (!dest_parent && game_zip) dest_parent = zip_materialize_parent(to, b);
    if (!stat(b, &dest)) {
        if (source.st_dev == dest.st_dev && source.st_ino == dest.st_ino) goto done; /* onto itself: succeeds */
        if (!(flags & REPLACE_EXISTING)) { error = ERROR_ALREADY_EXISTS_; goto done; }
        if (S_ISDIR(dest.st_mode) || !(dest.st_mode & 0222)) { error = ERROR_ACCESS_DENIED_; goto done; }
        if (S_ISDIR(source.st_mode) && unlink(b)) { error = void_errno_to_win32(errno); goto done; } /* rename() refuses this pair */
    } else if (stored && !(flags & REPLACE_EXISTING)) { error = ERROR_ALREADY_EXISTS_; goto done;
    } else if (stored == 2) { error = ERROR_ACCESS_DENIED_; goto done; } /* a folder only the archive has */
    if (rename(a, b)) error = errno == ENOENT && !dest_parent ? ERROR_PATH_NOT_FOUND_ : void_errno_to_win32(errno);
    listing_forget_parent(a, 1);
    listing_forget_parent(b, 1);
done:
    VLOG("[void] MoveFileEx(%s -> %s, flags=%X): %s (%u)", from ? from : "(null)", to ? to : "(null)", flags,
         error ? "failed" : "moved", error);
    free(a); free(b);
    if (error) void_set_last_error(error);
    return !error;
}

WINAPI_EXPORT(K32, MoveFileExA, 3)
{
    char *a = void_astr_utf8(ARG(0)), *b = void_astr_utf8(ARG(1));
    uint32_t r = move_file_ex(a, b, ARG(2));
    free(a); free(b);
    return r;
}

WINAPI_EXPORT(K32, MoveFileExW, 3)
{
    char *a = void_wstr_utf8(ARG(0)), *b = void_wstr_utf8(ARG(1));
    uint32_t r = move_file_ex(a, b, ARG(2));
    free(a); free(b);
    return r;
}

static uint32_t create_directory(const char *path)
{
    char *host = path ? to_host(path, NULL, NULL) : NULL;
    uint32_t ok = 0;
    if (host) {
        if (game_zip && zip_lookup(path, NULL)) {
            void_set_last_error(ERROR_ALREADY_EXISTS_);
            free(host);
            return 0;
        }
        if (game_zip) zip_materialize_parent(path, host);
        if (!mkdir(host, 0775)) ok = 1;
        else void_set_last_error(errno == EEXIST ? ERROR_ALREADY_EXISTS_ :
            errno == ENOENT ? ERROR_PATH_NOT_FOUND_ : void_errno_to_win32(errno));
        listing_forget_parent(host, 0);
    } else {
        void_set_last_error(ERROR_PATH_NOT_FOUND_);
    }
    VLOG("[void] CreateDirectory(%s) = %u", path ? path : "(null)", ok);
    free(host);
    return ok;
}

WINAPI_EXPORT(K32, CreateDirectoryW, 2) { char *p = void_wstr_utf8(ARG(0)); uint32_t r = create_directory(p); free(p); return r; }
WINAPI_EXPORT(K32, CreateDirectoryA, 2) { char *p = void_astr_utf8(ARG(0)); uint32_t r = create_directory(p); free(p); return r; }

/* GetFullPathName: the normalized absolute Windows path. */
static uint32_t full_path(const char *in, uint32_t buffer, uint32_t capacity, uint32_t file_part, int wide)
{
    char norm[1024];
    if (!in || !normalize(in, norm, sizeof norm)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    /* Keep a trailing separator the caller supplied. */
    size_t in_len = strlen(in);
    if (in_len && (in[in_len - 1] == '\\' || in[in_len - 1] == '/') && strlen(norm) > 3) strcat(norm, "\\");
    uint32_t written = wide ? void_utf8_to_gw(norm, buffer, capacity) : void_utf8_to_ga(norm, buffer, capacity);
    uint32_t units = 0;
    if (wide) { if (written + 1 > capacity) return written; units = written; }
    else { if (written + 1 > capacity) return written; units = written; }
    if (file_part) {
        uint32_t last = 0;
        for (uint32_t i = 0; i < units; ++i) {
            uint32_t c = wide ? MEM16(buffer + 2 * i) : MEM8(buffer + i);
            if (c == '\\') last = i + 1;
        }
        MEM32(file_part) = last < units ? buffer + (wide ? 2 * last : last) : 0;
    }
    return units;
}

WINAPI_EXPORT(K32, GetFullPathNameA, 4)
{
    char *p = void_astr_utf8(ARG(0));
    uint32_t r = full_path(p, ARG(2), ARG(1), ARG(3), 0);
    free(p);
    return r;
}

WINAPI_EXPORT(K32, GetFullPathNameW, 4)
{
    char *p = void_wstr_utf8(ARG(0));
    uint32_t r = full_path(p, ARG(2), ARG(1), ARG(3), 1);
    free(p);
    return r;
}

static const char temp_dir[] = "C:\\Users\\Player\\AppData\\Local\\Temp\\";

WINAPI_EXPORT(K32, GetTempPathA, 2)
{
    uint32_t n = void_utf8_to_ga(temp_dir, ARG(1), ARG(0));
    return n;
}

WINAPI_EXPORT(K32, GetTempPathW, 2)
{
    uint32_t n = void_utf8_to_gw(temp_dir, ARG(1), ARG(0));
    return n;
}

static uint32_t temp_file_name(const char *dir, const char *prefix, uint32_t unique, char *out, size_t cap)
{
    static uint32_t counter;
    uint32_t number = unique ? unique : (uint32_t)(void_tick_ms() + ++counter) & 0xFFFFu;
    for (int attempt = 0; attempt < 65536; ++attempt) {
        if (!number) number = 1;
        snprintf(out, cap, "%s%s%.3s%X.tmp", dir, (dir[0] && dir[strlen(dir) - 1] == '\\') ? "" : "\\", prefix ? prefix : "", number);
        if (unique) return number;
        char *host = to_host(out, NULL, NULL);
        int fd = host ? open(host, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0664) : -1;
        if (fd >= 0) listing_forget_parent(host, 0);
        free(host);
        if (fd >= 0) { close(fd); return number; }
        number = (number + 1) & 0xFFFFu;
    }
    return 0;
}

WINAPI_EXPORT(K32, GetTempFileNameA, 4)
{
    char *dir = void_astr_utf8(ARG(0)), *prefix = void_astr_utf8(ARG(1));
    char name[1024];
    uint32_t r = temp_file_name(dir ? dir : "", prefix, ARG(2), name, sizeof name);
    if (r) void_utf8_to_ga(name, ARG(3), WIN_MAX_PATH);
    free(dir); free(prefix);
    return r;
}

WINAPI_EXPORT(K32, GetTempFileNameW, 4)
{
    char *dir = void_wstr_utf8(ARG(0)), *prefix = void_wstr_utf8(ARG(1));
    char name[1024];
    uint32_t r = temp_file_name(dir ? dir : "", prefix, ARG(2), name, sizeof name);
    if (r) void_utf8_to_gw(name, ARG(3), WIN_MAX_PATH);
    free(dir); free(prefix);
    return r;
}

/* ----------------------------------------------------------- drive space */
static char *volume_path(const char *path)
{
    if (!path) path = "C:\\";
    if (!*path || (path[1] == ':' && (path[0] | 0x20) != 'c')) {
        void_set_last_error(ERROR_PATH_NOT_FOUND_); return NULL;
    }
    if (path[0] == '\\' && path[1] == '\\') { void_set_last_error(53u); return NULL; } /* ERROR_BAD_NETPATH */
    char *host = to_host(path, NULL, NULL);
    struct stat st;
    if (!host || stat(host, &st)) {
        void_set_last_error(host ? void_errno_to_win32(errno) : ERROR_PATH_NOT_FOUND_);
        free(host); return NULL;
    }
    if (!S_ISDIR(st.st_mode)) { void_set_last_error(267u); free(host); return NULL; } /* ERROR_DIRECTORY */
    return host;
}

static uint32_t drive_type(int wide)
{
    char *path = ARG(0) ? (wide ? void_wstr_utf8(ARG(0)) : void_astr_utf8(ARG(0))) : NULL;
    size_t length = path ? strlen(path) : 0;
    if (path && length > 2 && path[length - 1] != '\\' && path[length - 1] != '/') { free(path); return 1; }
    char *host = volume_path(path);
    uint32_t result = host ? 3 : 1;     /* DRIVE_FIXED / DRIVE_NO_ROOT_DIR */
    free(host); free(path);
    return result;
}
WINAPI_EXPORT(K32, GetDriveTypeA, 1) { return drive_type(0); }
WINAPI_EXPORT(K32, GetDriveTypeW, 1) { return drive_type(1); }
WINAPI_EXPORT(K32, GetLogicalDrives, 0) { return 1u << 2; }

static uint32_t logical_drive_strings(int wide)
{
    if (ARG(0) < 5) return 5;
    if (!void_vm_writable(ARG(1), wide ? 10 : 5)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    if (wide) { void_utf8_to_gw("C:\\", ARG(1), ARG(0)); MEM16(ARG(1) + 8) = 0; }
    else { void_utf8_to_ga("C:\\", ARG(1), ARG(0)); MEM8(ARG(1) + 4) = 0; }
    return 4;
}
WINAPI_EXPORT(K32, GetLogicalDriveStringsA, 2) { return logical_drive_strings(0); }
WINAPI_EXPORT(K32, GetLogicalDriveStringsW, 2) { return logical_drive_strings(1); }

static int volume_space(int wide, struct statvfs *space)
{
    char *path = ARG(0) ? (wide ? void_wstr_utf8(ARG(0)) : void_astr_utf8(ARG(0))) : NULL;
    char *host = volume_path(path);
    int ok = host && !statvfs(host, space);
    if (host && !ok) void_set_last_error(void_errno_to_win32(errno));
    free(host); free(path);
    return ok;
}

static uint32_t disk_free_space(int wide)
{
    for (uint32_t i = 1; i < 5; ++i) {
        if (!void_vm_writable(ARG(i), 4)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    }
    struct statvfs space;
    if (!volume_space(wide, &space)) return 0;
    uint64_t unit = space.f_frsize ? space.f_frsize : space.f_bsize;
    uint64_t total = space.f_blocks, available = space.f_bavail;
    /* A larger virtual cluster keeps the legacy DWORD counts representable. */
    while ((total > UINT32_MAX || available > UINT32_MAX) && unit <= UINT32_MAX / 2u) {
        unit *= 2; total /= 2; available /= 2;
    }
    if (!unit || unit > UINT32_MAX || total > UINT32_MAX || available > UINT32_MAX) {
        void_set_last_error(534u); return 0;        /* ERROR_ARITHMETIC_OVERFLOW */
    }
    uint32_t sector = unit >= 512 && !(unit % 512) ? 512 : (uint32_t)unit;
    MEM32(ARG(1)) = (uint32_t)unit / sector;
    MEM32(ARG(2)) = sector;
    MEM32(ARG(3)) = (uint32_t)available;
    MEM32(ARG(4)) = (uint32_t)total;
    return 1;
}
WINAPI_EXPORT(K32, GetDiskFreeSpaceA, 5) { return disk_free_space(0); }
WINAPI_EXPORT(K32, GetDiskFreeSpaceW, 5) { return disk_free_space(1); }

static uint32_t disk_free_space_ex(int wide)
{
    for (uint32_t i = 1; i < 4; ++i) {
        if (ARG(i) && !void_vm_writable(ARG(i), 8)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    }
    struct statvfs space;
    if (!volume_space(wide, &space)) return 0;
    uint64_t unit = space.f_frsize ? space.f_frsize : space.f_bsize;
    if (!unit || space.f_blocks > UINT64_MAX / unit || space.f_bavail > UINT64_MAX / unit || space.f_bfree > UINT64_MAX / unit) {
        void_set_last_error(534u); return 0;
    }
    if (ARG(1)) MEM64(ARG(1)) = (uint64_t)space.f_bavail * unit;
    if (ARG(2)) MEM64(ARG(2)) = (uint64_t)space.f_blocks * unit;
    if (ARG(3)) MEM64(ARG(3)) = (uint64_t)space.f_bfree * unit;
    return 1;
}
WINAPI_EXPORT(K32, GetDiskFreeSpaceExA, 4) { return disk_free_space_ex(0); }
WINAPI_EXPORT(K32, GetDiskFreeSpaceExW, 4) { return disk_free_space_ex(1); }

/* ------------------------------------------------------------ find files */
/* Matches with their metadata, gathered once (machine released) by FindFirst. */
typedef struct {
    char *name;
    struct stat st;
} found_t;

typedef struct {
    found_t *found;
    int count, next;
} find_t;

static void find_destroy(void_object *o)
{
    find_t *f = (find_t *)o->data;
    for (int i = 0; i < f->count; ++i) free(f->found[i].name);
    free(f->found);
}

static void fill_find_data(const found_t *found, uint32_t out, int wide)
{
    memset(GPTR(out), 0, wide ? 592 : 320);
    fill_file_metadata(&found->st, out);
    if (wide) void_utf8_to_gw(found->name, out + 44, 260);
    else void_utf8_to_ga(found->name, out + 44, 260);
}

static int find_matches(const char *pattern, const char *name)
{
    /* "*.*" matches every name, as on Windows; "x." matches extensionless names. */
    if (!strcmp(pattern, "*") || !strcmp(pattern, "*.*")) return 1;
    if (!fnmatch(pattern, name, FNM_CASEFOLD)) return 1;
    size_t n = strlen(pattern);
    return n && pattern[n - 1] == '.' && !strchr(name, '.');
}

/* Names of one host directory matching the pattern, skipping ones already
 * gathered (the overlay's come first). Below a drive root Windows lists "."
 * and ".." first, as readdir does for uncached directories. */
static void find_gather(find_t *f, const char *dir, const char *pattern, int dots)
{
    char **names = NULL;
    int count = 0;
    if (cacheable(dir)) {
        pthread_mutex_lock(&listing_lock);
        dir_listing *l = listing_get(dir, 1);
        if (l) {
            names = (char **)malloc(sizeof *names * (size_t)(l->count + 3));
            static const char *const dot_names[] = {".", ".."};
            for (int i = 0; i < 2 && dots; ++i)
                if (find_matches(pattern, dot_names[i])) names[count++] = strdup(dot_names[i]);
            for (int i = 0; i < l->count; ++i)
                if (find_matches(pattern, l->entries[i].name)) names[count++] = strdup(l->entries[i].name);
        }
        pthread_mutex_unlock(&listing_lock);
    } else {
        DIR *d = opendir(dir);
        if (d) {
            int capacity = 0;
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!find_matches(pattern, e->d_name)) continue;
                if (!dots && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))) continue;
                if (count == capacity) {
                    capacity = capacity ? capacity * 2 : 32;
                    names = (char **)realloc(names, sizeof *names * (size_t)capacity);
                }
                names[count++] = strdup(e->d_name);
            }
            closedir(d);
        }
    }
    struct stat dot_st = {0};
    int dot_state = 0;                            /* the directory's own stat: 1 ok, -1 failed */
    for (int i = 0; i < count; ++i) {
        int duplicate = 0;
        for (int j = 0; j < f->count && !duplicate; ++j) duplicate = !strcasecmp(f->found[j].name, names[i]);
        char host[4096];
        snprintf(host, sizeof host, "%s/%s", dir, names[i]);
        struct stat st;
        /* "." and ".." are no listing entries: they report the directory itself. */
        if (!strcmp(names[i], ".") || !strcmp(names[i], "..")) {
            if (!duplicate && !dot_state) dot_state = cached_stat(dir, &dot_st) ? -1 : 1;
            if (duplicate || dot_state < 0) { free(names[i]); continue; }
            st = dot_st;
        } else if (duplicate || cached_stat(host, &st)) { free(names[i]); continue; }
        f->found = (found_t *)realloc(f->found, sizeof *f->found * (size_t)(f->count + 1));
        f->found[f->count].name = names[i];
        f->found[f->count++].st = st;
    }
    free(names);
}

/* The children of a directory of the game archive, after the folder's own: the
 * index is sorted by path, so a subdirectory's files follow one another. */
typedef struct {
    find_t *found;
    const char *pattern;
    size_t prefix;
    int before;               /* names gathered from the folder and the overlay */
    char directory[512];      /* the subdirectory last added */
} zip_children;

static int zip_child(const zm_entry *e, void *user)
{
    zip_children *c = (zip_children *)user;
    if ((e->flags & ZM_SIDECAR) || e->length <= c->prefix) return 0;
    const char *name = e->path + c->prefix;
    size_t n = e->length - c->prefix, k = 0;
    while (k < n && name[k] != '/' && name[k] != '\\') ++k;
    int directory = k < n;
    char child[512];
    if (!k || k >= sizeof child) return 0;
    memcpy(child, name, k);
    child[k] = 0;
    if (directory && !strcasecmp(child, c->directory)) return 0;
    if (directory) snprintf(c->directory, sizeof c->directory, "%s", child);
    if (!find_matches(c->pattern, child)) return 0;
    find_t *f = c->found;
    for (int j = 0; j < c->before; ++j) if (!strcasecmp(f->found[j].name, child)) return 0;
    f->found = (found_t *)realloc(f->found, sizeof *f->found * (size_t)(f->count + 1));
    f->found[f->count].name = strdup(child);
    zip_stat(directory ? NULL : e, &f->found[f->count++].st);
    return 0;
}

static void zip_gather(find_t *f, const char *norm_dir, const char *pattern, int dots)
{
    const char *folder = norm_dir + sizeof PORT_GAME_ROOT - 1;
    while (*folder == '\\') ++folder;
    zip_children c = { f, pattern, *folder ? strlen(folder) + 1 : 0, 0, "" };
    static const char *const dot_names[] = {".", ".."};
    for (int i = 0; i < 2 && dots; ++i) {
        int known = 0;
        for (int j = 0; j < f->count && !known; ++j) known = !strcmp(f->found[j].name, dot_names[i]);
        if (known || !find_matches(pattern, dot_names[i])) continue;
        f->found = (found_t *)realloc(f->found, sizeof *f->found * (size_t)(f->count + 1));
        f->found[f->count].name = strdup(dot_names[i]);
        zip_stat(NULL, &f->found[f->count++].st);
    }
    c.before = f->count;
    zm_list(game_zip, folder, zip_child, &c);
}

static uint32_t find_first(int wide, uint32_t pattern_va, uint32_t out)
{
    char *pattern_path = wide ? void_wstr_utf8(pattern_va) : void_astr_utf8(pattern_va);
    if (!pattern_path) { void_set_last_error(ERROR_PATH_NOT_FOUND_); return WIN_INVALID_HANDLE; }
    if (!void_vm_writable(out, wide ? 592 : 320)) { free(pattern_path); void_set_last_error(ERROR_INVALID_PARAMETER_); return WIN_INVALID_HANDLE; }
    size_t input_length = strlen(pattern_path);
    if (!input_length || pattern_path[input_length - 1] == '\\' || pattern_path[input_length - 1] == '/') {
        free(pattern_path); void_set_last_error(ERROR_FILE_NOT_FOUND_); return WIN_INVALID_HANDLE;
    }
    char norm[1024];
    if (!normalize(pattern_path, norm, sizeof norm)) { free(pattern_path); void_set_last_error(ERROR_PATH_NOT_FOUND_); return WIN_INVALID_HANDLE; }
    char *slash = strrchr(norm, '\\');
    char pattern[512];
    snprintf(pattern, sizeof pattern, "%s", slash ? slash + 1 : norm);
    if (slash) *slash = 0;
    if (strlen(norm) == 2) strcat(norm, "\\");
    uint64_t start = void_perf_now_ns();
    void_blocking_begin();
    int parent_ok = 0;
    char *host_dir = to_host(norm, &parent_ok, NULL);
    char *extra_dir = overlay_dir(norm);
    struct stat dir_st;
    int dir_ok = host_dir && parent_ok && !cached_stat(host_dir, &dir_st) && S_ISDIR(dir_st.st_mode);
    find_t gathered = {0};
    int dots = strlen(norm) > 3;                  /* not "c:\\" */
    if (extra_dir) find_gather(&gathered, extra_dir, pattern, dots);
    if (dir_ok) find_gather(&gathered, host_dir, pattern, dots);
    int archived = zip_lookup(norm, NULL) == 2;
    if (archived) zip_gather(&gathered, norm, pattern, dots);
    free(host_dir); free(extra_dir);
    void_blocking_end();
    void_perf_add(VOID_PERF_FIND, void_perf_now_ns() - start, 0);
    if (!dir_ok && !archived && !gathered.count) {
        VLOG("[void] FindFirstFile(%s): no directory", pattern_path);
        free(pattern_path);
        void_set_last_error(ERROR_PATH_NOT_FOUND_);
        return WIN_INVALID_HANDLE;
    }
    VLOG("[void] FindFirstFile(%s): %d matches", pattern_path, gathered.count);
    free(pattern_path);
    if (!gathered.count) {
        void_set_last_error(ERROR_FILE_NOT_FOUND_);
        return WIN_INVALID_HANDLE;
    }
    void_object *o = void_object_new(VOID_OBJ_FIND, sizeof(find_t));
    find_t *f = (find_t *)o->data;
    o->destroy = find_destroy;
    *f = gathered;
    fill_find_data(&f->found[f->next++], out, wide);
    return void_handle_new(o);
}
WINAPI_EXPORT(K32, FindFirstFileA, 2) { return find_first(0, ARG(0), ARG(1)); }
WINAPI_EXPORT(K32, FindFirstFileW, 2) { return find_first(1, ARG(0), ARG(1)); }

/* The extended call inserts the info level before the output buffer: pattern, level, data, search
 * operation, search filter and flags. Both accepted levels use the same WIN32_FIND_DATA layout; the
 * filter is ignored by Windows for supported operations, and the advisory directory search needs no
 * special listing. Values that are negative when read as int mean "default" to Windows. */
static uint32_t find_first_ex(int wide)
{
    uint32_t info = ARG(1), search = ARG(3), flags = ARG(5);
    if ((int32_t)info >= 2 || (flags & ~7u)) {
        void_set_last_error(ERROR_INVALID_PARAMETER_);
        return WIN_INVALID_HANDLE;
    }
    if (search == 2) { void_set_last_error(ERROR_NOT_SUPPORTED_); return WIN_INVALID_HANDLE; }
    if ((int32_t)search >= 3) { void_set_last_error(ERROR_INVALID_PARAMETER_); return WIN_INVALID_HANDLE; }
    return find_first(wide, ARG(0), ARG(2));
}
WINAPI_EXPORT(K32, FindFirstFileExA, 6) { return find_first_ex(0); }
WINAPI_EXPORT(K32, FindFirstFileExW, 6) { return find_first_ex(1); }

static uint32_t find_next(int wide)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_FIND);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    if (!void_vm_writable(ARG(1), wide ? 592 : 320)) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    find_t *f = (find_t *)o->data;
    if (f->next < f->count) {
        fill_find_data(&f->found[f->next++], ARG(1), wide);
        return 1;
    }
    void_set_last_error(ERROR_NO_MORE_FILES_);
    return 0;
}
WINAPI_EXPORT(K32, FindNextFileA, 2) { return find_next(0); }
WINAPI_EXPORT(K32, FindNextFileW, 2) { return find_next(1); }

WINAPI_EXPORT(K32, FindClose, 1)
{
    if (!void_handle_get(ARG(0), VOID_OBJ_FIND)) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    void_handle_close(ARG(0));
    return 1;
}

/* ------------------------------------------------------------- mappings */
typedef struct {
    int fd; uint64_t size; uint32_t protect;
    int archive;
    uint64_t identity, cached_offset;
    uint32_t cached_size;
    uint8_t *cached;
    const zm_entry *zip;      /* a stored file of the game archive (fd -1) */
} mapping_t;
static uint64_t mapping_identity;
#define ARCHIVE_READ_AHEAD 65536u

static void mapping_destroy(void_object *o)
{
    mapping_t *m = (mapping_t *)o->data;
    if (m->fd >= 0) close(m->fd);
    free(m->cached);
}

WINAPI_EXPORT(K32, CreateFileMappingA, 6)
{
    uint32_t file = ARG(0), protect = ARG(2);
    uint64_t size = ((uint64_t)ARG(3) << 32) | ARG(4);
    int fd, archive = 0;
    if (file == WIN_INVALID_HANDLE) {
        char path[1100];
        snprintf(path, sizeof path, "%s/Temp/.mapping-XXXXXX", data_root);
        fd = mkstemp(path);
        if (fd < 0 || !size) { if (fd >= 0) close(fd); void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
        unlink(path);
        if (ftruncate(fd, (off_t)size)) { close(fd); void_set_last_error(ERROR_NOT_ENOUGH_MEMORY_); return 0; }
    } else if (file_get(file) && file_get(file)->zip) {
        file_t *f = file_get(file);
        if ((protect & 0xFFu) == 0x04u || (protect & 0xFFu) == 0x40u) { void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
        void_object *o = void_object_new(VOID_OBJ_MAPPING, sizeof(mapping_t));
        mapping_t *m = (mapping_t *)o->data;
        m->fd = -1;
        m->zip = f->zip;
        m->size = size && size < f->zip->size ? size : f->zip->size;
        m->protect = protect;
        m->identity = ++mapping_identity;
        o->destroy = mapping_destroy;
        void_set_last_error(0);
        return void_handle_new(o);
    } else {
        file_t *f = file_get(file);
        if (!f) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
        archive = archive_path(f->host_path);
        if (archive && (protect & 0xFFu) != 0x02u) archive_changed(f->host_path);
        fd = dup(f->fd);
        struct stat st;
        fstat(fd, &st);
        if (!size) size = (uint64_t)st.st_size;
        else if (size > (uint64_t)st.st_size && (protect & 0xFFu) == 0x04u) {
            if (ftruncate(fd, (off_t)size)) { close(fd); void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
        }
    }
    void_object *o = void_object_new(VOID_OBJ_MAPPING, sizeof(mapping_t));
    mapping_t *m = (mapping_t *)o->data;
    m->fd = fd;
    m->size = size;
    m->protect = protect;
    m->archive = archive;
    m->identity = ++mapping_identity;
    o->destroy = mapping_destroy;
    void_set_last_error(0);
    return void_handle_new(o);
}

WINAPI_EXPORT(K32, OpenFileMappingA, 3)
{
    void_set_last_error(ERROR_FILE_NOT_FOUND_);
    return 0;
}

WINAPI_EXPORT(K32, MapViewOfFile, 5)
{
    void_object *o = void_handle_get(ARG(0), VOID_OBJ_MAPPING);
    if (!o) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    mapping_t *m = (mapping_t *)o->data;
    uint32_t access = ARG(1);
    uint64_t offset = ((uint64_t)ARG(2) << 32) | ARG(3);
    uint64_t size = ARG(4) ? ARG(4) : m->size - offset;
    if (offset > m->size || size > 0x7FFF0000u || !size) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
    int writable = (access & 2u) != 0 || (access & 1u) != 0;
    /* FILE_MAP_ALL_ACCESS (0xF001F) includes the COPY bit as well as WRITE.
     * Windows defines it as FILE_MAP_WRITE, so WRITE takes precedence: treating
     * every bit-0 request as private silently loses a mapped save payload. */
    int shared = !(access & 1u) || (access & 2u);
    if (m->zip) {
        /* A copy of the window: archive entries are not page aligned. FILE_MAP_COPY keeps it writable. */
        if (writable && shared) { void_set_last_error(ERROR_ACCESS_DENIED_); return 0; }
        const zm_entry *e = m->zip;
        uint32_t va = void_vm_alloc(0, (uint32_t)size, 0x3000u, 0x04u);
        if (!va) { void_set_last_error(ERROR_NOT_ENOUGH_MEMORY_); return 0; }
        void_blocking_begin();
        uint64_t done = 0;
        while (done < size) {
            long long got = zm_pread(game_zip, e, (uint8_t *)GPTR(va) + done, (size_t)(size - done), offset + done);
            if (got <= 0) break;            /* past the end: zero-filled, as a mapping */
            done += (uint64_t)got;
        }
        void_blocking_end();
        uint32_t old = 0;
        if (!writable) void_vm_protect(va, (uint32_t)size, 0x02u, &old);
        return va;
    }
    if (m->archive && writable && shared)
        __atomic_store_n(&archive_cache_disabled, 1, __ATOMIC_RELEASE);
    uint64_t start = void_perf_now_ns();
    uint32_t va = 0;
    int read_fd = -1;
    /* A read-only window of a read-only mapping (the .pak archives) is read
     * in one call: on shared storage each page fault of a file mapping is a
     * separate FUSE round trip taken with the guest machine held. */
    if (!writable && (m->protect & 0xFFu) == 0x02u && size <= (16u << 20)) {
        int cached = m->archive && size <= ARCHIVE_READ_AHEAD &&
            !__atomic_load_n(&archive_cache_disabled, __ATOMIC_ACQUIRE);
        if (cached && m->cached && offset >= m->cached_offset &&
            offset - m->cached_offset <= m->cached_size && size <= m->cached_size - (offset - m->cached_offset)) {
            va = void_vm_alloc(0, (uint32_t)size, 0x3000u, 0x04u);
            if (va) memcpy(GPTR(va), m->cached + (offset - m->cached_offset), (size_t)size);
        }
        if (!va) {
            /* Its own descriptor: the mapping may be closed by another thread meanwhile. */
            read_fd = dup(m->fd);
            va = read_fd >= 0 ? void_vm_alloc(0, (uint32_t)size, 0x3000u, 0x04u) : 0;
            if (va) {
                uint64_t identity = m->identity;
                uint32_t handle = ARG(0);
                uint64_t read_size = cached ? (m->size - offset < ARCHIVE_READ_AHEAD ? m->size - offset : ARCHIVE_READ_AHEAD) : size;
                if (read_size < size) read_size = size;
                uint8_t *block = cached ? malloc((size_t)read_size) : NULL;
                if (!block) read_size = size;
                uint8_t *target = block ? block : GPTR(va);
                void_blocking_begin();
                uint64_t done = 0;
                int failed = 0;
                while (done < read_size) {
                    ssize_t got = pread(read_fd, target + done, (size_t)(read_size - done), (off_t)(offset + done));
                    if (got < 0 && errno == EINTR) continue;
                    if (got < 0) { failed = 1; break; }
                    if (got == 0) break;          /* past the end: zero-filled, as a mapping */
                    done += (uint64_t)got;
                }
                void_blocking_end();
                if (block && !failed) {
                    memset(block + done, 0, (size_t)(read_size - done));
                    memcpy(GPTR(va), block, (size_t)size);
                    /* The original handle can have been closed and reused during I/O. */
                    void_object *current = void_handle_get(handle, VOID_OBJ_MAPPING);
                    mapping_t *live = current ? current->data : NULL;
                    if (live && live->identity == identity && !__atomic_load_n(&archive_cache_disabled, __ATOMIC_ACQUIRE)) {
                        free(live->cached); live->cached = block; block = NULL;
                        live->cached_offset = offset; live->cached_size = (uint32_t)read_size;
                    }
                }
                free(block);
                if (failed) {
                    /* A read error is not data: let the real mapping report it. */
                    void_vm_free(va, 0, 0x8000u);
                    va = 0;
                }
            }
        }
        if (va) {
            uint32_t old = 0;
            void_vm_protect(va, (uint32_t)size, 0x02u, &old);
        }
    }
    if (!va) va = void_vm_map_file(read_fd >= 0 ? read_fd : m->fd, offset, (uint32_t)size, writable, shared);
    if (read_fd >= 0) close(read_fd);
    void_perf_add(VOID_PERF_FILE_MAP, void_perf_now_ns() - start, size);
    VLOG("[void] MapViewOfFile(%08X, off %llX, %llX) = %08X", ARG(0), (unsigned long long)offset,
        (unsigned long long)size, va);
    return va;
}

WINAPI_EXPORT(K32, UnmapViewOfFile, 1) { return (uint32_t)void_vm_unmap_file(ARG(0)); }

/* Shared views write through the page cache; msync only orders the write-back. */
WINAPI_EXPORT(K32, FlushViewOfFile, 2)
{
    uint32_t address = ARG(0), size = ARG(1);
    if (!address || !void_vm_readable(address, 1)) { void_set_last_error(487u); return 0; }  /* ERROR_INVALID_ADDRESS */
    uint32_t page = address & ~(GUEST_PAGE - 1);
    uint32_t span = size ? size + (address - page) : GUEST_PAGE;
    span = (span + GUEST_PAGE - 1) & ~(GUEST_PAGE - 1);
    if (msync(GPTR(page), span, MS_ASYNC)) VLOG("[void] FlushViewOfFile(%08X): %s", address, strerror(errno));
    return 1;
}

static int filetime_to_unix(uint64_t value, struct timespec *out)
{
    /* The high bit denotes negative NT relative times, not an absolute FILETIME.
     * The documented -1 sentinel is handled by SetFileTime before conversion. */
    if (value > INT64_MAX) return 0;
    int64_t seconds = (int64_t)(value / 10000000u) - INT64_C(11644473600);
    out->tv_sec = (time_t)seconds;
    out->tv_nsec = (long)(value % 10000000u) * 100;
    return (int64_t)out->tv_sec == seconds;
}

WINAPI_EXPORT(K32, SetFileTime, 4)
{
    file_t *f = file_get(ARG(0));
    if (!f || f->fd < 0 || f->std_stream) { void_set_last_error(ERROR_INVALID_HANDLE_); return 0; }
    /* GENERIC_WRITE and GENERIC_ALL include FILE_WRITE_ATTRIBUTES (0x100). */
    if (!(f->granted_access & (GENERIC_WRITE_ | 0x10000000u | 0x100u))) {
        void_set_last_error(ERROR_ACCESS_DENIED_); return 0;
    }
    uint64_t requested[3] = {0, 0, 0};
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t address = ARG(i + 1);
        if (address) {
            if (!void_vm_readable(address, 8)) { void_set_last_error(998u); return 0; } /* ERROR_NOACCESS */
            memcpy(&requested[i], GPTR(address), 8);
        }
    }
    struct stat st;
    if (fstat(f->fd, &st)) { void_set_last_error(void_errno_to_win32(errno)); return 0; }
    /* POSIX cannot change creation time. A saving path may pass the unchanged
     * GetFileTime creation value; accept that, and report other requests rather
     * than claiming to have changed an unrelated ctime field. */
    if (requested[0] && requested[0] != UINT64_MAX &&
        requested[0] != unix_to_filetime(st.st_ctim.tv_sec, st.st_ctim.tv_nsec)) {
        void_set_last_error(ERROR_NOT_SUPPORTED_); return 0;
    }
    struct timespec times[2] = { {0, UTIME_OMIT}, {0, UTIME_OMIT} };
    struct timespec kept[2] = { f->kept_times[0], f->kept_times[1] };
    unsigned mask = f->keep_times;
    int update = 0;
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t value = requested[i + 1];
        if (!value) continue;          /* NULL and a zero FILETIME leave it alone. */
        if (value == UINT64_MAX) {
            kept[i] = i ? st.st_mtim : st.st_atim;
            mask |= 1u << i;
        } else {
            if (!filetime_to_unix(value, &times[i])) { void_set_last_error(ERROR_INVALID_PARAMETER_); return 0; }
            mask &= ~(1u << i);
            update = 1;
        }
    }
    if (update) {
        int result;
        do { result = futimens(f->fd, times); } while (result && errno == EINTR);
        if (result) { void_set_last_error(void_errno_to_win32(errno)); return 0; }
    }
    f->kept_times[0] = kept[0]; f->kept_times[1] = kept[1]; f->keep_times = mask;
    return 1;
}

/* Lines of the installation's UTF-16 text files the port serves changed (port_game_texts, port_game.h), e.g.
 * PC texts that do not fit a handheld. The copies come from the overlay (userdata/Overlay, which replaces
 * installation files for reading); a copy is rewritten only when it differs. */
/* UTF-8 (BMP only) to UTF-16LE; returns the units written. */
static size_t utf16_from_utf8(const char *s, uint16_t *out, size_t cap)
{
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n < cap) {
        uint32_t c = *p++;
        if (c >= 0xE0) { c = (c & 0x0F) << 12; c |= (uint32_t)(*p++ & 0x3F) << 6; c |= *p++ & 0x3F; }
        else if (c >= 0xC0) { c = (c & 0x1F) << 6; c |= *p++ & 0x3F; }
        out[n++] = (uint16_t)c;
    }
    return n;
}

static unsigned char *read_game_file(const char *windows_path, size_t *size)
{
    int leaf = 0;
    char *host = to_host_ex(windows_path, 0, NULL, &leaf, NULL);
    unsigned char *data = NULL;
    if (host && leaf) {
        FILE *f = fopen(host, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long length = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (length > 0 && length < (8 << 20) && (data = (unsigned char *)malloc((size_t)length))) {
                if (fread(data, 1, (size_t)length, f) != (size_t)length) { free(data); data = NULL; }
                else *size = (size_t)length;
            }
            fclose(f);
        }
    } else {
        const zm_entry *e = NULL;
        if (zip_lookup(windows_path, &e) == 1 && e->size < (8u << 20) && (data = (unsigned char *)malloc(e->size + 1))) {
            if (zm_pread(game_zip, e, data, e->size, 0) != (long long)e->size) { free(data); data = NULL; }
            else *size = e->size;
        }
    }
    free(host);
    return data;
}

/* Replaces the value of the first line "key=" of a UTF-16 text (unit 0 is the BOM); 0 if absent. A key written
 * "[Section]key" is looked for only between the line "[Section]" and the next line that starts a section, for a
 * key that several sections of one file share. */
static int replace_value(uint16_t **text, size_t *units, const char *key, const char *value_utf8)
{
    uint16_t *t = *text;
    size_t from = 1, to = *units;
    if (key[0] == '[') {
        const char *close = strchr(key, ']');
        if (!close) return 0;
        const size_t seclen = (size_t)(close - key) + 1;
        size_t start = 0;
        for (size_t u = 1; u + seclen <= *units && !start; ++u) {
            if (u != 1 && t[u - 1] != '\n') continue;
            size_t k = 0;
            while (k < seclen && t[u + k] == (uint16_t)(unsigned char)key[k]) ++k;
            if (k == seclen && (u + k == *units || t[u + k] == '\r' || t[u + k] == '\n')) start = u + seclen;
        }
        if (!start) return 0;
        from = start;
        for (size_t u = start; u < *units; ++u)
            if (t[u - 1] == '\n' && t[u] == '[') { to = u; break; }
        key = close + 1;
    }
    const size_t keylen = strlen(key);
    size_t at = 0;
    for (size_t u = from; u + keylen < to && !at; ++u) {
        if (u != 1 && t[u - 1] != '\n') continue;
        size_t k = 0;
        while (k < keylen && t[u + k] == (uint16_t)(unsigned char)key[k]) ++k;
        if (k == keylen && t[u + k] == '=') at = u + keylen + 1;
    }
    if (!at) return 0;
    size_t end = at;
    while (end < *units && t[end] != '\r' && t[end] != '\n') ++end;
    uint16_t value[512];
    size_t count = utf16_from_utf8(value_utf8, value, 512);
    size_t total = at + count + (*units - end);
    uint16_t *out = (uint16_t *)malloc(total * 2);
    memcpy(out, t, at * 2);
    memcpy(out + at, value, count * 2);
    memcpy(out + at + count, t + end, (*units - end) * 2);
    free(t);
    *text = out;
    *units = total;
    return 1;
}

void void_files_port_texts(void)
{
    char root[1024];
    snprintf(root, sizeof root, "%s/Overlay", data_root);
    int written = 0, kept = 0, missing = 0;
    const port_text *port_texts = port_game_texts;
    const size_t count = port_game_text_count;
    for (size_t i = 0; i < count; ) {
        size_t next = i;
        while (next < count && !strcmp(port_texts[next].path, port_texts[i].path)) ++next;
        char win[256];
        snprintf(win, sizeof win, PORT_GAME_ROOT "\\%s", port_texts[i].path);
        size_t size = 0;
        unsigned char *data = read_game_file(win, &size);
        if (!data || size < 4 || data[0] != 0xFF || data[1] != 0xFE) { free(data); i = next; continue; }
        size_t units = size / 2;
        uint16_t *text = (uint16_t *)malloc(units * 2);
        memcpy(text, data, units * 2);
        free(data);
        for (size_t j = i; j < next; ++j)
            if (!replace_value(&text, &units, port_texts[j].key, port_texts[j].text)) ++missing;
        /* The installation's own spelling of the folders: the overlay mirrors it. */
        char path[1300], dir[1300];
        char *host = to_host_ex(win, 0, NULL, NULL, NULL);
        if (host && !strncmp(host, game_root, strlen(game_root)))
            snprintf(path, sizeof path, "%s%s", root, host + strlen(game_root));
        else {
            snprintf(path, sizeof path, "%s/%s", root, port_texts[i].path);
            for (char *c = path + strlen(root); *c; ++c) if (*c == '\\') *c = '/';
        }
        free(host);
        snprintf(dir, sizeof dir, "%s", path);
        char *slash = strrchr(dir, '/');
        if (slash) *slash = 0;
        mkdirs(dir);
        size_t old_size = 0;
        unsigned char *old = NULL;
        FILE *f = fopen(path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END); old_size = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
            old = (unsigned char *)malloc(old_size + 1);
            if (fread(old, 1, old_size, f) != old_size) old_size = 0;
            fclose(f);
        }
        if (old && old_size == units * 2 && !memcmp(old, text, old_size)) ++kept;
        else if ((f = fopen(path, "wb"))) { fwrite(text, 2, units, f); fclose(f); ++written; }
        free(old); free(text);
        i = next;
    }
    void_files_set_overlay(root);
    void_log("[void] port texts: %d text file(s) written, %d current, %d line(s) not found; overlay %s",
             written, kept, missing, root);
}
