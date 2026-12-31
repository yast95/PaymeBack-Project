#include "shim_log.h"
#include "vfs.h"

#include <stdint.h>

/*
 * Offline virtual filesystem overlay.
 *
 * analysis/deps.txt lists exactly two open-style asset symbols:
 *   AAssetManager_open
 *   AAsset_openFileDescriptor64
 * They are the only symbols bound here. Resolution always checks
 * mods/<relative_path> first when the overlay is enabled (offline and no
 * account services active), then falls back to extracted/ read-only. Paths
 * containing "..", absolute prefixes, drive prefixes or colons are rejected.
 * Every safe access is logged to paymeback_assets.log when log_assets=1.
 */

/* Satisfies deps.txt UND symbol: AAssetManager_open (libandroid, vfs). */
static void *pb_AAssetManager_open(void *manager, const char *filename, int mode)
{
    int status = PB_VFS_OK;
    (void)manager;
    (void)mode; /* Assets are always opened read-only. */
    return (void *)pb_vfs_asset_open(filename, &status);
}

/* Satisfies deps.txt UND symbol: AAsset_openFileDescriptor64 (libandroid, vfs). */
static int pb_AAsset_openFileDescriptor64(void *asset, int64_t *out_start, int64_t *out_length)
{
    return pb_vfs_asset_fd64((PbVfsAsset *)asset, out_start, out_length);
}

const PbShimSymbol pb_shim_vfs_symbols[] = {
    PB_SHIM_SYMBOL("AAssetManager_open", pb_AAssetManager_open),
    PB_SHIM_SYMBOL("AAsset_openFileDescriptor64", pb_AAsset_openFileDescriptor64)
};

const size_t pb_shim_vfs_symbol_count =
    sizeof(pb_shim_vfs_symbols) / sizeof(pb_shim_vfs_symbols[0]);
