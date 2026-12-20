#include "backend.h"

#include <stdio.h>
#include <string.h>

static int pb_backend_diag_init(char *error, size_t error_size);
static int pb_backend_diag_load(const char *path, char *error, size_t error_size);
static void *pb_backend_diag_resolve(const char *library_name, const char *symbol_name);

static int pb_backend_diag_init(char *error, size_t error_size)
{
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size,
                 "no ARM64 translation backend is linked into this bootstrap build");
    }
    return -1;
}

static int pb_backend_diag_load(const char *path, char *error, size_t error_size)
{
    (void)path;
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size, "translation backend is unavailable");
    }
    return -1;
}

static void *pb_backend_diag_resolve(const char *library_name, const char *symbol_name)
{
    (void)library_name;
    (void)symbol_name;
    return NULL;
}

static const PbTranslationBackend g_pb_backend_unavailable = {
    "unavailable",
    "bootstrap-diag-1",
    0,
    pb_backend_diag_init,
    pb_backend_diag_load,
    pb_backend_diag_resolve,
    NULL
};

static const PbTranslationBackend *g_pb_active_backend = NULL;

const PbTranslationBackend *pb_backend_unavailable(void)
{
    return &g_pb_backend_unavailable;
}

static int pb_backend_name_equals(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
        a += 1;
        b += 1;
    }
    return *a == '\0' && *b == '\0';
}

const PbTranslationBackend *pb_backend_select(const char *name, char *error, size_t error_size)
{
    const char *requested = (name != NULL && name[0] != '\0') ? name : "auto";

    if (error != NULL && error_size > 0) {
        error[0] = '\0';
    }
    if (pb_backend_name_equals(requested, "auto") ||
        pb_backend_name_equals(requested, "unavailable") ||
        pb_backend_name_equals(requested, "none")) {
        g_pb_active_backend = &g_pb_backend_unavailable;
        return g_pb_active_backend;
    }

    if (error != NULL && error_size > 0) {
        snprintf(error, error_size,
                 "unknown translation backend '%s' (available: auto, unavailable)", requested);
    }
    return NULL;
}

const PbTranslationBackend *pb_backend_active(void)
{
    return g_pb_active_backend;
}
