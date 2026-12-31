#include "shim_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#define PB_LOG_DEFAULT_PATH "paymeback.log"
#define PB_LOG_MESSAGE_MAX 4096

static SRWLOCK g_pb_log_lock = SRWLOCK_INIT;
static FILE *g_pb_log_file = NULL;
static int g_pb_log_initialized = 0;
static char g_pb_log_path[1024] = PB_LOG_DEFAULT_PATH;

static void pb_log_timestamp(char *out, size_t out_size)
{
#ifdef _WIN32
    SYSTEMTIME now;
    GetLocalTime(&now);
    snprintf(out, out_size, "%04u-%02u-%02u %02u:%02u:%02u.%03u",
             (unsigned)now.wYear, (unsigned)now.wMonth, (unsigned)now.wDay,
             (unsigned)now.wHour, (unsigned)now.wMinute, (unsigned)now.wSecond,
             (unsigned)now.wMilliseconds);
#else
    time_t raw = time(NULL);
    struct tm local_now;
    localtime_s(&local_now, &raw);
    snprintf(out, out_size, "%04d-%02d-%02d %02d:%02d:%02d.000",
             local_now.tm_year + 1900, local_now.tm_mon + 1, local_now.tm_mday,
             local_now.tm_hour, local_now.tm_min, local_now.tm_sec);
#endif
}

/* Caller must hold g_pb_log_lock. */
static void pb_log_open_locked(const char *path)
{
    if (g_pb_log_file != NULL) {
        fclose(g_pb_log_file);
        g_pb_log_file = NULL;
    }
    snprintf(g_pb_log_path, sizeof(g_pb_log_path), "%s",
             (path != NULL && path[0] != '\0') ? path : PB_LOG_DEFAULT_PATH);
    g_pb_log_file = fopen(g_pb_log_path, "wb");
    g_pb_log_initialized = 1;
}

/* Caller must hold g_pb_log_lock. */
static void pb_log_ensure_open_locked(void)
{
    if (!g_pb_log_initialized) {
        pb_log_open_locked(PB_LOG_DEFAULT_PATH);
    } else if (g_pb_log_file == NULL) {
        g_pb_log_file = fopen(g_pb_log_path, "ab");
    }
}

void pb_log_init(const char *path)
{
    AcquireSRWLockExclusive(&g_pb_log_lock);
    pb_log_open_locked(path);
    ReleaseSRWLockExclusive(&g_pb_log_lock);
}

void pb_log_shutdown(void)
{
    AcquireSRWLockExclusive(&g_pb_log_lock);
    if (g_pb_log_file != NULL) {
        fflush(g_pb_log_file);
        fclose(g_pb_log_file);
        g_pb_log_file = NULL;
    }
    ReleaseSRWLockExclusive(&g_pb_log_lock);
}

const char *pb_log_path(void)
{
    return g_pb_log_path;
}

void pb_log_vwrite(const char *level, const char *fmt, va_list args)
{
    char message[PB_LOG_MESSAGE_MAX];
    char line[PB_LOG_MESSAGE_MAX + 128];
    char stamp[40];
    const char *level_text = (level != NULL && level[0] != '\0') ? level : "INFO";
    const char *format_text = (fmt != NULL) ? fmt : "";
    size_t level_length = strlen(level_text);
    int already_prefixed = 0;

    message[0] = '\0';
    if (format_text[0] != '\0') {
        (void)vsnprintf(message, sizeof(message), format_text, args);
        message[sizeof(message) - 1] = '\0';
    }

    /* Avoid " [INIT] [INIT] ..." when the caller already included the tag. */
    if (message[0] == '[' &&
        strncmp(message + 1, level_text, level_length) == 0 &&
        message[1 + level_length] == ']' &&
        message[2 + level_length] == ' ') {
        already_prefixed = 1;
    }

    AcquireSRWLockExclusive(&g_pb_log_lock);
    pb_log_ensure_open_locked();
    pb_log_timestamp(stamp, sizeof(stamp));
    if (already_prefixed) {
        snprintf(line, sizeof(line), "%s %s\n", stamp, message);
    } else {
        snprintf(line, sizeof(line), "%s [%s] %s\n", stamp, level_text, message);
    }
    fputs(line, stderr);
    fflush(stderr);
    if (g_pb_log_file != NULL) {
        fputs(line, g_pb_log_file);
        fflush(g_pb_log_file);
    }
    ReleaseSRWLockExclusive(&g_pb_log_lock);
}

void pb_log_write(const char *level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    pb_log_vwrite(level, fmt, args);
    va_end(args);
}

/* ------------------------------------------------------------------------- */
/* liblog shim symbols imported by the local libraries in analysis/deps.txt. */
/* ------------------------------------------------------------------------- */

/* Satisfies deps.txt UND symbol: __android_log_vprint (liblog). */
static int pb_android_log_vprint(int priority, const char *tag, const char *fmt, va_list args)
{
    char message[PB_LOG_MESSAGE_MAX];
    const char *level = "LIBLOG";
    int written = 0;

    switch (priority) {
    case 2: level = "VERBOSE"; break;
    case 3: level = "DEBUG"; break;
    case 4: level = "INFO"; break;
    case 5: level = "WARN"; break;
    case 6: level = "ERROR"; break;
    case 7: level = "FATAL"; break;
    default: level = "LIBLOG"; break;
    }

    message[0] = '\0';
    if (fmt != NULL) {
        written = vsnprintf(message, sizeof(message), fmt, args);
        message[sizeof(message) - 1] = '\0';
    }
    if (written < 0) {
        written = 0;
    }
    pb_log_write(level, "[%s] %s", (tag != NULL) ? tag : "", message);
    return written;
}

/* Satisfies deps.txt UND symbol: __android_log_print (liblog). */
static int pb_android_log_print(int priority, const char *tag, const char *fmt, ...)
{
    int result = 0;
    va_list args;
    va_start(args, fmt);
    result = pb_android_log_vprint(priority, tag, fmt, args);
    va_end(args);
    return result;
}

/* Satisfies deps.txt UND symbol: __android_log_assert (liblog). */
static void pb_android_log_assert(const char *condition, const char *tag, const char *fmt, ...)
{
    char message[PB_LOG_MESSAGE_MAX];
    char detail[PB_LOG_MESSAGE_MAX];

    message[0] = '\0';
    if (fmt != NULL) {
        va_list args;
        va_start(args, fmt);
        (void)vsnprintf(message, sizeof(message), fmt, args);
        message[sizeof(message) - 1] = '\0';
        va_end(args);
    }
    snprintf(detail, sizeof(detail), "[%s] assertion failed: %s (%s)",
             (tag != NULL) ? tag : "", message,
             (condition != NULL) ? condition : "");
    pb_log_write("FATAL", "%s", detail);
    /* liblog's assert is noreturn; flush first so the diagnostic is never lost. */
    abort();
}

const PbShimSymbol pb_shim_log_symbols[] = {
    PB_SHIM_SYMBOL("__android_log_assert", pb_android_log_assert),
    PB_SHIM_SYMBOL("__android_log_print", pb_android_log_print),
    PB_SHIM_SYMBOL("__android_log_vprint", pb_android_log_vprint)
};

const size_t pb_shim_log_symbol_count =
    sizeof(pb_shim_log_symbols) / sizeof(pb_shim_log_symbols[0]);
