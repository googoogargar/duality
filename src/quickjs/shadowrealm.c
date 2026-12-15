/*
 * shadowrealm.c - a small ShadowRealm prototype for duality/QuickJS.
 *
 * This is deliberately a *prototype*, not a spec-complete implementation.
 *
 * The important design point: a ShadowRealm does NOT create a second
 * JSContext (a second engine "instance").  All realms share the very same
 * JSContext.  What makes a realm a realm here is a different *global scope*
 * (its own global object for `var` and its own object for top-level
 * `let`/`const`) plus a different link in the global object's prototype
 * chain.  Before running realm code we temporarily point the context at
 * those objects and restore them afterwards (js_realm_swap_scope() in
 * quickjs.c).  Because bytecode functions remember the *context*, not the
 * scope objects, a wrapped realm function can re-enter its realm on every
 * call by doing the same swap.
 *
 * Supported:
 *   new ShadowRealm()
 *   realm.evaluate(sourceText)      -> primitive or wrapped callable
 *   realm.importValue(name)         -> prototype shortcut: reads a binding
 *                                     from the realm's global object (the
 *                                     real API takes a module specifier and
 *                                     an export name; module loading is out
 *                                     of scope for this prototype)
 *
 * Known simplifications (not worth fixing for a prototype):
 *   - builtin constructors are shared with the outer realm, so mutating
 *     e.g. Object.prototype from a realm still leaks.  The global object's
 *     prototype link *is* per-realm; the intrinsic prototypes are not.
 *   - only callables are wrapped across the boundary; other objects and
 *     symbols cause a TypeError, and a thrown value is reported as a fresh
 *     outer-realm TypeError carrying the original message.
 */
#include "shadowrealm.h"

#include <stdlib.h>
#include <string.h>

static JSClassID shadow_realm_class_id;

typedef struct ShadowRealm {
    JSContext *ctx;
    JSValue global;      /* realm global object (var declarations) */
    JSValue global_var;  /* realm object for top-level let/const */
} ShadowRealm;

/* ---------------------------------------------------------------------- */
/* Cross-realm value bridging                                              */
/* ---------------------------------------------------------------------- */

/* Turn an exception raised while a realm scope was active into a fresh
 * exception belonging to the caller's realm.  The saved scope must still
 * be active when this is called. */
static JSValue shadow_fail_from_exception(JSContext *ctx,
                                          JSValue old_global,
                                          JSValue old_global_var)
{
    JSValue exc = JS_GetException(ctx);
    const char *msg = JS_ToCString(ctx, exc);

    JS_FreeValue(ctx, exc);
    js_realm_restore_scope(ctx, old_global, old_global_var);
    if (msg) {
        JS_ThrowTypeError(ctx, "%s", msg);
        JS_FreeCString(ctx, msg);
    } else {
        JS_ThrowTypeError(ctx, "ShadowRealm operation failed");
    }
    return JS_EXCEPTION;
}

/* Called as the main-realm wrapper around a callable from a realm.
 * func_data holds [0] the realm function, [1] realm global, [2] realm
 * global-var object. */
static JSValue shadow_wrapped_call(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv, int magic,
                                   JSValue *func_data)
{
    JSValue old_global, old_global_var, ret;
    JSValueConst realm_func = func_data[0];
    JSValueConst realm_global = func_data[1];
    JSValueConst realm_global_var = func_data[2];

    (void)magic;
    js_realm_swap_scope(ctx, realm_global, realm_global_var,
                        &old_global, &old_global_var);
    /* A plain call gets the realm's global as `this`, just like a
     * non-strict function call in that realm would. */
    ret = JS_Call(ctx, realm_func, realm_global, argc, argv);
    if (JS_IsException(ret))
        return shadow_fail_from_exception(ctx, old_global, old_global_var);

    js_realm_restore_scope(ctx, old_global, old_global_var);

    /* The call may itself have returned a callable from the realm. */
    if (JS_IsFunction(ctx, ret)) {
        JSValue data[3];
        data[0] = ret;                 /* JS_NewCFunctionData dups these */
        data[1] = realm_global;
        data[2] = realm_global_var;
        ret = JS_NewCFunctionData(ctx, shadow_wrapped_call, 0, 0, 3, data);
        JS_FreeValue(ctx, data[0]);
    } else if (JS_VALUE_GET_TAG(ret) == JS_TAG_OBJECT) {
        JS_FreeValue(ctx, ret);
        return JS_ThrowTypeError(ctx,
            "ShadowRealm: only primitives and callables cross the boundary");
    }
    return ret;
}

/* Bridge a value coming out of a realm to the caller's realm. */
static JSValue shadow_bridge_result(JSContext *ctx, JSValue val,
                                    JSValueConst realm_global,
                                    JSValueConst realm_global_var)
{
    if (JS_IsFunction(ctx, val)) {
        JSValue data[3];
        data[0] = val;
        data[1] = realm_global;
        data[2] = realm_global_var;
        val = JS_NewCFunctionData(ctx, shadow_wrapped_call, 0, 0, 3, data);
        JS_FreeValue(ctx, data[0]);
        return val;
    }
    if (JS_VALUE_GET_TAG(val) == JS_TAG_OBJECT) {
        JS_FreeValue(ctx, val);
        return JS_ThrowTypeError(ctx,
            "ShadowRealm: only primitives and callables cross the boundary");
    }
    return val;
}

/* ---------------------------------------------------------------------- */
/* ShadowRealm instances                                                   */
/* ---------------------------------------------------------------------- */

static void shadow_realm_finalizer(JSRuntime *rt, JSValue val)
{
    ShadowRealm *r = JS_GetOpaque(val, shadow_realm_class_id);

    if (!r)
        return;
    JS_FreeValueRT(rt, r->global);
    JS_FreeValueRT(rt, r->global_var);
    free(r);
}

static void shadow_realm_gc_mark(JSRuntime *rt, JSValueConst val,
                                 JS_MarkFunc *mark_func)
{
    ShadowRealm *r = JS_GetOpaque(val, shadow_realm_class_id);

    if (!r)
        return;
    JS_MarkValue(rt, r->global, mark_func);
    JS_MarkValue(rt, r->global_var, mark_func);
}

static ShadowRealm *shadow_realm_get(JSContext *ctx, JSValueConst this_val)
{
    return (ShadowRealm *)JS_GetOpaque2(ctx, this_val, shadow_realm_class_id);
}

/* Build the realm's two scope objects.  Builtins are copied from the outer
 * global so scripts work normally; the realm global gets a *fresh*
 * prototype object, which is the "prototype chain replacement" part of
 * this prototype. */
static int shadow_realm_make_scope(JSContext *ctx, ShadowRealm *r)
{
    JSValue outer_global, proto, val;
    JSPropertyEnum *ptab = NULL;
    uint32_t count = 0, i;
    int ret = -1;

    outer_global = JS_GetGlobalObject(ctx);
    if (JS_IsException(outer_global))
        return -1;

    r->global_var = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(r->global_var))
        goto done;

    /* A distinct prototype object for this realm's global scope. */
    val = JS_GetPrototype(ctx, outer_global);
    proto = JS_NewObjectProto(ctx, val);
    JS_FreeValue(ctx, val);
    if (JS_IsException(proto))
        goto done;

    r->global = js_realm_new_global_object(ctx, proto);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(r->global))
        goto done;

    /* Copy the outer global's own string-keyed properties into the realm.
     * They stay shared builtins in this prototype, but each realm has its
     * own set of global bindings on top of them. */
    if (JS_GetOwnPropertyNames(ctx, &ptab, &count, outer_global,
                               JS_GPN_STRING_MASK) < 0)
        goto done;
    for (i = 0; i < count; i++) {
        val = JS_GetProperty(ctx, outer_global, ptab[i].atom);
        if (JS_IsException(val))
            goto done;
        if (JS_DefinePropertyValue(ctx, r->global, ptab[i].atom, val,
                                   JS_PROP_WRITABLE | JS_PROP_ENUMERABLE |
                                   JS_PROP_CONFIGURABLE) < 0)
            goto done;
    }

    /* globalThis must refer to this realm's global, not the outer one. */
    if (JS_DefinePropertyValueStr(ctx, r->global, "globalThis",
                                  JS_DupValue(ctx, r->global),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0)
        goto done;

    ret = 0;
done:
    JS_FreePropertyEnum(ctx, ptab, count);
    JS_FreeValue(ctx, outer_global);
    if (ret < 0) {
        /* Let the caller's free(r) be safe even after a partial setup. */
        JS_FreeValue(ctx, r->global);
        JS_FreeValue(ctx, r->global_var);
        r->global = JS_NULL;
        r->global_var = JS_NULL;
    }
    return ret;
}

static JSValue shadow_realm_constructor(JSContext *ctx, JSValueConst new_target,
                                        int argc, JSValueConst *argv)
{
    JSValue obj;
    ShadowRealm *r;

    (void)argc;
    (void)argv;
    obj = JS_CreateFromConstructor(ctx, new_target, shadow_realm_class_id);
    if (JS_IsException(obj))
        return obj;

    r = calloc(1, sizeof(*r));
    if (!r) {
        JS_FreeValue(ctx, obj);
        return JS_ThrowInternalError(ctx, "ShadowRealm: out of memory");
    }
    r->ctx = ctx;
    if (shadow_realm_make_scope(ctx, r) < 0) {
        free(r);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    JS_SetOpaque(obj, r);
    return obj;
}

static JSValue shadow_realm_evaluate(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
    ShadowRealm *r = shadow_realm_get(ctx, this_val);
    JSValue old_global, old_global_var, ret;
    const char *source;
    size_t len;

    if (!r)
        return JS_ThrowTypeError(ctx, "ShadowRealm.prototype.evaluate: incompatible receiver");
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_ThrowTypeError(ctx, "ShadowRealm.prototype.evaluate: source must be a string");

    source = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!source)
        return JS_EXCEPTION;

    js_realm_swap_scope(ctx, r->global, r->global_var,
                        &old_global, &old_global_var);
    ret = JS_Eval(ctx, source, len, "<ShadowRealm>",
                  JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT);
    JS_FreeCString(ctx, source);

    if (JS_IsException(ret))
        return shadow_fail_from_exception(ctx, old_global, old_global_var);

    js_realm_restore_scope(ctx, old_global, old_global_var);
    return shadow_bridge_result(ctx, ret, r->global, r->global_var);
}

static JSValue shadow_realm_import_value(JSContext *ctx, JSValueConst this_val,
                                         int argc, JSValueConst *argv)
{
    ShadowRealm *r = shadow_realm_get(ctx, this_val);
    JSValue val;
    JSAtom atom;
    const char *name;
    size_t len;

    if (!r)
        return JS_ThrowTypeError(ctx, "ShadowRealm.prototype.importValue: incompatible receiver");
    if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1]))
        return JS_ThrowTypeError(ctx, "ShadowRealm.prototype.importValue: expected two strings");

    /* Prototype shortcut: the module specifier is ignored and the export
     * name is looked up as a binding on the realm's global object. */
    name = JS_ToCStringLen(ctx, &len, argv[1]);
    if (!name)
        return JS_EXCEPTION;
    atom = JS_NewAtomLen(ctx, name, len);
    JS_FreeCString(ctx, name);
    if (atom == JS_ATOM_NULL)
        return JS_EXCEPTION;
    val = JS_GetProperty(ctx, r->global, atom);
    JS_FreeAtom(ctx, atom);
    if (JS_IsException(val))
        return val;
    if (JS_IsUndefined(val)) {
        JS_FreeValue(ctx, val);
        return JS_ThrowTypeError(ctx, "ShadowRealm.prototype.importValue: export not found");
    }
    return shadow_bridge_result(ctx, val, r->global, r->global_var);
}

void duality_install_shadowrealm(JSContext *ctx)
{
    JSValue global, ctor, proto, fn;

    if (!JS_IsRegisteredClass(JS_GetRuntime(ctx), shadow_realm_class_id)) {
        JSClassDef def;
        memset(&def, 0, sizeof(def));
        def.class_name = "ShadowRealm";
        def.finalizer = shadow_realm_finalizer;
        def.gc_mark = shadow_realm_gc_mark;
        JS_NewClass(JS_GetRuntime(ctx), shadow_realm_class_id, &def);
    }

    global = JS_GetGlobalObject(ctx);
    ctor = JS_NewCFunction2(ctx, shadow_realm_constructor,
                            "ShadowRealm", 0, JS_CFUNC_constructor, 0);
    /* C functions don't get a `prototype` automatically; give this one a
     * real ShadowRealm.prototype so `new` and the methods work. */
    proto = JS_NewObject(ctx);
    JS_SetConstructor(ctx, ctor, proto);

#define ADD_METHOD(name, func, nargs)                                          \
    do {                                                                       \
        fn = JS_NewCFunction(ctx, (func), (name), (nargs));                     \
        JS_DefinePropertyValueStr(ctx, proto, (name), fn,                       \
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);     \
    } while (0)

    ADD_METHOD("evaluate", shadow_realm_evaluate, 1);
    ADD_METHOD("importValue", shadow_realm_import_value, 2);
#undef ADD_METHOD

    JS_DefinePropertyValueStr(ctx, global, "ShadowRealm", ctor,
                              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    JS_FreeValue(ctx, proto);
    JS_FreeValue(ctx, global);
}
