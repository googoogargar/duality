/*
 * duality - a minimal JavaScript embedding interface
 *
 * The implementation and the QuickJS engine are internal; this is the
 * only public header of the library.
 */
#ifndef DUALITY_DUALITY_H
#define DUALITY_DUALITY_H

#include <stddef.h>

#if defined(__GNUC__) || defined(__clang__)
#define DUALITY_API __attribute__((visibility("default")))
#else
#define DUALITY_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct duality_s duality_t;

/* Create a handle. Returns NULL on failure. */
DUALITY_API duality_t *duality_create(void);

/* Execute JavaScript source code.
 * Returns NULL on success. On failure returns an error message owned by
 * the handle; it stays valid until the next duality_eval() call or until
 * the handle is destroyed. */
DUALITY_API const char *duality_eval(duality_t *handle,
                                     const char *code, size_t length);

/* Read a global field. The field must be a JavaScript string; no type
 * conversion is performed. Returns NULL when the handle or name is
 * invalid, the field is missing, or its value is not a string. On
 * success the returned string is owned by the handle and stays valid
 * until the next duality_get_global_string() call or until the handle
 * is destroyed. */
DUALITY_API const char *duality_get_global_string(duality_t *handle,
                                                  const char *name);

/* Drain all pending microtasks (promise jobs). */
DUALITY_API void duality_drain_microtasks(duality_t *handle);

/* Destroy a handle. Passing NULL is a no-op. */
DUALITY_API void duality_destroy(duality_t *handle);

#ifdef __cplusplus
}
#endif

#endif /* DUALITY_DUALITY_H */
