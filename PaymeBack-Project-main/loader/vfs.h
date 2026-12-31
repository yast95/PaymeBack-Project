#ifndef PAYMEBACK_VFS_H
#define PAYMEBACK_VFS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PB_VFS_PATH_MAX 1024
#define PB_VFS_LOG_PATH_MAX 1024

#define PB_VFS_OK 0
#define PB_VFS_DENIED (-1)
#define PB_VFS_NOT_FOUND (-2)
#define PB_VFS_IO_ERROR (-3)

typedef enum PbVfsSource {
    PB_VFS_SOURCE_NONE = 0,
    PB_VFS_SOURCE_MODS = 1,
    PB_VFS_SOURCE_EXTRACTED = 2
} PbVfsSource;

typedef struct PbVfsConfig {
    /* Workspace root; empty means the current working directory. */
    char root[PB_VFS_PATH_MAX];
    /* Optional explicit directories. Empty derives root/mods and root/extracted. */
    char mods_dir[PB_VFS_PATH_MAX];
    char extracted_dir[PB_VFS_PATH_MAX];
    char assets_log_path[PB_VFS_LOG_PATH_MAX];
    int log_assets;
    int online_mode;
    int account_active;
} PbVfsConfig;

/*
 * An open read-only asset. AAssetManager_open returns a pointer to this
 * structure; shim_android.c performs read, seek and close on the same layout.
 */
typedef struct PbVfsAsset {
    FILE *stream;
    int64_t size;
    int64_t position;
    PbVfsSource source;
    char relative_path[PB_VFS_PATH_MAX];
} PbVfsAsset;

/* Fill cfg with safe defaults: root ".", log_assets/online/account all off. */
void pb_vfs_defaults(PbVfsConfig *cfg);

/* Apply configuration. Passing NULL applies defaults. Thread-safe. */
void pb_vfs_init(const PbVfsConfig *cfg);

/* Drop configuration, close the asset log and invalidate cached state. */
void pb_vfs_shutdown(void);

/*
 * Check that path is a relative path without "..", absolute prefixes, drive
 * prefixes, colons or control characters. Returns 1 when safe, 0 otherwise.
 */
int pb_vfs_is_relative_safe(const char *path);

/* Normalize a safe relative path to forward slashes. Returns 1 on success. */
int pb_vfs_normalize_relative(const char *path, char *out, size_t out_size);

/* Return 1 when the offline mods overlay is currently allowed. */
int pb_vfs_is_mods_enabled(void);

/*
 * Resolve a safe relative path to a filesystem path. mods/<relative> wins when
 * the overlay is enabled; otherwise extracted/assets/<relative> then
 * extracted/<relative> is used read-only. Never writes below extracted/.
 * Returns PB_VFS_OK, PB_VFS_DENIED or PB_VFS_NOT_FOUND.
 */
int pb_vfs_resolve(const char *relative_path, char *out_path, size_t out_size,
                   PbVfsSource *out_source, int *out_used_mods);

/* Open a read-only FILE stream. Returns NULL on rejection or missing file. */
FILE *pb_vfs_open_read(const char *relative_path, PbVfsSource *out_source, int *out_status);

/* Asset-oriented operations backing the AAssetManager/AAsset shim. */
PbVfsAsset *pb_vfs_asset_open(const char *relative_path, int *out_status);
void pb_vfs_asset_close(PbVfsAsset *asset);
int64_t pb_vfs_asset_read(PbVfsAsset *asset, void *buffer, size_t count);
int64_t pb_vfs_asset_seek64(PbVfsAsset *asset, int64_t offset, int whence);
int pb_vfs_asset_fd64(PbVfsAsset *asset, int64_t *out_start, int64_t *out_length);

#ifdef __cplusplus
}
#endif

#endif /* PAYMEBACK_VFS_H */
