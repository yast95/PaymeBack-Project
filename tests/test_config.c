#include "config.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static int g_failures = 0;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            g_failures += 1;                                                   \
        }                                                                      \
    } while (0)

static int write_text_file(const char *path, const char *content)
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

static int make_temp_path(char *out, size_t out_size, const char *suffix)
{
#ifdef _WIN32
    char temp_dir[MAX_PATH];
    DWORD length = GetTempPathA((DWORD)sizeof(temp_dir), temp_dir);
    if (length == 0 || length >= sizeof(temp_dir)) {
        return 0;
    }
    if (snprintf(out, out_size, "%spaymeback_test_config_%lu_%s", temp_dir,
                 (unsigned long)GetCurrentProcessId(), suffix) >= (int)out_size) {
        return 0;
    }
    return 1;
#else
    return snprintf(out, out_size, "/tmp/paymeback_test_config_%s", suffix) < (int)out_size;
#endif
}

static void remove_file_if_exists(const char *path)
{
    if (path != NULL && path[0] != '\0') {
        (void)remove(path);
    }
}

static void test_defaults(void)
{
    PbConfig cfg;
    memset(&cfg, 0xAA, sizeof(cfg));
    pb_config_defaults(&cfg);
    CHECK(cfg.width == 1920);
    CHECK(cfg.height == 1080);
    CHECK(cfg.borderless == 0);
    CHECK(cfg.swap_interval == 1);
    CHECK(cfg.sharpen == 0);
    CHECK(fabs(cfg.contrast - 1.0) < 1e-9);
    CHECK(cfg.log_assets == 0);
    CHECK(cfg.online_mode == 0);
    CHECK(cfg.account_active == 0);
    CHECK(strcmp(cfg.backend, "auto") == 0);
    CHECK(cfg.warnings == 0);
    CHECK(cfg.warning[0] == '\0');
}

static void test_missing_file(void)
{
    PbConfig cfg;
    char missing_path[512];
    CHECK(make_temp_path(missing_path, sizeof(missing_path), "missing.ini"));
    remove_file_if_exists(missing_path);
    CHECK(pb_config_load(missing_path, &cfg) == -1);
    CHECK(cfg.width == 1920);
    CHECK(cfg.height == 1080);
    CHECK(cfg.warnings == 1);
    CHECK(strstr(cfg.warning, "defaults") != NULL);
}

static void test_shipped_default_ini(void)
{
    PbConfig cfg;
    CHECK(pb_config_load(PB_SOURCE_DIR "/paymeback.ini", &cfg) == 0);
    CHECK(cfg.width == 1920);
    CHECK(cfg.height == 1080);
    CHECK(cfg.borderless == 0);
    CHECK(cfg.swap_interval == 1);
    CHECK(cfg.sharpen == 0);
    CHECK(fabs(cfg.contrast - 1.0) < 1e-9);
    CHECK(cfg.log_assets == 0);
    CHECK(cfg.warnings == 0);
    CHECK(strcmp(cfg.backend, "auto") == 0);
}

static void test_valid_values_and_optional_keys(void)
{
    char path[512];
    PbConfig cfg;
    CHECK(make_temp_path(path, sizeof(path), "valid.ini"));
    CHECK(write_text_file(path,
                          "# comment\r\n"
                          "width = \"1280\"\r\n"
                          "height=720\r\n"
                          "borderless=1\r\n"
                          "swap_interval=0\r\n"
                          "sharpen=2\r\n"
                          "contrast=1.25\r\n"
                          "log_assets=1\r\n"
                          "online_mode=0\r\n"
                          "account_active=0\r\n"
                          "backend='unavailable'\r\n"
                          "unknown_key=ignored\r\n"));
    CHECK(pb_config_load(path, &cfg) == 0);
    CHECK(cfg.warnings == 0);
    CHECK(cfg.width == 1280);
    CHECK(cfg.height == 720);
    CHECK(cfg.borderless == 1);
    CHECK(cfg.swap_interval == 0);
    CHECK(cfg.sharpen == 2);
    CHECK(fabs(cfg.contrast - 1.25) < 1e-9);
    CHECK(cfg.log_assets == 1);
    CHECK(cfg.online_mode == 0);
    CHECK(cfg.account_active == 0);
    CHECK(strcmp(cfg.backend, "unavailable") == 0);
    remove_file_if_exists(path);
}

static void test_bounds_clamping(void)
{
    char path[512];
    PbConfig cfg;
    CHECK(make_temp_path(path, sizeof(path), "clamp_high.ini"));
    CHECK(write_text_file(path,
                          "width=99999\n"
                          "height=99999\n"
                          "borderless=7\n"
                          "swap_interval=99\n"
                          "sharpen=99\n"
                          "contrast=100.0\n"
                          "log_assets=7\n"
                          "online_mode=5\n"
                          "account_active=-2\n"));
    CHECK(pb_config_load(path, &cfg) == 0);
    CHECK(cfg.width == PB_CONFIG_MAX_WIDTH);
    CHECK(cfg.height == PB_CONFIG_MAX_HEIGHT);
    CHECK(cfg.borderless == 1);
    CHECK(cfg.swap_interval == PB_CONFIG_MAX_SWAP_INTERVAL);
    CHECK(cfg.sharpen == PB_CONFIG_MAX_SHARPEN);
    CHECK(fabs(cfg.contrast - PB_CONFIG_MAX_CONTRAST) < 1e-9);
    CHECK(cfg.log_assets == 1);
    CHECK(cfg.online_mode == 1);
    CHECK(cfg.account_active == 0);
    CHECK(cfg.warnings == 9);
    CHECK(strstr(cfg.warning, "clamped") != NULL);
    remove_file_if_exists(path);

    CHECK(make_temp_path(path, sizeof(path), "clamp_low.ini"));
    CHECK(write_text_file(path,
                          "width=1\n"
                          "height=-20\n"
                          "borderless=-1\n"
                          "swap_interval=-4\n"
                          "sharpen=-1\n"
                          "contrast=-5.0\n"
                          "log_assets=-1\n"));
    CHECK(pb_config_load(path, &cfg) == 0);
    CHECK(cfg.width == PB_CONFIG_MIN_WIDTH);
    CHECK(cfg.height == PB_CONFIG_MIN_HEIGHT);
    CHECK(cfg.borderless == 0);
    CHECK(cfg.swap_interval == PB_CONFIG_MIN_SWAP_INTERVAL);
    CHECK(cfg.sharpen == PB_CONFIG_MIN_SHARPEN);
    CHECK(fabs(cfg.contrast - PB_CONFIG_MIN_CONTRAST) < 1e-9);
    CHECK(cfg.log_assets == 0);
    CHECK(cfg.warnings == 7);
    remove_file_if_exists(path);
}

static void test_invalid_values_keep_defaults(void)
{
    char path[512];
    PbConfig cfg;
    CHECK(make_temp_path(path, sizeof(path), "invalid.ini"));
    CHECK(write_text_file(path,
                          "width=not-a-number\n"
                          "height=800\n"
                          "contrast=nan\n"
                          "swap_interval=2x\n"
                          "backend=bad name\n"
                          "line_without_equals\n"
                          "   # indented comment\n"
                          "; semicolon comment\n"));
    CHECK(pb_config_load(path, &cfg) == 0);
    CHECK(cfg.width == PB_CONFIG_DEFAULT_WIDTH);
    CHECK(cfg.height == 800);
    CHECK(fabs(cfg.contrast - PB_CONFIG_DEFAULT_CONTRAST) < 1e-9);
    CHECK(cfg.swap_interval == PB_CONFIG_DEFAULT_SWAP_INTERVAL);
    CHECK(strcmp(cfg.backend, "auto") == 0);
    CHECK(cfg.warnings == 5);
    CHECK(strstr(cfg.warning, "invalid") != NULL);
    remove_file_if_exists(path);

    pb_config_defaults(&cfg);
    CHECK(pb_config_parse_line("# comment", &cfg) == 0);
    CHECK(pb_config_parse_line("unknown=1", &cfg) == 0);
    CHECK(pb_config_parse_line("width=1000", &cfg) == 1);
    CHECK(cfg.width == 1000);
    CHECK(pb_config_parse_line("width=oops", &cfg) == -1);
    CHECK(cfg.width == 1000);
    CHECK(pb_config_parse_line("width=10", &cfg) == 1);
    CHECK(cfg.width == PB_CONFIG_MIN_WIDTH);
    CHECK(cfg.warnings == 2);
}

static void test_utf8_bom(void)
{
    char path[512];
    PbConfig cfg;
    CHECK(make_temp_path(path, sizeof(path), "bom.ini"));
    CHECK(write_text_file(path, "\xEF\xBB\xBFwidth=1600\nheight=900\n"));
    CHECK(pb_config_load(path, &cfg) == 0);
    CHECK(cfg.width == 1600);
    CHECK(cfg.height == 900);
    CHECK(cfg.warnings == 0);
    remove_file_if_exists(path);
}

int main(void)
{
    test_defaults();
    test_missing_file();
    test_shipped_default_ini();
    test_valid_values_and_optional_keys();
    test_bounds_clamping();
    test_invalid_values_keep_defaults();
    test_utf8_bom();

    if (g_failures != 0) {
        fprintf(stderr, "test_config: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_config: all checks passed\n");
    return 0;
}
