#include "vfs.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static SRWLOCK g_vfs_config_lock = SRWLOCK_INIT;
static SRWLOCK g_vfs_log_lock = SRWLOCK_INIT;
static PbVfsConfig g_vfs_config;
static int g_vfs_initialized = 0;
static FILE *g_vfs_asset_log = NULL;
static int g_vfs_asset_log_started = 0;

static void pb_vfs_copy(char *destination, size_t destination_size, const char *source)
{
    if (destination == NULL || destination_size == 0) {
        return;
    }
    if (source == NULL) {
        destination[0] = '\0';
        return;
    }
    snprintf(destination, destination_size, "%s", source);
}

void pb_vfs_defaults(PbVfsConfig *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    pb_vfs_copy(cfg->root, sizeof(cfg->root), ".");
    pb_vfs_copy(cfg->assets_log_path, sizeof(cfg->assets_log_path), "paymeback_assets.log");
    cfg->log_assets = 0;
    cfg->online_mode = 0;
    cfg->account_active = 0;
}

void pb_vfs_init(const PbVfsConfig *cfg)
{
    PbVfsConfig next;

    if (cfg == NULL) {
        pb_vfs_defaults(&next);
    } else {
        next = *cfg;
        if (next.root[0] == '\0') {
            pb_vfs_copy(next.root, sizeof(next.root), ".");
        }
        if (next.assets_log_path[0] == '\0') {
            pb_vfs_copy(next.assets_log_path, sizeof(next.assets_log_path), "paymeback_assets.log");
        }
        next.log_assets = next.log_assets ? 1 : 0;
        next.online_mode = next.online_mode ? 1 : 0;
        next.account_active = next.account_active ? 1 : 0;
    }

    AcquireSRWLockExclusive(&g_vfs_config_lock);
    g_vfs_config = next;
    g_vfs_initialized = 1;
    ReleaseSRWLockExclusive(&g_vfs_config_lock);

    AcquireSRWLockExclusive(&g_vfs_log_lock);
    if (g_vfs_asset_log != NULL) {
        fclose(g_vfs_asset_log);
        g_vfs_asset_log = NULL;
    }
    g_vfs_asset_log_started = 0;
    ReleaseSRWLockExclusive(&g_vfs_log_lock);
}

void pb_vfs_shutdown(void)
{
    AcquireSRWLockExclusive(&g_vfs_config_lock);
    g_vfs_initialized = 0;
    ReleaseSRWLockExclusive(&g_vfs_config_lock);

    AcquireSRWLockExclusive(&g_vfs_log_lock);
    if (g_vfs_asset_log != NULL) {
        fflush(g_vfs_asset_log);
        fclose(g_vfs_asset_log);
        g_vfs_asset_log = NULL;
    }
    g_vfs_asset_log_started = 0;
    ReleaseSRWLockExclusive(&g_vfs_log_lock);
}

static int pb_vfs_is_dot_component(const char *component, size_t length)
{
    size_t end = length;

    /* Windows strips trailing dots and spaces, so ".. " still means "..". */
    while (end > 0 && (component[end - 1] == ' ' || component[end - 1] == '.')) {
        end -= 1;
    }
    if (end == 0) {
        return 1;
    }
    if (end == 1 && component[0] == '.') {
        return 1;
    }
    if (end == 2 && component[0] == '.' && component[1] == '.') {
        return 1;
    }
    return 0;
}

int pb_vfs_normalize_relative(const char *path, char *out, size_t out_size)
{
    size_t path_length = 0;
    size_t out_length = 0;
    size_t index = 0;
    int have_component = 0;

    if (path == NULL || out == NULL || out_size == 0) {
        return 0;
    }
    if (!pb_vfs_is_relative_safe(path)) {
        return 0;
    }
    path_length = strlen(path);
    while (index < path_length) {
        size_t start = index;
        size_t length = 0;

        while (index < path_length && path[index] != '/' && path[index] != '\\') {
            index += 1;
        }
        length = index - start;
        if (index < path_length) {
            index += 1;
        }
        if (length == 0) {
            continue;
        }
        if (length == 1 && path[start] == '.') {
            continue;
        }
        if (out_length + (have_component ? 1 : 0) + length + 1 > out_size) {
            return 0;
        }
        if (have_component) {
            out[out_length++] = '/';
        }
        memcpy(out + out_length, path + start, length);
        out_length += length;
        have_component = 1;
    }
    if (!have_component) {
        return 0;
    }
    out[out_length] = '\0';
    return 1;
}

int pb_vfs_is_relative_safe(const char *path)
{
    size_t length = 0;
    size_t index = 0;
    int has_named_component = 0;

    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    length = strlen(path);
    if (length >= PB_VFS_PATH_MAX) {
        return 0;
    }
    if (path[0] == '/' || path[0] == '\\') {
        return 0;
    }
    if (length >= 2 && isalpha((unsigned char)path[0]) && path[1] == ':') {
        return 0;
    }

    while (index < length) {
        size_t start = index;
        size_t component_length = 0;
        size_t scan = 0;

        while (index < length && path[index] != '/' && path[index] != '\\') {
            unsigned char ch = (unsigned char)path[index];
            if (ch < 0x20 || ch == ':' || ch == 0x7F) {
                return 0;
            }
            index += 1;
        }
        component_length = index - start;
        if (index < length) {
            index += 1;
        }
        if (component_length == 0) {
            continue;
        }

        /* Reject any component made only of dots/spaces, including ".." and "." */
        scan = component_length;
        while (scan > 0 && (path[start + scan - 1] == ' ' || path[start + scan - 1] == '.')) {
            scan -= 1;
        }
        if (scan == 0) {
            /* A single "." component is harmless normalization input; others are unsafe. */
            if (!(component_length == 1 && path[start] == '.')) {
                return 0;
            }
            continue;
        }
        if (pb_vfs_is_dot_component(path + start, component_length)) {
            /* Only an exact single "." is allowed; "..", "...", ".. " are rejected. */
            if (!(component_length == 1 && path[start] == '.')) {
                return 0;
            }
        }
        if (!(component_length == 1 && path[start] == '.')) {
            has_named_component = 1;
        }
    }
    /* A bare "." or "./" does not name an asset. */
    return has_named_component ? 1 : 0;
}

int pb_vfs_is_mods_enabled(void)
{
    int enabled = 0;

    AcquireSRWLockShared(&g_vfs_config_lock);
    if (!g_vfs_initialized) {
        enabled = 1;
    } else {
        enabled = (!g_vfs_config.online_mode && !g_vfs_config.account_active) ? 1 : 0;
    }
    ReleaseSRWLockShared(&g_vfs_config_lock);
    return enabled;
}

static void pb_vfs_log_access(const char *relative_path, PbVfsSource source)
{
    PbVfsConfig snapshot;
    const char *label = "MISS";
    FILE *stream = NULL;

    AcquireSRWLockShared(&g_vfs_config_lock);
    if (g_vfs_initialized) {
        snapshot = g_vfs_config;
    } else {
        pb_vfs_defaults(&snapshot);
    }
    ReleaseSRWLockShared(&g_vfs_config_lock);

    if (!snapshot.log_assets) {
        return;
    }
    if (source == PB_VFS_SOURCE_MODS) {
        label = "MODS";
    } else if (source == PB_VFS_SOURCE_EXTRACTED) {
        label = "EXTRACTED";
    }

    AcquireSRWLockExclusive(&g_vfs_log_lock);
    if (g_vfs_asset_log == NULL) {
        g_vfs_asset_log = fopen(snapshot.assets_log_path, g_vfs_asset_log_started ? "ab" : "wb");
        g_vfs_asset_log_started = 1;
    }
    stream = g_vfs_asset_log;
    if (stream != NULL) {
        fprintf(stream, "%s %s\n", label, relative_path);
        fflush(stream);
    }
    ReleaseSRWLockExclusive(&g_vfs_log_lock);
}

static int pb_vfs_wide_exists(const char *utf8_path)
{
#ifdef _WIN32
    wchar_t wide_path[PB_VFS_PATH_MAX * 2];
    struct _stat64 info;

    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path, -1,
                            wide_path, (int)(sizeof(wide_path) / sizeof(wide_path[0]))) <= 0) {
        return 0;
    }
    if (_wstat64(wide_path, &info) != 0) {
        return 0;
    }
    return (info.st_mode & _S_IFREG) ? 1 : 0;
#else
    struct stat info;
    return (stat(utf8_path, &info) == 0 && S_ISREG(info.st_mode)) ? 1 : 0;
#endif
}

static int pb_vfs_join(char *out, size_t out_size, const char *base, const char *relative)
{
    int written = snprintf(out, out_size, "%s/%s", base, relative);
    return (written > 0 && (size_t)written < out_size) ? 1 : 0;
}

static int pb_vfs_resolve_internal(const char *relative_path, char *out_path, size_t out_size,
                                   PbVfsSource *out_source, int *out_used_mods)
{
    PbVfsConfig snapshot;
    char normalized[PB_VFS_PATH_MAX];
    char candidate[PB_VFS_PATH_MAX * 2];
    int mods_enabled = 0;

    if (out_source != NULL) {
        *out_source = PB_VFS_SOURCE_NONE;
    }
    if (out_used_mods != NULL) {
        *out_used_mods = 0;
    }
    if (out_path != NULL && out_size > 0) {
        out_path[0] = '\0';
    }

    if (!pb_vfs_normalize_relative(relative_path, normalized, sizeof(normalized))) {
        return PB_VFS_DENIED;
    }

    AcquireSRWLockShared(&g_vfs_config_lock);
    if (g_vfs_initialized) {
        snapshot = g_vfs_config;
    } else {
        pb_vfs_defaults(&snapshot);
    }
    ReleaseSRWLockShared(&g_vfs_config_lock);

    mods_enabled = (!snapshot.online_mode && !snapshot.account_active) ? 1 : 0;

    if (mods_enabled) {
        const char *mods_base = snapshot.mods_dir[0] != '\0' ? snapshot.mods_dir : NULL;
        char derived_mods[PB_VFS_PATH_MAX];
        if (mods_base == NULL) {
            if (!pb_vfs_join(derived_mods, sizeof(derived_mods), snapshot.root, "mods")) {
                pb_vfs_log_access(normalized, PB_VFS_SOURCE_NONE);
                return PB_VFS_IO_ERROR;
            }
            mods_base = derived_mods;
        }
        if (pb_vfs_join(candidate, sizeof(candidate), mods_base, normalized) &&
            pb_vfs_wide_exists(candidate)) {
            if (out_path != NULL && out_size > 0) {
                pb_vfs_copy(out_path, out_size, candidate);
            }
            if (out_source != NULL) {
                *out_source = PB_VFS_SOURCE_MODS;
            }
            if (out_used_mods != NULL) {
                *out_used_mods = 1;
            }
            pb_vfs_log_access(normalized, PB_VFS_SOURCE_MODS);
            return PB_VFS_OK;
        }
    }

    {
        const char *extracted_base = snapshot.extracted_dir[0] != '\0' ? snapshot.extracted_dir : NULL;
        char derived_extracted[PB_VFS_PATH_MAX];
        if (extracted_base == NULL) {
            if (!pb_vfs_join(derived_extracted, sizeof(derived_extracted), snapshot.root, "extracted")) {
                pb_vfs_log_access(normalized, PB_VFS_SOURCE_NONE);
                return PB_VFS_IO_ERROR;
            }
            extracted_base = derived_extracted;
        }

        /* Assets extracted by scripts/extract_local.ps1 live under extracted/assets/. */
        if (pb_vfs_join(candidate, sizeof(candidate), extracted_base, "assets") &&
            strlen(candidate) + 1 + strlen(normalized) < sizeof(candidate)) {
            size_t base_length = strlen(candidate);
            candidate[base_length] = '/';
            pb_vfs_copy(candidate + base_length + 1, sizeof(candidate) - base_length - 1, normalized);
            if (pb_vfs_wide_exists(candidate)) {
                if (out_path != NULL && out_size > 0) {
                    pb_vfs_copy(out_path, out_size, candidate);
                }
                if (out_source != NULL) {
                    *out_source = PB_VFS_SOURCE_EXTRACTED;
                }
                pb_vfs_log_access(normalized, PB_VFS_SOURCE_EXTRACTED);
                return PB_VFS_OK;
            }
        }

        /* Also allow direct paths below extracted/ (for example arm64 metadata). */
        if (pb_vfs_join(candidate, sizeof(candidate), extracted_base, normalized) &&
            pb_vfs_wide_exists(candidate)) {
            if (out_path != NULL && out_size > 0) {
                pb_vfs_copy(out_path, out_size, candidate);
            }
            if (out_source != NULL) {
                *out_source = PB_VFS_SOURCE_EXTRACTED;
            }
            pb_vfs_log_access(normalized, PB_VFS_SOURCE_EXTRACTED);
            return PB_VFS_OK;
        }
    }

    pb_vfs_log_access(normalized, PB_VFS_SOURCE_NONE);
    return PB_VFS_NOT_FOUND;
}

int pb_vfs_resolve(const char *relative_path, char *out_path, size_t out_size,
                   PbVfsSource *out_source, int *out_used_mods)
{
    return pb_vfs_resolve_internal(relative_path, out_path, out_size, out_source, out_used_mods);
}

static FILE *pb_vfs_open_utf8_read(const char *utf8_path)
{
#ifdef _WIN32
    wchar_t wide_path[PB_VFS_PATH_MAX * 2];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path, -1,
                            wide_path, (int)(sizeof(wide_path) / sizeof(wide_path[0]))) <= 0) {
        return NULL;
    }
    return _wfopen(wide_path, L"rb");
#else
    return fopen(utf8_path, "rb");
#endif
}

PbVfsAsset *pb_vfs_asset_open(const char *relative_path, int *out_status)
{
    char normalized[PB_VFS_PATH_MAX];
    char resolved[PB_VFS_PATH_MAX * 2];
    PbVfsSource source = PB_VFS_SOURCE_NONE;
    int status = PB_VFS_OK;
    PbVfsAsset *asset = NULL;

    if (out_status != NULL) {
        *out_status = PB_VFS_OK;
    }
    status = pb_vfs_resolve_internal(relative_path, resolved, sizeof(resolved), &source, NULL);
    if (status != PB_VFS_OK) {
        if (out_status != NULL) {
            *out_status = status;
        }
        return NULL;
    }

    asset = (PbVfsAsset *)calloc(1, sizeof(*asset));
    if (asset == NULL) {
        if (out_status != NULL) {
            *out_status = PB_VFS_IO_ERROR;
        }
        return NULL;
    }
    asset->stream = pb_vfs_open_utf8_read(resolved);
    if (asset->stream == NULL) {
        free(asset);
        if (out_status != NULL) {
            *out_status = PB_VFS_IO_ERROR;
        }
        return NULL;
    }
    if (_fseeki64(asset->stream, 0, SEEK_END) == 0) {
        asset->size = _ftelli64(asset->stream);
        if (asset->size < 0) {
            asset->size = 0;
        }
        (void)_fseeki64(asset->stream, 0, SEEK_SET);
    } else {
        asset->size = 0;
    }
    asset->position = 0;
    asset->source = source;
    if (pb_vfs_normalize_relative(relative_path, normalized, sizeof(normalized))) {
        pb_vfs_copy(asset->relative_path, sizeof(asset->relative_path), normalized);
    }
    return asset;
}

FILE *pb_vfs_open_read(const char *relative_path, PbVfsSource *out_source, int *out_status)
{
    PbVfsAsset *asset = pb_vfs_asset_open(relative_path, out_status);
    FILE *stream = NULL;

    if (asset == NULL) {
        if (out_source != NULL) {
            *out_source = PB_VFS_SOURCE_NONE;
        }
        return NULL;
    }
    stream = asset->stream;
    if (out_source != NULL) {
        *out_source = asset->source;
    }
    asset->stream = NULL;
    free(asset);
    return stream;
}

void pb_vfs_asset_close(PbVfsAsset *asset)
{
    if (asset == NULL) {
        return;
    }
    if (asset->stream != NULL) {
        fclose(asset->stream);
        asset->stream = NULL;
    }
    free(asset);
}

int64_t pb_vfs_asset_read(PbVfsAsset *asset, void *buffer, size_t count)
{
    size_t read_count = 0;

    if (asset == NULL || asset->stream == NULL) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    if (buffer == NULL) {
        return -1;
    }
    read_count = fread(buffer, 1, count, asset->stream);
    if (ferror(asset->stream)) {
        return -1;
    }
    asset->position = _ftelli64(asset->stream);
    if (asset->position < 0) {
        asset->position = 0;
    }
    return (int64_t)read_count;
}

int64_t pb_vfs_asset_seek64(PbVfsAsset *asset, int64_t offset, int whence)
{
    int64_t new_position = -1;

    if (asset == NULL || asset->stream == NULL) {
        return -1;
    }
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
        return -1;
    }
    if (_fseeki64(asset->stream, offset, whence) != 0) {
        return -1;
    }
    new_position = _ftelli64(asset->stream);
    if (new_position >= 0) {
        asset->position = new_position;
    }
    return new_position;
}

int pb_vfs_asset_fd64(PbVfsAsset *asset, int64_t *out_start, int64_t *out_length)
{
    int fd = -1;

    if (asset == NULL || asset->stream == NULL) {
        return -1;
    }
    fd = _dup(_fileno(asset->stream));
    if (fd < 0) {
        return -1;
    }
    (void)_lseeki64(fd, 0, SEEK_SET);
    if (out_start != NULL) {
        *out_start = 0;
    }
    if (out_length != NULL) {
        *out_length = asset->size;
    }
    return fd;
}
