#ifndef PAYMEBACK_CONFIG_H
#define PAYMEBACK_CONFIG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PB_CONFIG_PATH "paymeback.ini"
#define PB_CONFIG_BACKEND_MAX 32
#define PB_CONFIG_WARNING_MAX 256

/* Window and frame pacing bounds. Out-of-range values are clamped. */
#define PB_CONFIG_DEFAULT_WIDTH 1920
#define PB_CONFIG_MIN_WIDTH 640
#define PB_CONFIG_MAX_WIDTH 7680
#define PB_CONFIG_DEFAULT_HEIGHT 1080
#define PB_CONFIG_MIN_HEIGHT 360
#define PB_CONFIG_MAX_HEIGHT 4320

/* Swap interval follows the Android range 0..4 (0 = immediate, 1 = vsync). */
#define PB_CONFIG_DEFAULT_SWAP_INTERVAL 1
#define PB_CONFIG_MIN_SWAP_INTERVAL 0
#define PB_CONFIG_MAX_SWAP_INTERVAL 4

/* Sharpen is an integer strength, 0 disables it. */
#define PB_CONFIG_DEFAULT_SHARPEN 0
#define PB_CONFIG_MIN_SHARPEN 0
#define PB_CONFIG_MAX_SHARPEN 4

/* Contrast is a finite floating point multiplier. */
#define PB_CONFIG_DEFAULT_CONTRAST 1.0
#define PB_CONFIG_MIN_CONTRAST 0.25
#define PB_CONFIG_MAX_CONTRAST 4.0

#define PB_CONFIG_DEFAULT_BORDERLESS 0
#define PB_CONFIG_DEFAULT_LOG_ASSETS 0
#define PB_CONFIG_DEFAULT_ONLINE_MODE 0
#define PB_CONFIG_DEFAULT_ACCOUNT_ACTIVE 0
#define PB_CONFIG_DEFAULT_BACKEND "auto"

typedef struct PbConfig {
    int width;
    int height;
    int borderless;
    int swap_interval;
    int sharpen;
    double contrast;
    int log_assets;

    /* Optional runtime keys; the offline overlay is bypassed when either is set. */
    int online_mode;
    int account_active;
    char backend[PB_CONFIG_BACKEND_MAX];

    int warnings;
    char warning[PB_CONFIG_WARNING_MAX];
} PbConfig;

/* Fill cfg with documented safe defaults and clear the warning buffer. */
void pb_config_defaults(PbConfig *cfg);

/*
 * Load an INI file into cfg. cfg is always initialized with defaults first.
 * Returns 0 when the file was read (even if individual lines were clamped or
 * ignored), or -1 when the file could not be opened. In both cases cfg remains
 * valid and warning describes the first problem, if any.
 */
int pb_config_load(const char *path, PbConfig *cfg);

/*
 * Apply one "key=value" line to cfg. Returns 1 when the key was applied,
 * 0 for blank, comment, or unknown keys, and -1 when the value was invalid
 * (the previous/default value is kept and a warning is recorded).
 */
int pb_config_parse_line(const char *line, PbConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif /* PAYMEBACK_CONFIG_H */
