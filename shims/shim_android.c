#include "shim_log.h"
#include "vfs.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/*
 * libandroid lifecycle shim.
 *
 * Only symbols present as UND entries in analysis/deps.txt are exported:
 *   ALooper_* (7), AConfiguration_* (24), ANativeWindow_* (5),
 *   AAssetManager_fromJava, AAsset_close, AAsset_read, AAsset_seek64.
 * The two open-style AAsset symbols live in shims/shim_vfs.c because they are
 * the virtual filesystem overlay entry points.
 */

/* ------------------------------------------------------------------------- */
/* ALooper                                                                   */
/* ------------------------------------------------------------------------- */

#define PB_ALOOPER_POLL_WAKE (-1)
#define PB_ALOOPER_POLL_CALLBACK (-2)
#define PB_ALOOPER_POLL_TIMEOUT (-3)
#define PB_ALOOPER_POLL_ERROR (-4)

typedef struct PbALooper {
    volatile LONG references;
    volatile LONG prepared;
} PbALooper;

static PbALooper g_pb_looper = { 1, 0 };

/* Satisfies deps.txt UND symbol: ALooper_prepare (libandroid). */
static void *pb_ALooper_prepare(int options)
{
    (void)options;
    InterlockedExchange(&g_pb_looper.prepared, 1);
    return &g_pb_looper;
}

/* Satisfies deps.txt UND symbol: ALooper_forThread (libandroid). */
static void *pb_ALooper_forThread(void)
{
    return g_pb_looper.prepared ? &g_pb_looper : NULL;
}

/* Satisfies deps.txt UND symbol: ALooper_acquire (libandroid). */
static void pb_ALooper_acquire(void *looper)
{
    PbALooper *target = (PbALooper *)looper;
    if (target != NULL) {
        InterlockedIncrement(&target->references);
    }
}

/* Satisfies deps.txt UND symbol: ALooper_release (libandroid). */
static void pb_ALooper_release(void *looper)
{
    PbALooper *target = (PbALooper *)looper;
    if (target != NULL) {
        InterlockedDecrement(&target->references);
    }
}

/* Satisfies deps.txt UND symbol: ALooper_addFd (libandroid, neutral failure). */
static int pb_ALooper_addFd(void *looper, int fd, int ident, int events,
                            void *callback, void *data)
{
    (void)looper;
    (void)fd;
    (void)ident;
    (void)events;
    (void)callback;
    (void)data;
    return -1;
}

/* Satisfies deps.txt UND symbol: ALooper_removeFd (libandroid, neutral failure). */
static int pb_ALooper_removeFd(void *looper, int fd)
{
    (void)looper;
    (void)fd;
    return -1;
}

/* Satisfies deps.txt UND symbol: ALooper_pollOnce (libandroid, neutral timeout). */
static int pb_ALooper_pollOnce(int timeout_millis, int *out_fd, int *out_events, void **out_data)
{
    (void)timeout_millis;
    if (out_fd != NULL) {
        *out_fd = -1;
    }
    if (out_events != NULL) {
        *out_events = 0;
    }
    if (out_data != NULL) {
        *out_data = NULL;
    }
    /* The bootstrap loop has no registered descriptors, so report timeout. */
    return PB_ALOOPER_POLL_TIMEOUT;
}

/* ------------------------------------------------------------------------- */
/* AAssetManager / AAsset lifecycle                                          */
/* ------------------------------------------------------------------------- */

static int g_pb_dummy_asset_manager = 0;

/* Satisfies deps.txt UND symbol: AAssetManager_fromJava (libandroid). */
static void *pb_AAssetManager_fromJava(void *env, void *java_asset_manager)
{
    (void)env;
    (void)java_asset_manager;
    return &g_pb_dummy_asset_manager;
}

/* Satisfies deps.txt UND symbol: AAsset_close (libandroid). */
static void pb_AAsset_close(void *asset)
{
    pb_vfs_asset_close((PbVfsAsset *)asset);
}

/* Satisfies deps.txt UND symbol: AAsset_read (libandroid). */
static int pb_AAsset_read(void *asset, void *buffer, size_t count)
{
    int64_t result = pb_vfs_asset_read((PbVfsAsset *)asset, buffer, count);
    if (result < 0) {
        return -1;
    }
    if (result > (int64_t)INT_MAX) {
        return INT_MAX;
    }
    return (int)result;
}

/* Satisfies deps.txt UND symbol: AAsset_seek64 (libandroid). */
static int64_t pb_AAsset_seek64(void *asset, int64_t offset, int whence)
{
    return pb_vfs_asset_seek64((PbVfsAsset *)asset, offset, whence);
}

/* ------------------------------------------------------------------------- */
/* AConfiguration                                                            */
/* ------------------------------------------------------------------------- */

typedef struct PbAConfiguration {
    char language[2];
    char country[2];
    int density;
    int sdk_version;
} PbAConfiguration;

static PbAConfiguration *pb_configuration_new_internal(void)
{
    PbAConfiguration *config = (PbAConfiguration *)calloc(1, sizeof(*config));
    if (config == NULL) {
        return NULL;
    }
    config->language[0] = 'e';
    config->language[1] = 'n';
    config->country[0] = 'U';
    config->country[1] = 'S';
    config->density = 160;
    config->sdk_version = 29;
    return config;
}

/* Satisfies deps.txt UND symbol: AConfiguration_new (libandroid). */
static void *pb_AConfiguration_new(void)
{
    return pb_configuration_new_internal();
}

/* Satisfies deps.txt UND symbol: AConfiguration_delete (libandroid). */
static void pb_AConfiguration_delete(void *config)
{
    free(config);
}

/* Satisfies deps.txt UND symbol: AConfiguration_fromAssetManager (libandroid). */
static void *pb_AConfiguration_fromAssetManager(void *asset_manager)
{
    (void)asset_manager;
    return pb_configuration_new_internal();
}

/* Satisfies deps.txt UND symbol: AConfiguration_getLanguage (libandroid). */
static void pb_AConfiguration_getLanguage(const void *config, char *out_language)
{
    const PbAConfiguration *value = (const PbAConfiguration *)config;
    if (out_language == NULL) {
        return;
    }
    if (value != NULL) {
        out_language[0] = value->language[0];
        out_language[1] = value->language[1];
    } else {
        out_language[0] = 'e';
        out_language[1] = 'n';
    }
}

/* Satisfies deps.txt UND symbol: AConfiguration_getCountry (libandroid). */
static void pb_AConfiguration_getCountry(const void *config, char *out_country)
{
    const PbAConfiguration *value = (const PbAConfiguration *)config;
    if (out_country == NULL) {
        return;
    }
    if (value != NULL) {
        out_country[0] = value->country[0];
        out_country[1] = value->country[1];
    } else {
        out_country[0] = 'U';
        out_country[1] = 'S';
    }
}

/* Satisfies deps.txt UND symbol: AConfiguration_getDensity (libandroid). */
static int pb_AConfiguration_getDensity(const void *config)
{
    const PbAConfiguration *value = (const PbAConfiguration *)config;
    return (value != NULL) ? value->density : 160;
}

/* Satisfies deps.txt UND symbol: AConfiguration_getSdkVersion (libandroid). */
static int pb_AConfiguration_getSdkVersion(const void *config)
{
    const PbAConfiguration *value = (const PbAConfiguration *)config;
    return (value != NULL) ? value->sdk_version : 29;
}

/* Satisfies deps.txt UND symbol: AConfiguration_getKeyboard (libandroid). */
static int pb_AConfiguration_getKeyboard(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getKeysHidden (libandroid). */
static int pb_AConfiguration_getKeysHidden(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getMcc (libandroid). */
static int pb_AConfiguration_getMcc(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getMnc (libandroid). */
static int pb_AConfiguration_getMnc(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getNavHidden (libandroid). */
static int pb_AConfiguration_getNavHidden(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getNavigation (libandroid). */
static int pb_AConfiguration_getNavigation(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getOrientation (libandroid). */
static int pb_AConfiguration_getOrientation(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getScreenLong (libandroid). */
static int pb_AConfiguration_getScreenLong(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getScreenSize (libandroid). */
static int pb_AConfiguration_getScreenSize(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getTouchscreen (libandroid). */
static int pb_AConfiguration_getTouchscreen(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getUiModeNight (libandroid). */
static int pb_AConfiguration_getUiModeNight(const void *config) { (void)config; return 0; }

/* Satisfies deps.txt UND symbol: AConfiguration_getUiModeType (libandroid). */
static int pb_AConfiguration_getUiModeType(const void *config) { (void)config; return 0; }

/* ------------------------------------------------------------------------- */
/* ANativeWindow lifecycle                                                   */
/* ------------------------------------------------------------------------- */

/* Satisfies deps.txt UND symbol: ANativeWindow_fromSurface (libandroid). */
static void *pb_ANativeWindow_fromSurface(void *env, void *surface)
{
    (void)env;
    (void)surface;
    /* Surface-to-window translation is part of the rendering pass. */
    return NULL;
}

/* Satisfies deps.txt UND symbol: ANativeWindow_acquire (libandroid). */
static void pb_ANativeWindow_acquire(void *window)
{
    (void)window;
}

/* Satisfies deps.txt UND symbol: ANativeWindow_release (libandroid). */
static void pb_ANativeWindow_release(void *window)
{
    (void)window;
}

/* Satisfies deps.txt UND symbol: ANativeWindow_getWidth (libandroid). */
static int pb_ANativeWindow_getWidth(void *window)
{
    (void)window;
    return 0;
}

/* Satisfies deps.txt UND symbol: ANativeWindow_getHeight (libandroid). */
static int pb_ANativeWindow_getHeight(void *window)
{
    (void)window;
    return 0;
}

const PbShimSymbol pb_shim_android_symbols[] = {
    PB_SHIM_SYMBOL("AAssetManager_fromJava", pb_AAssetManager_fromJava),
    PB_SHIM_SYMBOL("AAsset_close", pb_AAsset_close),
    PB_SHIM_SYMBOL("AAsset_read", pb_AAsset_read),
    PB_SHIM_SYMBOL("AAsset_seek64", pb_AAsset_seek64),
    PB_SHIM_SYMBOL("AConfiguration_delete", pb_AConfiguration_delete),
    PB_SHIM_SYMBOL("AConfiguration_fromAssetManager", pb_AConfiguration_fromAssetManager),
    PB_SHIM_SYMBOL("AConfiguration_getCountry", pb_AConfiguration_getCountry),
    PB_SHIM_SYMBOL("AConfiguration_getDensity", pb_AConfiguration_getDensity),
    PB_SHIM_SYMBOL("AConfiguration_getKeyboard", pb_AConfiguration_getKeyboard),
    PB_SHIM_SYMBOL("AConfiguration_getKeysHidden", pb_AConfiguration_getKeysHidden),
    PB_SHIM_SYMBOL("AConfiguration_getLanguage", pb_AConfiguration_getLanguage),
    PB_SHIM_SYMBOL("AConfiguration_getMcc", pb_AConfiguration_getMcc),
    PB_SHIM_SYMBOL("AConfiguration_getMnc", pb_AConfiguration_getMnc),
    PB_SHIM_SYMBOL("AConfiguration_getNavHidden", pb_AConfiguration_getNavHidden),
    PB_SHIM_SYMBOL("AConfiguration_getNavigation", pb_AConfiguration_getNavigation),
    PB_SHIM_SYMBOL("AConfiguration_getOrientation", pb_AConfiguration_getOrientation),
    PB_SHIM_SYMBOL("AConfiguration_getScreenLong", pb_AConfiguration_getScreenLong),
    PB_SHIM_SYMBOL("AConfiguration_getScreenSize", pb_AConfiguration_getScreenSize),
    PB_SHIM_SYMBOL("AConfiguration_getSdkVersion", pb_AConfiguration_getSdkVersion),
    PB_SHIM_SYMBOL("AConfiguration_getTouchscreen", pb_AConfiguration_getTouchscreen),
    PB_SHIM_SYMBOL("AConfiguration_getUiModeNight", pb_AConfiguration_getUiModeNight),
    PB_SHIM_SYMBOL("AConfiguration_getUiModeType", pb_AConfiguration_getUiModeType),
    PB_SHIM_SYMBOL("AConfiguration_new", pb_AConfiguration_new),
    PB_SHIM_SYMBOL("ALooper_acquire", pb_ALooper_acquire),
    PB_SHIM_SYMBOL("ALooper_addFd", pb_ALooper_addFd),
    PB_SHIM_SYMBOL("ALooper_forThread", pb_ALooper_forThread),
    PB_SHIM_SYMBOL("ALooper_pollOnce", pb_ALooper_pollOnce),
    PB_SHIM_SYMBOL("ALooper_prepare", pb_ALooper_prepare),
    PB_SHIM_SYMBOL("ALooper_release", pb_ALooper_release),
    PB_SHIM_SYMBOL("ALooper_removeFd", pb_ALooper_removeFd),
    PB_SHIM_SYMBOL("ANativeWindow_acquire", pb_ANativeWindow_acquire),
    PB_SHIM_SYMBOL("ANativeWindow_fromSurface", pb_ANativeWindow_fromSurface),
    PB_SHIM_SYMBOL("ANativeWindow_getHeight", pb_ANativeWindow_getHeight),
    PB_SHIM_SYMBOL("ANativeWindow_getWidth", pb_ANativeWindow_getWidth),
    PB_SHIM_SYMBOL("ANativeWindow_release", pb_ANativeWindow_release)
};

const size_t pb_shim_android_symbol_count =
    sizeof(pb_shim_android_symbols) / sizeof(pb_shim_android_symbols[0]);
