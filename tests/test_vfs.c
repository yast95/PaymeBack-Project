#include "vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_failures = 0;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            g_failures += 1;                                                   \
        }                                                                      \
    } while (0)

static int write_file(const char *path, const char *content)
{
    FILE *stream = fopen(path, "wb");
    size_t length = strlen(content);
    if (stream == NULL) {
        return 0;
    }
    if (fwrite(content, 1, length, stream) != length) {
        fclose(stream);
        return 0;
    }
    fclose(stream);
    return 1;
}

static int read_file(const char *path, char *out, size_t out_size)
{
    FILE *stream = fopen(path, "rb");
    size_t got = 0;
    if (stream == NULL || out_size == 0) {
        if (stream != NULL) {
            fclose(stream);
        }
        return 0;
    }
    got = fread(out, 1, out_size - 1, stream);
    out[got] = '\0';
    fclose(stream);
    return 1;
}

static void make_dir(const char *path)
{
#ifdef _WIN32
    (void)_mkdir(path);
#else
    (void)mkdir(path, 0700);
#endif
}

static void remove_file_if_exists(const char *path)
{
    if (path != NULL && path[0] != '\0') {
        (void)remove(path);
    }
}

static void test_safety_checks(void)
{
    CHECK(pb_vfs_is_relative_safe("Data/file.txt") == 1);
    CHECK(pb_vfs_is_relative_safe("Data/sub/./file.txt") == 1);
    CHECK(pb_vfs_is_relative_safe("./Data/a.txt") == 1);
    CHECK(pb_vfs_is_relative_safe("Data\\a.txt") == 1);
    CHECK(pb_vfs_is_relative_safe(NULL) == 0);
    CHECK(pb_vfs_is_relative_safe("") == 0);
    CHECK(pb_vfs_is_relative_safe(".") == 0);
    CHECK(pb_vfs_is_relative_safe("..") == 0);
    CHECK(pb_vfs_is_relative_safe("../secret.txt") == 0);
    CHECK(pb_vfs_is_relative_safe("Data/../../secret.txt") == 0);
    CHECK(pb_vfs_is_relative_safe("Data/..") == 0);
    CHECK(pb_vfs_is_relative_safe(".. /secret.txt") == 0);
    CHECK(pb_vfs_is_relative_safe(".../secret.txt") == 0);
    CHECK(pb_vfs_is_relative_safe("/absolute/path") == 0);
    CHECK(pb_vfs_is_relative_safe("\\absolute\\path") == 0);
    CHECK(pb_vfs_is_relative_safe("C:\\Windows\\win.ini") == 0);
    CHECK(pb_vfs_is_relative_safe("C:relative/path") == 0);
    CHECK(pb_vfs_is_relative_safe("Data/a:b.txt") == 0);
    CHECK(pb_vfs_is_relative_safe("\\\\server\\share\\file") == 0);

    {
        char normalized[PB_VFS_PATH_MAX];
        CHECK(pb_vfs_normalize_relative("./Data//sub\\file.txt", normalized, sizeof(normalized)) == 1);
        CHECK(strcmp(normalized, "Data/sub/file.txt") == 0);
        CHECK(pb_vfs_normalize_relative("../Data/a.txt", normalized, sizeof(normalized)) == 0);
        CHECK(pb_vfs_normalize_relative("C:/Data/a.txt", normalized, sizeof(normalized)) == 0);
    }
}

static void test_mods_priority_fallback_and_log(void)
{
    PbVfsConfig cfg;
    const char *mods_content = "from-mods";
    const char *base_content = "from-extracted";
    char log_text[4096];
    char buffer[128];
    PbVfsSource source = PB_VFS_SOURCE_NONE;
    int status = PB_VFS_OK;
    int fd = -1;
    int64_t start = -1;
    int64_t length = -1;
    PbVfsAsset *asset = NULL;
    FILE *stream = NULL;

    CHECK(write_file("pb_test_mods/Data/a.txt", mods_content));
    CHECK(write_file("pb_test_mods/Data/mods_only.txt", "mods-only"));
    CHECK(write_file("pb_test_extracted/assets/Data/a.txt", base_content));
    CHECK(write_file("pb_test_extracted/assets/Data/only.txt", "only-extracted"));
    CHECK(write_file("pb_test_extracted/Data/direct.txt", "direct-extracted"));

    pb_vfs_defaults(&cfg);
    snprintf(cfg.root, sizeof(cfg.root), ".");
    snprintf(cfg.mods_dir, sizeof(cfg.mods_dir), "pb_test_mods");
    snprintf(cfg.extracted_dir, sizeof(cfg.extracted_dir), "pb_test_extracted");
    snprintf(cfg.assets_log_path, sizeof(cfg.assets_log_path), "pb_test_vfs_assets.log");
    cfg.log_assets = 1;
    cfg.online_mode = 0;
    cfg.account_active = 0;
    remove_file_if_exists("pb_test_vfs_assets.log");
    pb_vfs_init(&cfg);

    CHECK(pb_vfs_is_mods_enabled() == 1);

    /* mods/ wins over extracted/assets/ while extracted/ is never modified. */
    stream = pb_vfs_open_read("Data/a.txt", &source, &status);
    CHECK(stream != NULL);
    CHECK(status == PB_VFS_OK);
    CHECK(source == PB_VFS_SOURCE_MODS);
    if (stream != NULL) {
        memset(buffer, 0, sizeof(buffer));
        CHECK(fread(buffer, 1, sizeof(buffer) - 1, stream) == strlen(mods_content));
        CHECK(strcmp(buffer, mods_content) == 0);
        fclose(stream);
    }
    CHECK(read_file("pb_test_extracted/assets/Data/a.txt", buffer, sizeof(buffer)));
    CHECK(strcmp(buffer, base_content) == 0);

    /* Fallback to extracted/assets/<relative> read-only. */
    stream = pb_vfs_open_read("Data/only.txt", &source, &status);
    CHECK(stream != NULL);
    CHECK(source == PB_VFS_SOURCE_EXTRACTED);
    if (stream != NULL) {
        memset(buffer, 0, sizeof(buffer));
        CHECK(fread(buffer, 1, sizeof(buffer) - 1, stream) == strlen("only-extracted"));
        CHECK(strcmp(buffer, "only-extracted") == 0);
        fclose(stream);
    }
    CHECK(read_file("pb_test_extracted/assets/Data/only.txt", buffer, sizeof(buffer)));
    CHECK(strcmp(buffer, "only-extracted") == 0);

    /* Direct path below extracted/ is also a read-only fallback. */
    stream = pb_vfs_open_read("Data/direct.txt", &source, &status);
    CHECK(stream != NULL);
    CHECK(source == PB_VFS_SOURCE_EXTRACTED);
    if (stream != NULL) {
        fclose(stream);
    }

    /* A normalized relative path still selects mods/. */
    stream = pb_vfs_open_read("./Data//mods_only.txt", &source, &status);
    CHECK(stream != NULL);
    CHECK(source == PB_VFS_SOURCE_MODS);
    if (stream != NULL) {
        fclose(stream);
    }

    /* Traversal and absolute paths are rejected and never logged as accesses. */
    CHECK(pb_vfs_open_read("../pb_test_extracted/assets/Data/only.txt", &source, &status) == NULL);
    CHECK(status == PB_VFS_DENIED);
    CHECK(pb_vfs_open_read("Data/../../pb_test_extracted/Data/direct.txt", &source, &status) == NULL);
    CHECK(status == PB_VFS_DENIED);
    CHECK(pb_vfs_open_read("/etc/passwd", &source, &status) == NULL);
    CHECK(status == PB_VFS_DENIED);
    CHECK(pb_vfs_open_read("C:\\Windows\\win.ini", &source, &status) == NULL);
    CHECK(status == PB_VFS_DENIED);
    CHECK(pb_vfs_open_read("C:relative.txt", &source, &status) == NULL);
    CHECK(status == PB_VFS_DENIED);
    CHECK(pb_vfs_open_read("\\\\server\\share\\x", &source, &status) == NULL);
    CHECK(status == PB_VFS_DENIED);

    /* Missing file inside allowed roots reports not found. */
    CHECK(pb_vfs_open_read("Data/missing.txt", &source, &status) == NULL);
    CHECK(status == PB_VFS_NOT_FOUND);

    /* Asset-style operations: open, size, read, seek, fd, close. */
    asset = pb_vfs_asset_open("Data/a.txt", &status);
    CHECK(asset != NULL);
    CHECK(status == PB_VFS_OK);
    if (asset != NULL) {
        CHECK(asset->source == PB_VFS_SOURCE_MODS);
        CHECK(asset->size == (int64_t)strlen(mods_content));
        memset(buffer, 0, sizeof(buffer));
        CHECK(pb_vfs_asset_read(asset, buffer, 4) == 4);
        CHECK(memcmp(buffer, "from", 4) == 0);
        CHECK(pb_vfs_asset_seek64(asset, 4, SEEK_SET) == 4);
        memset(buffer, 0, sizeof(buffer));
        CHECK(pb_vfs_asset_read(asset, buffer, sizeof(buffer) - 1) == 5);
        CHECK(strcmp(buffer, "-mods") == 0);
        fd = pb_vfs_asset_fd64(asset, &start, &length);
        CHECK(fd >= 0);
        CHECK(start == 0);
        CHECK(length == (int64_t)strlen(mods_content));
        if (fd >= 0) {
#ifdef _WIN32
            _close(fd);
#else
            close(fd);
#endif
        }
        pb_vfs_asset_close(asset);
        CHECK(pb_vfs_asset_open("../../etc/passwd", &status) == NULL);
        CHECK(status == PB_VFS_DENIED);
    }

    /* log_assets=1 wrote accessed relative paths to the asset log. */
    CHECK(read_file("pb_test_vfs_assets.log", log_text, sizeof(log_text)));
    CHECK(strstr(log_text, "MODS Data/a.txt") != NULL);
    CHECK(strstr(log_text, "EXTRACTED Data/only.txt") != NULL);
    CHECK(strstr(log_text, "EXTRACTED Data/direct.txt") != NULL);
    CHECK(strstr(log_text, "MISS Data/missing.txt") != NULL);
    CHECK(strstr(log_text, "../pb_test_extracted") == NULL);
    CHECK(strstr(log_text, "C:\\Windows") == NULL);

    /* Online mode bypasses mods/ and falls back to extracted/ read-only. */
    cfg.online_mode = 1;
    pb_vfs_init(&cfg);
    CHECK(pb_vfs_is_mods_enabled() == 0);
    stream = pb_vfs_open_read("Data/a.txt", &source, &status);
    CHECK(stream != NULL);
    CHECK(source == PB_VFS_SOURCE_EXTRACTED);
    if (stream != NULL) {
        memset(buffer, 0, sizeof(buffer));
        CHECK(fread(buffer, 1, sizeof(buffer) - 1, stream) == strlen(base_content));
        CHECK(strcmp(buffer, base_content) == 0);
        fclose(stream);
    }
    CHECK(pb_vfs_open_read("Data/mods_only.txt", &source, &status) == NULL);
    CHECK(status == PB_VFS_NOT_FOUND);

    /* Account services active also bypasses mods/. */
    cfg.online_mode = 0;
    cfg.account_active = 1;
    pb_vfs_init(&cfg);
    CHECK(pb_vfs_is_mods_enabled() == 0);
    stream = pb_vfs_open_read("Data/a.txt", &source, &status);
    CHECK(stream != NULL);
    CHECK(source == PB_VFS_SOURCE_EXTRACTED);
    if (stream != NULL) {
        memset(buffer, 0, sizeof(buffer));
        CHECK(fread(buffer, 1, sizeof(buffer) - 1, stream) == strlen(base_content));
        CHECK(strcmp(buffer, base_content) == 0);
        fclose(stream);
    }
    CHECK(pb_vfs_open_read("Data/mods_only.txt", &source, &status) == NULL);
    CHECK(status == PB_VFS_NOT_FOUND);

    /* Back offline, mods/ is used again and log_assets=0 writes no log. */
    cfg.account_active = 0;
    cfg.log_assets = 0;
    snprintf(cfg.assets_log_path, sizeof(cfg.assets_log_path), "pb_test_vfs_no_log.log");
    remove_file_if_exists("pb_test_vfs_no_log.log");
    pb_vfs_init(&cfg);
    CHECK(pb_vfs_is_mods_enabled() == 1);
    stream = pb_vfs_open_read("Data/a.txt", &source, &status);
    CHECK(stream != NULL);
    CHECK(source == PB_VFS_SOURCE_MODS);
    if (stream != NULL) {
        fclose(stream);
    }
    CHECK(GetFileAttributesA("pb_test_vfs_no_log.log") == INVALID_FILE_ATTRIBUTES);

    pb_vfs_shutdown();
}

static void cleanup_tree(void)
{
    remove_file_if_exists("pb_test_mods/Data/a.txt");
    remove_file_if_exists("pb_test_mods/Data/mods_only.txt");
    remove_file_if_exists("pb_test_extracted/assets/Data/a.txt");
    remove_file_if_exists("pb_test_extracted/assets/Data/only.txt");
    remove_file_if_exists("pb_test_extracted/Data/direct.txt");
    remove_file_if_exists("pb_test_vfs_assets.log");
    remove_file_if_exists("pb_test_vfs_no_log.log");
#ifdef _WIN32
    _rmdir("pb_test_mods/Data");
    _rmdir("pb_test_mods");
    _rmdir("pb_test_extracted/assets/Data");
    _rmdir("pb_test_extracted/assets");
    _rmdir("pb_test_extracted/Data");
    _rmdir("pb_test_extracted");
#else
    rmdir("pb_test_mods/Data");
    rmdir("pb_test_mods");
    rmdir("pb_test_extracted/assets/Data");
    rmdir("pb_test_extracted/assets");
    rmdir("pb_test_extracted/Data");
    rmdir("pb_test_extracted");
#endif
}

int main(void)
{
    cleanup_tree();
    make_dir("pb_test_mods");
    make_dir("pb_test_mods/Data");
    make_dir("pb_test_extracted");
    make_dir("pb_test_extracted/assets");
    make_dir("pb_test_extracted/assets/Data");
    make_dir("pb_test_extracted/Data");

    test_safety_checks();
    test_mods_priority_fallback_and_log();
    cleanup_tree();

    if (g_failures != 0) {
        fprintf(stderr, "test_vfs: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vfs: all checks passed\n");
    return 0;
}
