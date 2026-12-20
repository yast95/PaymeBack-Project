#ifndef PAYMEBACK_BACKEND_H
#define PAYMEBACK_BACKEND_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ARM64 translation backend interface.
 *
 * A translation bridge implements this table and is selected by name from
 * paymeback.ini (key: backend, default "auto") or PAYMEBACK_BACKEND. This
 * bootstrap pass links only the diagnostic "unavailable" backend; the loader
 * still calls through the table so a real bridge can be dropped in without
 * changing the startup sequence.
 */
typedef struct PbTranslationBackend {
    const char *name;
    const char *version;
    int available;

    /* Initialize the bridge. Returns 0 on success, non-zero on failure. */
    int (*init)(char *error, size_t error_size);

    /* Load one local arm64-v8a ELF library. Returns 0 on success. */
    int (*load_library)(const char *path, char *error, size_t error_size);

    /* Resolve an imported symbol through the registered shim tables. */
    void *(*resolve_symbol)(const char *library_name, const char *symbol_name);

    /* Release bridge resources. Optional. */
    void (*shutdown)(void);
} PbTranslationBackend;

/*
 * Select the backend named by config ("auto", "unavailable", "none", ...).
 * Returns the backend descriptor, or NULL with a diagnostic in error when the
 * requested backend is unknown.
 */
const PbTranslationBackend *pb_backend_select(const char *name, char *error, size_t error_size);

/* Return the most recently selected backend, or NULL. */
const PbTranslationBackend *pb_backend_active(void);

/* Return the built-in diagnostic backend. */
const PbTranslationBackend *pb_backend_unavailable(void);

#ifdef __cplusplus
}
#endif

#endif /* PAYMEBACK_BACKEND_H */
