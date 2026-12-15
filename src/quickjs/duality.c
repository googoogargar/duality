/*
 * duality - implementation of the minimal embedding interface.
 *
 * QuickJS internals are deliberately kept out of the public API.
 */
#include "duality/duality.h"

#include "quickjs.h"

#include "duality_wasm.h"
#include "shadowrealm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct duality_s {
    JSRuntime *rt;
    JSContext *ctx;
    char *error;
    char *value;
};

static void duality_clear_error(duality_t *h)
{
    free(h->error);
    h->error = NULL;
}

static char *duality_strdup(const char *s)
{
    size_t len = strlen(s) + 1;
    char *copy = malloc(len);
    if (copy)
        memcpy(copy, s, len);
    return copy;
}

static const char *duality_store(char **slot, const char *s)
{
    char *copy = duality_strdup(s ? s : "");
    free(*slot);
    *slot = copy;
    return *slot;
}

static const char *duality_set_error(duality_t *h, const char *msg)
{
    return duality_store(&h->error, msg ? msg : "unknown error");
}

static const char *duality_error_from_exception(duality_t *h)
{
    JSValue exc = JS_GetException(h->ctx);
    const char *msg = JS_ToCString(h->ctx, exc);
    const char *ret;

    if (msg) {
        ret = duality_set_error(h, msg);
        JS_FreeCString(h->ctx, msg);
    } else {
        JSValue ignored = JS_GetException(h->ctx);
        JS_FreeValue(h->ctx, ignored);
        ret = duality_set_error(h, "unknown JavaScript error");
    }
    JS_FreeValue(h->ctx, exc);
    return ret;
}

/* Internal helper: give scripts a minimal console without exposing any
 * extra C API. */
static JSValue duality_console_log(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    int i;

    (void)this_val;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (i > 0)
            putchar(' ');
        if (s) {
            fputs(s, stdout);
            JS_FreeCString(ctx, s);
        }
    }
    putchar('\n');
    return JS_UNDEFINED;
}

duality_t *duality_create(void)
{
    duality_t *h;
    JSValue global_obj, console;

    h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->rt = JS_NewRuntime();
    if (!h->rt) {
        free(h);
        return NULL;
    }
    h->ctx = JS_NewContext(h->rt);
    if (!h->ctx) {
        JS_FreeRuntime(h->rt);
        free(h);
        return NULL;
    }

    global_obj = JS_GetGlobalObject(h->ctx);
    console = JS_NewObject(h->ctx);
    JS_SetPropertyStr(h->ctx, console, "log",
                      JS_NewCFunction(h->ctx, duality_console_log, "log", 1));
    JS_SetPropertyStr(h->ctx, global_obj, "console", console);
    JS_FreeValue(h->ctx, global_obj);
    duality_install_wasm(h->ctx);
    duality_install_shadowrealm(h->ctx);

    return h;
}

const char *duality_eval(duality_t *h, const char *code, size_t length)
{
    JSValue val;

    if (!h)
        return "invalid duality handle";
    duality_clear_error(h);
    if (!code)
        return duality_set_error(h, "duality_eval: code is NULL");

    val = JS_Eval(h->ctx, code, length, "<duality>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(val)) {
        JS_FreeValue(h->ctx, val);
        return duality_error_from_exception(h);
    }
    JS_FreeValue(h->ctx, val);
    return NULL;
}

const char *duality_get_global_string(duality_t *h, const char *name)
{
    JSValue global_obj, val;
    const char *s, *ret = NULL;
    int tag;

    if (!h || !name)
        return NULL;

    global_obj = JS_GetGlobalObject(h->ctx);
    val = JS_GetPropertyStr(h->ctx, global_obj, name);
    JS_FreeValue(h->ctx, global_obj);

    if (JS_IsException(val)) {
        JSValue exc = JS_GetException(h->ctx);
        JS_FreeValue(h->ctx, exc);
        return NULL;
    }

    /* Strict type check: numbers, objects, undefined, ... are rejected. */
    tag = JS_VALUE_GET_TAG(val);
    if (tag == JS_TAG_STRING || tag == JS_TAG_STRING_ROPE) {
        s = JS_ToCString(h->ctx, val);
        if (s) {
            ret = duality_store(&h->value, s);
            JS_FreeCString(h->ctx, s);
        }
    }
    JS_FreeValue(h->ctx, val);
    return ret;
}

void duality_drain_microtasks(duality_t *h)
{
    int ret;

    if (!h)
        return;
    for (;;) {
        ret = JS_ExecutePendingJob(h->rt, NULL);
        if (ret <= 0) {
            if (ret < 0) {
                JSValue exc = JS_GetException(h->ctx);
                JS_FreeValue(h->ctx, exc);
            }
            break;
        }
    }
}

void duality_destroy(duality_t *h)
{
    if (!h)
        return;
    JS_FreeContext(h->ctx);
    JS_FreeRuntime(h->rt);
    free(h->error);
    free(h->value);
    free(h);
}
