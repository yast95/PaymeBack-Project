#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void pb_config_set_warning(PbConfig *cfg, const char *message)
{
    if (cfg == NULL || message == NULL) {
        return;
    }
    cfg->warnings += 1;
    if (cfg->warning[0] == '\0') {
        snprintf(cfg->warning, sizeof(cfg->warning), "%s", message);
    }
}

void pb_config_defaults(PbConfig *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->width = PB_CONFIG_DEFAULT_WIDTH;
    cfg->height = PB_CONFIG_DEFAULT_HEIGHT;
    cfg->borderless = PB_CONFIG_DEFAULT_BORDERLESS;
    cfg->swap_interval = PB_CONFIG_DEFAULT_SWAP_INTERVAL;
    cfg->sharpen = PB_CONFIG_DEFAULT_SHARPEN;
    cfg->contrast = PB_CONFIG_DEFAULT_CONTRAST;
    cfg->log_assets = PB_CONFIG_DEFAULT_LOG_ASSETS;
    cfg->online_mode = PB_CONFIG_DEFAULT_ONLINE_MODE;
    cfg->account_active = PB_CONFIG_DEFAULT_ACCOUNT_ACTIVE;
    snprintf(cfg->backend, sizeof(cfg->backend), "%s", PB_CONFIG_DEFAULT_BACKEND);
    cfg->warnings = 0;
    cfg->warning[0] = '\0';
}

static char *pb_trim(char *text)
{
    char *end;

    if (text == NULL) {
        return NULL;
    }
    while (*text != '\0' && isspace((unsigned char)*text)) {
        text += 1;
    }
    end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) {
        end -= 1;
    }
    *end = '\0';
    return text;
}

static int pb_ascii_iequals(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return 0;
        }
        a += 1;
        b += 1;
    }
    return *a == '\0' && *b == '\0';
}

static int pb_clamp_int(int value, int minimum, int maximum)
{
    if (value < minimum) {
        return minimum;
    }
    if (value > maximum) {
        return maximum;
    }
    return value;
}

static int pb_parse_int(const char *value, int *out_value)
{
    char *end = NULL;
    long parsed = 0;

    if (value == NULL || *value == '\0' || out_value == NULL) {
        return 0;
    }
    errno = 0;
    parsed = strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0') {
        return 0;
    }
    if (parsed < -2147483647L - 1L || parsed > 2147483647L) {
        return 0;
    }
    *out_value = (int)parsed;
    return 1;
}

static int pb_parse_double(const char *value, double *out_value)
{
    char *end = NULL;
    double parsed = 0.0;

    if (value == NULL || *value == '\0' || out_value == NULL) {
        return 0;
    }
    errno = 0;
    parsed = strtod(value, &end);
    if (errno != 0 || end == value || *end != '\0' || !isfinite(parsed)) {
        return 0;
    }
    *out_value = parsed;
    return 1;
}

static void pb_set_clamped_int(PbConfig *cfg, int value, int minimum, int maximum,
                               const char *key_name)
{
    int clamped = pb_clamp_int(value, minimum, maximum);

    if (clamped != value) {
        char message[PB_CONFIG_WARNING_MAX];
        snprintf(message, sizeof(message), "%s=%d clamped to %d", key_name, value, clamped);
        pb_config_set_warning(cfg, message);
    }
}

static void pb_apply_int_key(PbConfig *cfg, const char *key, const char *value, int *target,
                             int minimum, int maximum, int *applied)
{
    int parsed = 0;

    if (!pb_parse_int(value, &parsed)) {
        char message[PB_CONFIG_WARNING_MAX];
        snprintf(message, sizeof(message), "invalid integer for %s: '%s'", key, value);
        pb_config_set_warning(cfg, message);
        *applied = -1;
        return;
    }
    pb_set_clamped_int(cfg, parsed, minimum, maximum, key);
    *target = pb_clamp_int(parsed, minimum, maximum);
    *applied = 1;
}

static int pb_is_valid_backend_name(const char *value)
{
    size_t index = 0;
    size_t length = 0;

    if (value == NULL) {
        return 0;
    }
    length = strlen(value);
    if (length == 0 || length >= PB_CONFIG_BACKEND_MAX) {
        return 0;
    }
    for (index = 0; index < length; ++index) {
        unsigned char ch = (unsigned char)value[index];
        if (!(isalnum(ch) || ch == '_' || ch == '-')) {
            return 0;
        }
    }
    return 1;
}

int pb_config_parse_line(const char *line, PbConfig *cfg)
{
    char buffer[512];
    char key[64];
    char *cursor = NULL;
    char *equals = NULL;
    char *key_text = NULL;
    char *value_text = NULL;
    size_t key_length = 0;
    size_t value_length = 0;
    int applied = 0;

    if (cfg == NULL || line == NULL) {
        return 0;
    }
    snprintf(buffer, sizeof(buffer), "%s", line);
    cursor = pb_trim(buffer);
    if (*cursor == '\0' || *cursor == '#' || *cursor == ';') {
        return 0;
    }

    equals = strchr(cursor, '=');
    if (equals == NULL) {
        pb_config_set_warning(cfg, "ignored line without '='");
        return -1;
    }
    *equals = '\0';
    key_text = pb_trim(cursor);
    value_text = pb_trim(equals + 1);

    key_length = strlen(key_text);
    if (key_length == 0 || key_length >= sizeof(key)) {
        pb_config_set_warning(cfg, "ignored line with invalid key");
        return -1;
    }
    memcpy(key, key_text, key_length + 1);

    /* Remove one pair of matching quotes from the value. */
    value_length = strlen(value_text);
    if (value_length >= 2 &&
        ((value_text[0] == '"' && value_text[value_length - 1] == '"') ||
         (value_text[0] == '\'' && value_text[value_length - 1] == '\''))) {
        value_text[value_length - 1] = '\0';
        value_text += 1;
        value_text = pb_trim(value_text);
    }

    if (pb_ascii_iequals(key, "width")) {
        pb_apply_int_key(cfg, "width", value_text, &cfg->width,
                         PB_CONFIG_MIN_WIDTH, PB_CONFIG_MAX_WIDTH, &applied);
    } else if (pb_ascii_iequals(key, "height")) {
        pb_apply_int_key(cfg, "height", value_text, &cfg->height,
                         PB_CONFIG_MIN_HEIGHT, PB_CONFIG_MAX_HEIGHT, &applied);
    } else if (pb_ascii_iequals(key, "borderless")) {
        pb_apply_int_key(cfg, "borderless", value_text, &cfg->borderless, 0, 1, &applied);
    } else if (pb_ascii_iequals(key, "swap_interval")) {
        pb_apply_int_key(cfg, "swap_interval", value_text, &cfg->swap_interval,
                         PB_CONFIG_MIN_SWAP_INTERVAL, PB_CONFIG_MAX_SWAP_INTERVAL, &applied);
    } else if (pb_ascii_iequals(key, "sharpen")) {
        pb_apply_int_key(cfg, "sharpen", value_text, &cfg->sharpen,
                         PB_CONFIG_MIN_SHARPEN, PB_CONFIG_MAX_SHARPEN, &applied);
    } else if (pb_ascii_iequals(key, "log_assets")) {
        pb_apply_int_key(cfg, "log_assets", value_text, &cfg->log_assets, 0, 1, &applied);
    } else if (pb_ascii_iequals(key, "online_mode")) {
        pb_apply_int_key(cfg, "online_mode", value_text, &cfg->online_mode, 0, 1, &applied);
    } else if (pb_ascii_iequals(key, "account_active")) {
        pb_apply_int_key(cfg, "account_active", value_text, &cfg->account_active, 0, 1, &applied);
    } else if (pb_ascii_iequals(key, "contrast")) {
        double parsed = 0.0;
        if (!pb_parse_double(value_text, &parsed)) {
            char message[PB_CONFIG_WARNING_MAX];
            snprintf(message, sizeof(message), "invalid number for contrast: '%s'", value_text);
            pb_config_set_warning(cfg, message);
            applied = -1;
        } else {
            double clamped = parsed;
            if (clamped < PB_CONFIG_MIN_CONTRAST) {
                clamped = PB_CONFIG_MIN_CONTRAST;
            } else if (clamped > PB_CONFIG_MAX_CONTRAST) {
                clamped = PB_CONFIG_MAX_CONTRAST;
            }
            if (clamped != parsed) {
                char message[PB_CONFIG_WARNING_MAX];
                snprintf(message, sizeof(message), "contrast=%.3f clamped to %.3f", parsed, clamped);
                pb_config_set_warning(cfg, message);
            }
            cfg->contrast = clamped;
            applied = 1;
        }
    } else if (pb_ascii_iequals(key, "backend")) {
        if (!pb_is_valid_backend_name(value_text)) {
            char message[PB_CONFIG_WARNING_MAX];
            snprintf(message, sizeof(message), "invalid backend name: '%s'", value_text);
            pb_config_set_warning(cfg, message);
            applied = -1;
        } else {
            snprintf(cfg->backend, sizeof(cfg->backend), "%s", value_text);
            applied = 1;
        }
    } else {
        /* Unknown keys are ignored for forward compatibility. */
        return 0;
    }

    return applied;
}

int pb_config_load(const char *path, PbConfig *cfg)
{
    FILE *stream = NULL;
    char line[1024];
    int first_line = 1;

    if (cfg == NULL) {
        return -1;
    }
    pb_config_defaults(cfg);
    if (path == NULL) {
        path = PB_CONFIG_PATH;
    }

    stream = fopen(path, "rb");
    if (stream == NULL) {
        pb_config_set_warning(cfg, "paymeback.ini not found; using defaults");
        return -1;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        char *content = line;
        if (first_line) {
            first_line = 0;
            /* Tolerate a UTF-8 BOM at the start of the file. */
            if ((unsigned char)content[0] == 0xEF &&
                (unsigned char)content[1] == 0xBB &&
                (unsigned char)content[2] == 0xBF) {
                content += 3;
            }
        }
        (void)pb_config_parse_line(content, cfg);
    }

    if (ferror(stream)) {
        pb_config_set_warning(cfg, "error while reading paymeback.ini");
    }
    fclose(stream);
    return 0;
}
