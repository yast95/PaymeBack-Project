#include "shim_log.h"

#include <stddef.h>

/*
 * JNI / JavaVM / JNIEnv shim.
 *
 * The checked-in analysis/deps.txt has no imported JNI_* symbol, no imported
 * JavaVM or JNIEnv lookup entry point, and no JNI_OnLoad import (JNI_OnLoad is
 * exported by a native library, not imported). Because every shim symbol must
 * come from analysis/deps.txt, the explicit table below is intentionally empty
 * until deps.txt lists a JNI lookup symbol. The sentinel keeps the array valid
 * C11 while the exported count remains zero, so the loader can register this
 * module safely before extraction has populated analysis/deps.txt.
 */

const PbShimSymbol pb_shim_jni_symbols[] = {
    { NULL, NULL }
};

const size_t pb_shim_jni_symbol_count = 0;
