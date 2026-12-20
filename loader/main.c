#include "backend.h"
#include "config.h"
#include "shim_log.h"
#include "vfs.h"

#include <ctype.h>
#include <direct.h>
#include <errno.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Explicit symbol tables exported by each shim module. */
extern const PbShimSymbol pb_shim_log_symbols[];
extern const size_t pb_shim_log_symbol_count;
extern const PbShimSymbol pb_shim_jni_symbols[];
extern const size_t pb_shim_jni_symbol_count;
extern const PbShimSymbol pb_shim_android_symbols[];
extern const size_t pb_shim_android_symbol_count;
extern const PbShimSymbol pb_shim_vfs_symbols[];
extern const size_t pb_shim_vfs_symbol_count;

/* Auto-generated table emitted by tools/parse_deps.py --emit-trampolines. */
extern const PbShimSymbol pb_shim_missing_symbols[];
extern const size_t pb_shim_missing_symbol_count;
extern void pb_missing_log_data_symbols(void);

static int pb_env_truthy(const char *name)
{
    const char *value = getenv(name);
    if (value == NULL || value[0] == '\0') {
        return 0;
    }
    if (value[0] == '1' || value[0] == 'y' || value[0] == 'Y' ||
        value[0] == 't' || value[0] == 'T') {
        return 1;
    }
    return 0;
}

static void pb_join_path(char *out, size_t out_size, const char *left, const char *right)
{
    size_t length = 0;
    if (left == NULL || left[0] == '\0' || strcmp(left, ".") == 0) {
        snprintf(out, out_size, "%s", right);
        return;
    }
    length = strlen(left);
    if (left[length - 1] == '/' || left[length - 1] == '\\') {
        snprintf(out, out_size, "%s%s", left, right);
    } else {
        snprintf(out, out_size, "%s/%s", left, right);
    }
}

static void pb_log_config_summary(const PbConfig *cfg, int loaded)
{
    pb_log_write("CONFIG", "[CONFIG] file=%s loaded=%s warnings=%d",
                 PB_CONFIG_PATH, loaded == 0 ? "yes" : "no", cfg->warnings);
    if (cfg->warnings > 0 && cfg->warning[0] != '\0') {
        pb_log_write("CONFIG", "[CONFIG] first warning: %s", cfg->warning);
    }
    pb_log_write("CONFIG",
                 "[CONFIG] width=%d height=%d borderless=%d swap_interval=%d sharpen=%d "
                 "contrast=%.2f log_assets=%d",
                 cfg->width, cfg->height, cfg->borderless, cfg->swap_interval,
                 cfg->sharpen, cfg->contrast, cfg->log_assets);
}

static size_t pb_register_table(const char *module_name, const PbShimSymbol *symbols, size_t count)
{
    size_t valid = 0;
    size_t index = 0;

    for (index = 0; index < count; ++index) {
        if (symbols[index].name != NULL && symbols[index].address != NULL) {
            valid += 1;
        }
    }
    pb_log_write("SHIM", "[SHIM] module=%s symbols=%zu", module_name, valid);
    return valid;
}

static int pb_directory_exists(const char *path)
{
    struct _stat64 info;
    if (_stat64(path, &info) != 0) {
        return 0;
    }
    return (info.st_mode & _S_IFDIR) ? 1 : 0;
}

static int pb_count_so_files(const char *directory)
{
    char pattern[1024];
    struct _finddata64i32_t entry;
    intptr_t handle = -1;
    int count = 0;

    if (snprintf(pattern, sizeof(pattern), "%s/*.so", directory) >= (int)sizeof(pattern)) {
        return 0;
    }
    handle = _findfirst64i32(pattern, &entry);
    if (handle == -1) {
        return 0;
    }
    do {
        if ((entry.attrib & _A_SUBDIR) == 0) {
            count += 1;
        }
    } while (_findnext64i32(handle, &entry) == 0);
    _findclose(handle);
    return count;
}

static int pb_load_local_libraries(const PbTranslationBackend *backend, const char *lib_dir,
                                   int *out_total, int *out_loaded)
{
    char pattern[1024];
    struct _finddata64i32_t entry;
    intptr_t handle = -1;
    char error[512];

    *out_total = 0;
    *out_loaded = 0;
    if (snprintf(pattern, sizeof(pattern), "%s/*.so", lib_dir) >= (int)sizeof(pattern)) {
        return -1;
    }
    handle = _findfirst64i32(pattern, &entry);
    if (handle == -1) {
        return 0;
    }
    do {
        char full_path[1536];
        if ((entry.attrib & _A_SUBDIR) != 0) {
            continue;
        }
        *out_total += 1;
        pb_join_path(full_path, sizeof(full_path), lib_dir, entry.name);
        error[0] = '\0';
        if (backend->load_library != NULL &&
            backend->load_library(full_path, error, sizeof(error)) == 0) {
            *out_loaded += 1;
        } else {
            pb_log_write("BACKEND", "[BACKEND] failed to load library #%d: %s",
                         *out_total,
                         error[0] != '\0' ? error : "backend rejected the library");
        }
    } while (_findnext64i32(handle, &entry) == 0);
    _findclose(handle);
    return 0;
}

int main(int argc, char **argv)
{
    PbConfig config;
    PbVfsConfig vfs_config;
    const PbTranslationBackend *backend = NULL;
    char root[1024];
    char lib_dir[1200];
    char error[512];
    int config_status = 0;
    int online_mode = 0;
    int account_active = 0;
    int lib_count = 0;
    int loaded_count = 0;
    int exit_code = 0;
    size_t implemented = 0;
    size_t index = 0;

    (void)argc;
    (void)argv;

    config_status = pb_config_load(PB_CONFIG_PATH, &config);
    pb_log_init("paymeback.log");

    pb_log_write("INIT", "[INIT] paymeback loader starting");
    pb_log_write("INIT", "[INIT] logging ready stderr=1 file=%s", pb_log_path());
    pb_log_config_summary(&config, config_status);

    online_mode = config.online_mode || pb_env_truthy("PAYMEBACK_ONLINE");
    account_active = config.account_active || pb_env_truthy("PAYMEBACK_ACCOUNT_ACTIVE");

    root[0] = '\0';
    if (getenv("PAYMEBACK_ROOT") != NULL && getenv("PAYMEBACK_ROOT")[0] != '\0') {
        snprintf(root, sizeof(root), "%s", getenv("PAYMEBACK_ROOT"));
    } else if (_getcwd(root, (int)sizeof(root)) == NULL) {
        snprintf(root, sizeof(root), ".");
    }

    pb_vfs_defaults(&vfs_config);
    snprintf(vfs_config.root, sizeof(vfs_config.root), "%s", root);
    vfs_config.log_assets = config.log_assets;
    vfs_config.online_mode = online_mode;
    vfs_config.account_active = account_active;
    pb_vfs_init(&vfs_config);

    pb_log_write("NET", "[NET] online_mode=%d account_active=%d", online_mode, account_active);
    if (!pb_vfs_is_mods_enabled()) {
        pb_log_write("VFS", "[VFS] mods/ overlay bypassed because online or account services are active");
    } else {
        pb_log_write("VFS", "[VFS] mods/ overlay enabled (offline, extracted/ stays read-only)");
    }
    pb_log_write("VFS", "[VFS] asset_access_log=%s log_assets=%d",
                 vfs_config.assets_log_path, config.log_assets);

    implemented += pb_register_table("shim_log", pb_shim_log_symbols, pb_shim_log_symbol_count);
    implemented += pb_register_table("shim_jni", pb_shim_jni_symbols, pb_shim_jni_symbol_count);
    implemented += pb_register_table("shim_android", pb_shim_android_symbols, pb_shim_android_symbol_count);
    implemented += pb_register_table("shim_vfs", pb_shim_vfs_symbols, pb_shim_vfs_symbol_count);

    for (index = 0; index < pb_shim_missing_symbol_count; ++index) {
        if (pb_shim_missing_symbols[index].name == NULL ||
            pb_shim_missing_symbols[index].address == NULL) {
            pb_log_write("SHIM", "[SHIM] warning: invalid trampoline entry at index %zu", index);
        }
    }
    pb_log_write("SHIM", "[SHIM] registered %zu missing-symbol trampolines", pb_shim_missing_symbol_count);
    pb_log_write("SHIM", "[SHIM] registered %zu implemented shim symbols", implemented);
    pb_missing_log_data_symbols();

    {
        const char *requested_backend = config.backend;
        if (getenv("PAYMEBACK_BACKEND") != NULL && getenv("PAYMEBACK_BACKEND")[0] != '\0') {
            requested_backend = getenv("PAYMEBACK_BACKEND");
        }
        error[0] = '\0';
        backend = pb_backend_select(requested_backend, error, sizeof(error));
        if (backend == NULL) {
            pb_log_write("BACKEND", "[BACKEND] configuration error: %s; falling back to unavailable",
                         error[0] != '\0' ? error : "unknown backend");
            backend = pb_backend_select("unavailable", NULL, 0);
        }
        pb_log_write("BACKEND", "[BACKEND] configured=%s selected=%s version=%s available=%d",
                     requested_backend, backend->name, backend->version, backend->available);
    }

    pb_join_path(lib_dir, sizeof(lib_dir), root, "extracted/arm64/lib/arm64-v8a");
    if (!pb_directory_exists(lib_dir)) {
        pb_log_write("EXTRACT",
                     "[EXTRACT] missing directory %s. Run scripts/extract_local.ps1 "
                     "-XapkPath <path-to-local-xapk> before launching paymeback.exe.",
                     lib_dir);
        pb_log_write("EXIT", "[EXIT] clean exit: extraction required");
        exit_code = 0;
        goto cleanup;
    }

    lib_count = pb_count_so_files(lib_dir);
    if (lib_count <= 0) {
        pb_log_write("EXTRACT",
                     "[EXTRACT] no arm64-v8a libraries found in %s. Re-run "
                     "scripts/extract_local.ps1 -XapkPath <path-to-local-xapk>.",
                     lib_dir);
        pb_log_write("EXIT", "[EXIT] clean exit: extraction required");
        exit_code = 0;
        goto cleanup;
    }
    pb_log_write("EXTRACT", "[EXTRACT] found %d local arm64-v8a libraries in %s", lib_count, lib_dir);

    error[0] = '\0';
    if (backend->init == NULL || backend->init(error, sizeof(error)) != 0) {
        pb_log_write("BACKEND", "[BACKEND] cannot load local libraries: %s",
                     error[0] != '\0' ? error : "backend initialization failed");
        pb_log_write("EXIT", "[EXIT] clean exit: ARM64 translation backend unavailable");
        exit_code = 2;
        goto cleanup;
    }

    if (pb_load_local_libraries(backend, lib_dir, &lib_count, &loaded_count) != 0) {
        pb_log_write("BACKEND", "[BACKEND] library enumeration failed");
        exit_code = 2;
        goto cleanup;
    }
    pb_log_write("BACKEND", "[BACKEND] loaded %d of %d local arm64-v8a libraries",
                 loaded_count, lib_count);
    pb_log_write("EXIT", "[EXIT] bootstrap complete");
    exit_code = 0;

cleanup:
    if (backend != NULL && backend->shutdown != NULL) {
        backend->shutdown();
    }
    pb_vfs_shutdown();
    pb_log_write("EXIT", "[EXIT] diagnostics flushed");
    pb_log_shutdown();
    return exit_code;
}
