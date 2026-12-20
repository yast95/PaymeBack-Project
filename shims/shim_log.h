#ifndef PAYMEBACK_SHIM_LOG_H
#define PAYMEBACK_SHIM_LOG_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Common explicit symbol-table entry shared by every shim module and by the
 * generated loader/missing_syms.c. Each name must be an exact UND symbol from
 * analysis/deps.txt.
 */
typedef struct PbShimSymbol {
    const char *name;
    void *address;
} PbShimSymbol;

#define PB_SHIM_SYMBOL(name_, fn_) { (name_), (void *)(fn_) }

/*
 * Initialize the internal logger. Passing NULL selects "paymeback.log".
 * The file is opened for truncation so each run starts with a clean log.
 * Logging to stderr and paymeback.log remains available even when this
 * function is never called (lazy baseline initialization on first write).
 */
void pb_log_init(const char *path);

/* Flush and close paymeback.log. Safe to call more than once. */
void pb_log_shutdown(void);

/* Thread-safe formatted line to stderr and paymeback.log. */
void pb_log_write(const char *level, const char *fmt, ...);

/* va_list form used by liblog and generated trampolines. */
void pb_log_vwrite(const char *level, const char *fmt, va_list args);

/* Return the active log path (never NULL). */
const char *pb_log_path(void);

#ifdef __cplusplus
}
#endif

#endif /* PAYMEBACK_SHIM_LOG_H */
