#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "linux_sdl2_internal.h"
#include "file.h"
#include "memory.h"
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static int files_initialized = 0;
static char active_data_dir[1024];
static char active_save_dir[1024];
static int save_dir_separate = 0;
static int real_fs_depth = 0;

static FILE *(*real_fopen)(const char *path, const char *mode) = NULL;
static int (*real_access)(const char *path, int mode) = NULL;

static void ensure_real_funcs(void)
{
    if (real_fopen == NULL) {
        real_fopen = (FILE *(*)(const char *, const char *))dlsym(RTLD_NEXT, "fopen");
    }
    if (real_access == NULL) {
        real_access = (int (*)(const char *, int))dlsym(RTLD_NEXT, "access");
    }
}

static void mkdir_p(const char *path)
{
    char buf[1024];
    size_t len, i;
    if (path == NULL || path[0] == '\0') return;
    snprintf(buf, sizeof(buf), "%s", path);
    len = strlen(buf);
    while (len > 1 && buf[len - 1] == '/') buf[--len] = '\0';
    for (i = 1; i < len; ++i) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            (void)mkdir(buf, 0755);
            buf[i] = '/';
        }
    }
    (void)mkdir(buf, 0755);
}

static void normalize_slashes_and_strip_prefix(const char *input, char *out, size_t out_size)
{
    const char *p = input;
    size_t n = 0;

    if (p == NULL) {
        if (out_size > 0) out[0] = '\0';
        return;
    }

    while (*p != '\0') {
        if ((p[0] == '.' && (p[1] == '/' || p[1] == '\\')) ||
            (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\\'))) {
            if (p[1] == '.') p += 3;
            else p += 2;
        } else {
            break;
        }
    }

    while (*p != '\0' && n + 1 < out_size) {
        char c = *p++;
        if (c == '\\') c = '/';
        out[n++] = c;
    }
    out[n] = '\0';
}

static int find_entry_ci(const char *dir_path, const char *name, char *out, size_t out_size)
{
    DIR *dir;
    struct dirent *ent;
    if (dir_path == NULL || dir_path[0] == '\0' || name == NULL || name[0] == '\0') {
        return 0;
    }
    dir = opendir(dir_path);
    if (dir == NULL) return 0;
    while ((ent = readdir(dir)) != NULL) {
        if (strcasecmp(ent->d_name, name) == 0) {
            int written = snprintf(out, out_size, "%s/%s", dir_path, ent->d_name);
            closedir(dir);
            return (written > 0 && (size_t)written < out_size);
        }
    }
    closedir(dir);
    return 0;
}

static int is_mutable_asset(const char *name)
{
    const char *dot;
    if (strcasecmp(name, "score.dat") == 0) return 1;
    dot = strrchr(name, '.');
    if (dot != NULL && strcasecmp(dot, ".bds") == 0) return 1;
    return 0;
}

static int is_relative_game_path(const char *path)
{
    if (path == NULL || path[0] == '\0') return 0;
    if (path[0] == '/') return 0;
    if (strstr(path, "/proc/") == path || strstr(path, "/sys/") == path ||
        strstr(path, "/dev/") == path) return 0;
    return 1;
}

int dxball_linux_dir_has_asset(const char *dir, const char *asset_name)
{
    char resolved[1200];
    return find_entry_ci(dir, asset_name, resolved, sizeof(resolved));
}

void dxball_linux_files_init(const char *data_dir, const char *save_dir)
{
    struct stat st;
    snprintf(active_data_dir, sizeof(active_data_dir), "%s", data_dir ? data_dir : ".");
    while (strlen(active_data_dir) > 1 &&
           active_data_dir[strlen(active_data_dir) - 1] == '/') {
        active_data_dir[strlen(active_data_dir) - 1] = '\0';
    }

    if (save_dir != NULL && save_dir[0] != '\0') {
        snprintf(active_save_dir, sizeof(active_save_dir), "%s", save_dir);
        mkdir_p(active_save_dir);
        save_dir_separate = (strcmp(active_save_dir, active_data_dir) != 0);
    } else if (stat(active_data_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        ensure_real_funcs();
        if (real_access != NULL && real_access(active_data_dir, W_OK) == 0) {
            snprintf(active_save_dir, sizeof(active_save_dir), "%s", active_data_dir);
            save_dir_separate = 0;
        } else {
            const char *xdg = getenv("XDG_DATA_HOME");
            const char *home = getenv("HOME");
            if (xdg != NULL && xdg[0] != '\0') {
                snprintf(active_save_dir, sizeof(active_save_dir), "%s/dxball", xdg);
            } else if (home != NULL && home[0] != '\0') {
                snprintf(active_save_dir, sizeof(active_save_dir), "%s/.local/share/dxball", home);
            } else {
                snprintf(active_save_dir, sizeof(active_save_dir), "/tmp/dxball-save");
            }
            mkdir_p(active_save_dir);
            save_dir_separate = 1;
        }
    } else {
        snprintf(active_save_dir, sizeof(active_save_dir), "%s", active_data_dir);
        save_dir_separate = 0;
    }

    files_initialized = 1;
}

int dxball_linux_resolve_read_path(const char *input, char *out, size_t out_size)
{
    char norm[512];
    const char *base;
    if (!files_initialized || !is_relative_game_path(input)) return 0;

    normalize_slashes_and_strip_prefix(input, norm, sizeof(norm));
    if (norm[0] == '\0') return 0;
    base = strrchr(norm, '/');
    base = (base != NULL) ? base + 1 : norm;

    /* Check writable save dir first for score/board saves */
    if (save_dir_separate && is_mutable_asset(base)) {
        if (find_entry_ci(active_save_dir, base, out, out_size)) return 1;
    }

    /* Check exact path in data dir */
    {
        char candidate[1536];
        struct stat st;
        int written = snprintf(candidate, sizeof(candidate), "%s/%s", active_data_dir, norm);
        if (written > 0 && (size_t)written < sizeof(candidate) && stat(candidate, &st) == 0) {
            snprintf(out, out_size, "%s", candidate);
            return 1;
        }
    }

    /* Case-insensitive basename match in data dir */
    if (find_entry_ci(active_data_dir, base, out, out_size)) return 1;

    /* Case-insensitive match in save dir as fallback */
    if (save_dir_separate && find_entry_ci(active_save_dir, base, out, out_size)) return 1;

    return 0;
}

int dxball_linux_resolve_write_path(const char *input, char *out, size_t out_size)
{
    char norm[512];
    const char *base;
    const char *target_dir;
    char existing[1536];
    int written;

    if (!files_initialized || !is_relative_game_path(input)) return 0;

    normalize_slashes_and_strip_prefix(input, norm, sizeof(norm));
    if (norm[0] == '\0') return 0;
    base = strrchr(norm, '/');
    base = (base != NULL) ? base + 1 : norm;

    target_dir = (save_dir_separate && is_mutable_asset(base)) ? active_save_dir : active_data_dir;

    /* Reuse existing entry name (preserving case) if already present in target dir */
    if (find_entry_ci(target_dir, base, existing, sizeof(existing))) {
        written = snprintf(out, out_size, "%s", existing);
        return (written > 0 && (size_t)written < out_size);
    }

    written = snprintf(out, out_size, "%s/%s", target_dir, base);
    return (written > 0 && (size_t)written < out_size);
}

/* Interpose libc fopen/access so direct calls inside libdxball_core.so resolve
   assets case-insensitively and redirect writable saves cleanly. */
FILE *fopen(const char *path, const char *mode)
{
    char resolved[1536];
    ensure_real_funcs();
    if (real_fopen == NULL) return NULL;
    if (real_fs_depth > 0 || !files_initialized || !is_relative_game_path(path) || mode == NULL) {
        return real_fopen(path, mode);
    }

    real_fs_depth++;
    {
        int is_write = (strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL || strchr(mode, '+') != NULL);
        FILE *fp = NULL;
        if (is_write) {
            if (dxball_linux_resolve_write_path(path, resolved, sizeof(resolved))) {
                fp = real_fopen(resolved, mode);
            }
        } else {
            if (dxball_linux_resolve_read_path(path, resolved, sizeof(resolved))) {
                fp = real_fopen(resolved, mode);
            }
        }
        if (fp == NULL) {
            fp = real_fopen(path, mode);
        }
        real_fs_depth--;
        return fp;
    }
}

int access(const char *path, int mode)
{
    char resolved[1536];
    ensure_real_funcs();
    if (real_access == NULL) return -1;
    if (real_fs_depth > 0 || !files_initialized || !is_relative_game_path(path)) {
        return real_access(path, mode);
    }

    real_fs_depth++;
    {
        int rc;
        if ((mode & W_OK) != 0) {
            if (dxball_linux_resolve_write_path(path, resolved, sizeof(resolved))) {
                rc = real_access(resolved, mode);
                if (rc == 0) {
                    real_fs_depth--;
                    return 0;
                }
            }
        }
        if (dxball_linux_resolve_read_path(path, resolved, sizeof(resolved))) {
            /* If checking W_OK for a mutable file in a separate save dir, check target save dir */
            if ((mode & W_OK) != 0 && save_dir_separate) {
                char write_path[1536];
                if (dxball_linux_resolve_write_path(path, write_path, sizeof(write_path))) {
                    rc = real_access(write_path, mode);
                    if (rc != 0) {
                        /* File doesn't exist in save dir yet, check save dir itself is writable */
                        if (real_access(active_save_dir, W_OK) == 0) {
                            real_fs_depth--;
                            return 0;
                        }
                    }
                    real_fs_depth--;
                    return rc;
                }
            }
            rc = real_access(resolved, mode);
            real_fs_depth--;
            return rc;
        }
        rc = real_access(path, mode);
        real_fs_depth--;
        return rc;
    }
}

/* Kernel32 file handle shims for dxball_load_binary_file / bitmap / MDS */
typedef struct LinuxFileHandle {
    int fd;
    int is_file;
} LinuxFileHandle;

static DxBallHandle DXBALL_DDCALL linux_file_create(const char *name, DxBallUInt access_flags,
    DxBallUInt share, void *security, DxBallUInt creation, DxBallUInt flags, DxBallHandle template_file)
{
    char resolved[1536];
    int open_flags = O_RDONLY;
    int fd;
    LinuxFileHandle *h;
    (void)share;
    (void)security;
    (void)flags;
    (void)template_file;

    if (name == NULL) return (DxBallHandle)-1;

    if ((access_flags & 0x40000000UL) != 0) {
        if ((access_flags & 0x80000000UL) != 0) open_flags = O_RDWR;
        else open_flags = O_WRONLY;
        if (creation == 2) open_flags |= O_CREAT | O_TRUNC;
        else if (creation == 4) open_flags |= O_CREAT;
        if (!dxball_linux_resolve_write_path(name, resolved, sizeof(resolved))) {
            snprintf(resolved, sizeof(resolved), "%s", name);
        }
    } else {
        open_flags = O_RDONLY;
        if (!dxball_linux_resolve_read_path(name, resolved, sizeof(resolved))) {
            snprintf(resolved, sizeof(resolved), "%s", name);
        }
    }

    fd = open(resolved, open_flags, 0644);
    if (fd < 0) return (DxBallHandle)-1;

    h = (LinuxFileHandle *)malloc(sizeof(*h));
    if (h == NULL) {
        close(fd);
        return (DxBallHandle)-1;
    }
    h->fd = fd;
    h->is_file = 1;
    return (DxBallHandle)(uintptr_t)h;
}

static DxBallUInt DXBALL_DDCALL linux_file_size(DxBallHandle handle, DxBallUInt *high)
{
    LinuxFileHandle *h = (LinuxFileHandle *)(uintptr_t)handle;
    struct stat st;
    if (h == NULL || handle == (DxBallHandle)-1) return 0xFFFFFFFFUL;
    if (fstat(h->fd, &st) != 0) return 0xFFFFFFFFUL;
    if (high != NULL) *high = (DxBallUInt)((unsigned long long)st.st_size >> 32);
    return (DxBallUInt)(st.st_size & 0xFFFFFFFFULL);
}

static DxBallInt DXBALL_DDCALL linux_file_read(DxBallHandle handle, void *destination,
    DxBallUInt bytes, DxBallUInt *bytes_read, void *overlapped)
{
    LinuxFileHandle *h = (LinuxFileHandle *)(uintptr_t)handle;
    ssize_t total = 0;
    (void)overlapped;
    if (h == NULL || handle == (DxBallHandle)-1 || destination == NULL) {
        if (bytes_read != NULL) *bytes_read = 0;
        return 0;
    }
    while ((DxBallUInt)total < bytes) {
        ssize_t n = read(h->fd, (unsigned char *)destination + total, bytes - (DxBallUInt)total);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (bytes_read != NULL) *bytes_read = (DxBallUInt)total;
            return 0;
        }
        if (n == 0) break;
        total += n;
    }
    if (bytes_read != NULL) *bytes_read = (DxBallUInt)total;
    return 1;
}

/* Exposed for midi.cpp file mapping and semaphore close */
int dxball_linux_get_fd(DxBallHandle handle)
{
    LinuxFileHandle *h = (LinuxFileHandle *)(uintptr_t)handle;
    if (h == NULL || handle == (DxBallHandle)-1 || !h->is_file) return -1;
    return h->fd;
}

static DxBallInt DXBALL_DDCALL linux_file_close(DxBallHandle handle)
{
    LinuxFileHandle *h;
    if (handle == 0 || handle == (DxBallHandle)-1) return 1;
    h = (LinuxFileHandle *)(uintptr_t)handle;
    if (h->fd >= 0) close(h->fd);
    free(h);
    return 1;
}

static void *DXBALL_DDCALL linux_local_alloc(DxBallUInt flags, size_t bytes)
{
    if (bytes == 0) bytes = 1;
    if (flags & 0x40) return calloc(1, bytes);
    return malloc(bytes);
}

static void *DXBALL_DDCALL linux_local_free(void *memory)
{
    free(memory);
    return NULL;
}

void dxball_linux_bind_files_and_memory(void)
{
    dxball_file_create = linux_file_create;
    dxball_file_size = linux_file_size;
    dxball_file_read = linux_file_read;
    dxball_file_close = linux_file_close;
    dxball_local_alloc = linux_local_alloc;
    dxball_local_free = linux_local_free;
}
