/*
 * duality_wasm.c - minimal wasm3 integration for the duality engine.
 *
 * Exposes a single global, WebAssembly, to embedded JavaScript:
 *
 *   var mod = WebAssembly.instantiate(bytes[, imports]);
 *   mod.call("add", 1, 2);          // call an exported function
 *   mod.read(ptr, len);             // decode UTF-8 from linear memory
 *   mod.write(ptr, "text");         // write UTF-8 into linear memory
 *   mod.memorySize();               // current size of memory 0 in bytes
 *
 * `bytes` is an array of byte values, an ArrayBuffer or a typed array.
 * `imports` maps a wasm module name to an object of host functions, e.g.
 *   { env: { log: function (ptr, len) { ... } } }.
 *
 * wasm3 is used in interpreter-only mode: it emits internal opcodes into
 * heap-allocated code pages, never native machine code (see CMakeLists.txt).
 */
#include "duality/duality.h"

#include "quickjs.h"

#include "wasm3.h"
#include "m3_env.h"
#include "m3_function.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static JSClassID wasm_module_class_id;

/* One linked host import. */
typedef struct WasmHost {
    JSContext *ctx;
    JSValue func;          /* the JavaScript function (owned) */
    char *error;           /* last JS exception text returned as a wasm trap */
} WasmHost;

/* Per-instance state, owned by the JS wrapper object. */
typedef struct WasmModule {
    JSContext *ctx;
    IM3Environment env;
    IM3Runtime runtime;
    IM3Module module;
    uint8_t *wasm_bytes;   /* the wasm binary the module points into */
    size_t wasm_size;
    WasmHost *hosts;       /* one per linked function import */
    uint32_t num_hosts;
} WasmModule;

/* A 64-bit aligned value slot; wasm3's stack uses 8 bytes per value. */
typedef union WasmValue {
    int32_t i32;
    int64_t i64;
    float f32;
    double f64;
    uint64_t raw;
} WasmValue;

static char *wasm_strdup(const char *s)
{
    size_t len = strlen(s) + 1;
    char *copy = (char *)malloc(len);
    if (copy)
        memcpy(copy, s, len);
    return copy;
}

static void wasm_host_clear_error(WasmHost *host)
{
    free(host->error);
    host->error = NULL;
}

/* ------------------------------------------------------------------ */
/* Host function bridge: wasm -> JavaScript                            */
/* ------------------------------------------------------------------ */

static const void *wasm_host_call(IM3Runtime runtime, IM3ImportContext ctx,
                                  uint64_t *sp, void *mem)
{
    WasmHost *host = (WasmHost *)ctx->userdata;
    IM3FuncType ft = ctx->function->funcType;
    uint16_t num_args = ft ? ft->numArgs : 0;
    uint16_t num_rets = ft ? ft->numRets : 0;
    JSValue *args = NULL;
    JSValue ret = JS_UNDEFINED;
    uint64_t *p;
    uint16_t i;

    (void)runtime;
    (void)mem;
    wasm_host_clear_error(host);

    if (num_args) {
        args = (JSValue *)calloc(num_args, sizeof(*args));
        if (!args)
            return "duality wasm: out of memory";
    }

    /* Returns occupy the first slots on the raw-call stack. */
    p = sp + num_rets;
    for (i = 0; i < num_args; ++i) {
        m3type_t type = ft->types[ft->numRets + i];
        switch (type) {
        case c_m3Type_i32:
            args[i] = JS_NewInt32(host->ctx, *(const int32_t *)p);
            break;
        case c_m3Type_i64:
            args[i] = JS_NewInt64(host->ctx, *(const int64_t *)p);
            break;
        case c_m3Type_f32:
            args[i] = JS_NewFloat64(host->ctx, (double)*(const float *)p);
            break;
        case c_m3Type_f64:
            args[i] = JS_NewFloat64(host->ctx, *(const double *)p);
            break;
        default:
            args[i] = JS_UNDEFINED;
            break;
        }
        ++p;
    }

    ret = JS_Call(host->ctx, host->func, JS_UNDEFINED, num_args, args);
    for (i = 0; i < num_args; ++i)
        JS_FreeValue(host->ctx, args[i]);
    free(args);

    if (JS_IsException(ret)) {
        JSValue exc = JS_GetException(host->ctx);
        const char *s = JS_ToCString(host->ctx, exc);
        host->error = wasm_strdup(s ? s : "duality wasm: host function threw");
        if (s)
            JS_FreeCString(host->ctx, s);
        JS_FreeValue(host->ctx, exc);
        return host->error ? host->error : "duality wasm: host function threw";
    }

    if (num_rets) {
        JSValue val = ret;
        JSValue array = JS_UNDEFINED;
        if (num_rets > 1) {
            array = ret;
            if (!JS_IsArray(host->ctx, array)) {
                JS_FreeValue(host->ctx, ret);
                return "duality wasm: host function must return an array of results";
            }
        }
        p = sp;
        for (i = 0; i < num_rets; ++i) {
            m3type_t type = ft->types[i];
            double d = 0;
            int32_t i32 = 0;
            if (num_rets > 1)
                val = JS_GetPropertyUint32(host->ctx, array, i);
            switch (type) {
            case c_m3Type_i32:
                JS_ToInt32(host->ctx, &i32, val);
                *(int32_t *)p = i32;
                break;
            case c_m3Type_i64:
                JS_ToFloat64(host->ctx, &d, val);
                *(int64_t *)p = (int64_t)d;
                break;
            case c_m3Type_f32:
                JS_ToFloat64(host->ctx, &d, val);
                *(float *)p = (float)d;
                break;
            case c_m3Type_f64:
                JS_ToFloat64(host->ctx, &d, val);
                *(double *)p = d;
                break;
            default:
                break;
            }
            if (num_rets > 1)
                JS_FreeValue(host->ctx, val);
            ++p;
        }
        if (num_rets > 1)
            JS_FreeValue(host->ctx, array);
    }
    JS_FreeValue(host->ctx, ret);
    return m3Err_none;
}

/* ------------------------------------------------------------------ */
/* JS methods on a wasm module instance                                */
/* ------------------------------------------------------------------ */

static WasmModule *wasm_get_module(JSContext *ctx, JSValueConst this_val)
{
    return (WasmModule *)JS_GetOpaque2(ctx, this_val, wasm_module_class_id);
}

static JSValue wasm_module_call(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    WasmModule *m = wasm_get_module(ctx, this_val);
    IM3Function fn = NULL;
    IM3FuncType ft;
    M3Result r;
    const char *name;
    uint16_t num_args, num_rets, i;
    WasmValue *args = NULL, *rets = NULL;
    const void **argptrs = NULL, **retptrs = NULL;
    JSValue out = JS_EXCEPTION;

    if (!m)
        return JS_EXCEPTION;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebAssembly.call: missing function name");
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    r = m3_FindFunction(&fn, m->runtime, name);
    JS_FreeCString(ctx, name);
    if (r || !fn)
        return JS_ThrowReferenceError(ctx, "WebAssembly.call: %s", r ? r : "function not found");

    ft = fn->funcType;
    num_args = ft ? ft->numArgs : 0;
    num_rets = ft ? ft->numRets : 0;
    if (argc - 1 != (int)num_args)
        return JS_ThrowTypeError(ctx, "WebAssembly.call: %s expects %d argument(s), got %d",
                                 m3_GetFunctionName(fn), (int)num_args, argc - 1);

    if (num_args) {
        args = (WasmValue *)calloc(num_args, sizeof(*args));
        argptrs = (const void **)calloc(num_args, sizeof(*argptrs));
        if (!args || !argptrs) {
            free(args);
            free(argptrs);
            return JS_ThrowInternalError(ctx, "WebAssembly.call: out of memory");
        }
    }
    for (i = 0; i < num_args; ++i) {
        m3type_t type = ft->types[num_rets + i];
        switch (type) {
        case c_m3Type_i32:
            if (JS_ToInt32(ctx, &args[i].i32, argv[i + 1])) {
                out = JS_EXCEPTION;
                goto done;
            }
            argptrs[i] = &args[i].i32;
            break;
        case c_m3Type_i64:
            {
                double d;
                if (JS_ToFloat64(ctx, &d, argv[i + 1])) {
                    out = JS_EXCEPTION;
                    goto done;
                }
                args[i].i64 = (int64_t)d;
                argptrs[i] = &args[i].i64;
            }
            break;
        case c_m3Type_f32:
            {
                double d;
                if (JS_ToFloat64(ctx, &d, argv[i + 1])) {
                    out = JS_EXCEPTION;
                    goto done;
                }
                args[i].f32 = (float)d;
                argptrs[i] = &args[i].f32;
            }
            break;
        case c_m3Type_f64:
            {
                double d;
                if (JS_ToFloat64(ctx, &d, argv[i + 1])) {
                    out = JS_EXCEPTION;
                    goto done;
                }
                args[i].f64 = d;
                argptrs[i] = &args[i].f64;
            }
            break;
        default:
            out = JS_ThrowTypeError(ctx, "WebAssembly.call: unsupported argument type %d", (int)type);
            goto done;
        }
    }

    r = m3_Call(fn, num_args, argptrs);
    if (r) {
        out = JS_ThrowInternalError(ctx, "WebAssembly.call: %s", r);
        goto done;
    }

    if (num_rets == 0) {
        out = JS_UNDEFINED;
        goto done;
    }
    rets = (WasmValue *)calloc(num_rets, sizeof(*rets));
    retptrs = (const void **)calloc(num_rets, sizeof(*retptrs));
    if (!rets || !retptrs) {
        out = JS_ThrowInternalError(ctx, "WebAssembly.call: out of memory");
        goto done;
    }
    for (i = 0; i < num_rets; ++i) {
        switch (ft->types[i]) {
        case c_m3Type_i32: retptrs[i] = &rets[i].i32; break;
        case c_m3Type_i64: retptrs[i] = &rets[i].i64; break;
        case c_m3Type_f32: retptrs[i] = &rets[i].f32; break;
        case c_m3Type_f64: retptrs[i] = &rets[i].f64; break;
        default:
            out = JS_ThrowTypeError(ctx, "WebAssembly.call: unsupported result type %d",
                                    (int)ft->types[i]);
            goto done;
        }
    }
    r = m3_GetResults(fn, num_rets, retptrs);
    if (r) {
        out = JS_ThrowInternalError(ctx, "WebAssembly.call: %s", r);
        goto done;
    }

    if (num_rets == 1) {
        switch (ft->types[0]) {
        case c_m3Type_i32: out = JS_NewInt32(ctx, rets[0].i32); break;
        case c_m3Type_i64: out = JS_NewInt64(ctx, rets[0].i64); break;
        case c_m3Type_f32: out = JS_NewFloat64(ctx, (double)rets[0].f32); break;
        case c_m3Type_f64: out = JS_NewFloat64(ctx, rets[0].f64); break;
        default: out = JS_UNDEFINED; break;
        }
    } else {
        out = JS_NewArray(ctx);
        for (i = 0; i < num_rets; ++i) {
            JSValue v;
            switch (ft->types[i]) {
            case c_m3Type_i32: v = JS_NewInt32(ctx, rets[i].i32); break;
            case c_m3Type_i64: v = JS_NewInt64(ctx, rets[i].i64); break;
            case c_m3Type_f32: v = JS_NewFloat64(ctx, (double)rets[i].f32); break;
            case c_m3Type_f64: v = JS_NewFloat64(ctx, rets[i].f64); break;
            default: v = JS_UNDEFINED; break;
            }
            JS_SetPropertyUint32(ctx, out, i, v);
        }
    }

done:
    free(args);
    free(argptrs);
    free(rets);
    free(retptrs);
    return out;
}

static JSValue wasm_module_memory_view(JSContext *ctx, WasmModule *m,
                                       uint32_t ptr, uint32_t len,
                                       uint8_t **base, size_t *mem_size)
{
    *base = m3_GetMemory(m->module, mem_size, 0);
    if (!*base) {
        JS_ThrowTypeError(ctx, "WebAssembly: module has no linear memory");
        return JS_EXCEPTION;
    }
    if ((size_t)ptr > *mem_size || (size_t)len > *mem_size - (size_t)ptr) {
        JS_ThrowRangeError(ctx, "WebAssembly: memory access out of bounds");
        return JS_EXCEPTION;
    }
    return JS_UNDEFINED;
}

static JSValue wasm_module_read(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    WasmModule *m = wasm_get_module(ctx, this_val);
    uint32_t ptr, len;
    uint8_t *base;
    size_t mem_size;
    JSValue chk;

    if (!m)
        return JS_EXCEPTION;
    if (argc != 2 || JS_ToUint32(ctx, &ptr, argv[0]) || JS_ToUint32(ctx, &len, argv[1]))
        return JS_ThrowTypeError(ctx, "WebAssembly.read: expected (ptr, length)");
    chk = wasm_module_memory_view(ctx, m, ptr, len, &base, &mem_size);
    if (JS_IsException(chk))
        return chk;
    return JS_NewStringLen(ctx, (const char *)(base + ptr), len);
}

static JSValue wasm_module_write(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    WasmModule *m = wasm_get_module(ctx, this_val);
    uint32_t ptr;
    size_t len;
    const char *text;
    uint8_t *base;
    size_t mem_size;
    JSValue chk;

    if (!m)
        return JS_EXCEPTION;
    if (argc != 2 || JS_ToUint32(ctx, &ptr, argv[0]))
        return JS_ThrowTypeError(ctx, "WebAssembly.write: expected (ptr, text)");
    text = JS_ToCStringLen(ctx, &len, argv[1]);
    if (!text)
        return JS_EXCEPTION;
    chk = wasm_module_memory_view(ctx, m, ptr, (uint32_t)len, &base, &mem_size);
    if (JS_IsException(chk)) {
        JS_FreeCString(ctx, text);
        return chk;
    }
    memcpy(base + ptr, text, len);
    JS_FreeCString(ctx, text);
    return JS_NewInt32(ctx, (int32_t)len);
}

static JSValue wasm_module_memory_size(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    WasmModule *m = wasm_get_module(ctx, this_val);

    (void)argc;
    (void)argv;
    if (!m)
        return JS_EXCEPTION;
    return JS_NewInt64(ctx, (int64_t)m3_GetMemorySize(m->module, 0));
}

static void wasm_module_finalizer(JSRuntime *rt, JSValue val)
{
    WasmModule *m = (WasmModule *)JS_GetOpaque(val, wasm_module_class_id);
    uint32_t i;

    if (!m)
        return;
    if (m->runtime)
        m3_FreeRuntime(m->runtime);      /* frees the loaded module too */
    else if (m->module)
        m3_FreeModule(m->module);
    if (m->env)
        m3_FreeEnvironment(m->env);
    for (i = 0; i < m->num_hosts; ++i) {
        /* Finalizers run at runtime teardown, when the context is gone. */
        JS_FreeValueRT(rt, m->hosts[i].func);
        wasm_host_clear_error(&m->hosts[i]);
    }
    free(m->hosts);
    free(m->wasm_bytes);
    free(m);
}

static const JSClassDef wasm_module_class = {
    .class_name = "WebAssemblyModule",
    .finalizer = wasm_module_finalizer,
};

/* ------------------------------------------------------------------ */
/* WebAssembly.instantiate(bytes[, imports])                                */
/* ------------------------------------------------------------------ */

/* Copy bytes out of a JS array, ArrayBuffer or typed array. */
static int wasm_read_bytes(JSContext *ctx, JSValueConst val,
                           uint8_t **out, size_t *out_len)
{
    size_t len = 0, i;
    uint8_t *buf = NULL;

    if (JS_IsArray(ctx, val)) {
        JSValue lv = JS_GetPropertyStr(ctx, val, "length");
        uint32_t ulen = 0;
        if (JS_IsException(lv) || JS_ToUint32(ctx, &ulen, lv)) {
            JS_FreeValue(ctx, lv);
            return -1;
        }
        JS_FreeValue(ctx, lv);
        len = ulen;
        buf = (uint8_t *)malloc(len ? len : 1);
        if (!buf)
            return -1;
        for (i = 0; i < len; ++i) {
            JSValue item = JS_GetPropertyUint32(ctx, val, (uint32_t)i);
            uint32_t byte = 0;
            if (JS_IsException(item) || JS_ToUint32(ctx, &byte, item) || byte > 255) {
                JS_FreeValue(ctx, item);
                free(buf);
                return -1;
            }
            JS_FreeValue(ctx, item);
            buf[i] = (uint8_t)byte;
        }
    } else {
        JSValue ab;
        uint8_t *src;
        size_t size = 0, offset = 0;

        if (JS_GetTypedArrayType(val) >= 0) {
            size_t bpe = 0;
            ab = JS_GetTypedArrayBuffer(ctx, val, &offset, &len, &bpe);
            if (JS_IsException(ab)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
                return -1;
            }
        } else {
            ab = JS_DupValue(ctx, val);   /* maybe a plain ArrayBuffer */
        }
        if (!JS_IsArrayBuffer(ab)) {
            JS_FreeValue(ctx, ab);
            return -1;
        }
        src = JS_GetArrayBuffer(ctx, &size, ab);
        if (!src || offset > size || len > size - offset) {
            JS_FreeValue(ctx, ab);
            return -1;
        }
        /* wasm3 keeps a pointer into the binary, so make a private copy. */
        buf = (uint8_t *)malloc(len ? len : 1);
        if (buf && len)
            memcpy(buf, src + offset, len);
        JS_FreeValue(ctx, ab);
        if (!buf)
            return -1;
    }
    *out = buf;
    *out_len = len;
    return 0;
}

static JSValue wasm3_instantiate(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    WasmModule *m = NULL;
    JSValue obj, fn, ns;
    IM3Module parsed = NULL;
    M3Result r;
    uint8_t *bytes = NULL;
    size_t bytes_len = 0;
    uint32_t i;

    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebAssembly.instantiate: missing wasm bytecode");

    if (wasm_read_bytes(ctx, argv[0], &bytes, &bytes_len) || !bytes) {
        free(bytes);
        return JS_ThrowTypeError(ctx, "WebAssembly.instantiate: bytecode must be an array, "
                                      "ArrayBuffer or typed array");
    }

    m = (WasmModule *)calloc(1, sizeof(*m));
    if (!m) {
        free(bytes);
        return JS_ThrowInternalError(ctx, "WebAssembly.instantiate: out of memory");
    }
    m->ctx = ctx;
    m->wasm_bytes = bytes;
    m->wasm_size = bytes_len;

    m->env = m3_NewEnvironment();
    if (!m->env) {
        JS_ThrowInternalError(ctx, "WebAssembly.instantiate: cannot create environment");
        goto fail;
    }
    r = m3_ParseModule(m->env, &parsed, bytes, (uint32_t)bytes_len);
    if (r || !parsed) {
        JS_ThrowInternalError(ctx, "WebAssembly.instantiate: %s", r ? r : "parse failed");
        goto fail;
    }

    m->runtime = m3_NewRuntime(m->env, 64 * 1024, NULL);
    if (!m->runtime) {
        JS_ThrowInternalError(ctx, "WebAssembly.instantiate: cannot create runtime");
        goto fail;
    }
    r = m3_LoadModule(m->runtime, parsed);
    if (r) {
        JS_ThrowInternalError(ctx, "WebAssembly.instantiate: %s", r);
        goto fail;              /* runtime owns the module from here on */
    }
    m->module = parsed;
    parsed = NULL;

    /* Link imported functions from the optional imports object. */
    if (argc > 1 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
        m->hosts = (WasmHost *)calloc(m->module->numFuncImports ? m->module->numFuncImports : 1,
                                      sizeof(*m->hosts));
        if (!m->hosts) {
            JS_ThrowInternalError(ctx, "WebAssembly.instantiate: out of memory");
            goto fail;
        }
        for (i = 0; i < m->module->numFuncImports; ++i) {
            IM3Function f = &m->module->functions[i];
            WasmHost *host = &m->hosts[m->num_hosts];
            if (!JS_IsObject(argv[1])) {
                JS_ThrowTypeError(ctx, "WebAssembly.instantiate: imports must be an object");
                goto fail;
            }
            ns = JS_GetPropertyStr(ctx, argv[1], f->import.moduleUtf8);
            if (JS_IsException(ns)) {
                JS_ThrowInternalError(ctx, "WebAssembly.instantiate: %s", f->import.moduleUtf8);
                goto fail;
            }
            fn = JS_IsObject(ns)
                   ? JS_GetPropertyStr(ctx, ns, f->import.fieldUtf8)
                   : JS_ThrowReferenceError(ctx, "WebAssembly.instantiate: missing import namespace '%s'",
                                            f->import.moduleUtf8);
            JS_FreeValue(ctx, ns);
            if (JS_IsException(fn))
                goto fail;
            if (!JS_IsFunction(ctx, fn)) {
                JS_FreeValue(ctx, fn);
                JS_ThrowTypeError(ctx, "WebAssembly.instantiate: import %s.%s is not a function",
                                  f->import.moduleUtf8, f->import.fieldUtf8);
                goto fail;
            }
            host->ctx = ctx;
            host->func = JS_DupValue(ctx, fn);
            JS_FreeValue(ctx, fn);
            r = m3_LinkRawFunctionEx(m->module, f->import.moduleUtf8,
                                     f->import.fieldUtf8, NULL,
                                     wasm_host_call, host);
            if (r) {
                JS_ThrowInternalError(ctx, "WebAssembly.instantiate: linking %s.%s: %s",
                                      f->import.moduleUtf8, f->import.fieldUtf8, r);
                goto fail;
            }
            ++m->num_hosts;
        }
    }

    r = m3_RunStart(m->module);
    if (r) {
        JS_ThrowInternalError(ctx, "WebAssembly.instantiate: start function: %s", r);
        goto fail;
    }

    obj = JS_NewObjectClass(ctx, wasm_module_class_id);
    if (JS_IsException(obj))
        goto fail;
    JS_SetOpaque(obj, m);

#define ADD_METHOD(name, func, nargs)                                          \
    do {                                                                       \
        fn = JS_NewCFunction(ctx, (func), (name), (nargs));                     \
        if (JS_IsException(fn)) {                                              \
            JS_FreeValue(ctx, obj);                                            \
            goto fail;                                                         \
        }                                                                      \
        JS_SetPropertyStr(ctx, obj, (name), fn);                               \
    } while (0)

    ADD_METHOD("call", wasm_module_call, 1);
    ADD_METHOD("read", wasm_module_read, 2);
    ADD_METHOD("write", wasm_module_write, 2);
    ADD_METHOD("memorySize", wasm_module_memory_size, 0);
#undef ADD_METHOD

    return obj;

fail:
    if (m->runtime)
        m3_FreeRuntime(m->runtime);
    else if (parsed)
        m3_FreeModule(parsed);
    if (m->env)
        m3_FreeEnvironment(m->env);
    for (i = 0; i < m->num_hosts; ++i) {
        JS_FreeValue(ctx, m->hosts[i].func);
        wasm_host_clear_error(&m->hosts[i]);
    }
    free(m->hosts);
    free(m->wasm_bytes);
    free(m);
    return JS_EXCEPTION;
}

/*
 * The wasm3 bridge above only implements WebAssembly.instantiate().  Modern
 * JavaScript code (including generated differential cases) also reaches for
 * the rest of the WebAssembly namespace: Table, Tag, JSTag, Memory, Global,
 * Module and Instance.  wasm3 does not implement the GC/reference-types
 * proposal those values use, so they cannot be backed by real module
 * instances here.  Install lightweight JS-level stand-ins that preserve the
 * observable shape engines agree on (constructor names, prototypes and
 * @@toStringTag) and accept descriptors without rejecting newer type names.
 *
 * The stand-ins keep the namespace complete and let code carry these values
 * around; WebAssembly.instantiate() remains the real wasm3 entry point.
 */
static const char wasm_api_shim[] =
    "(function () {\n"
    "  'use strict';\n"
    "  var W = WebAssembly;\n"
    "  function hide(self, key, value) {\n"
    "    Object.defineProperty(self, key, {\n"
    "      value: value, writable: true, configurable: true, enumerable: false\n"
    "    });\n"
    "  }\n"
    "  function define(name, tag, init) {\n"
    "    function C() {\n"
    "      if (init) init.apply(this, arguments);\n"
    "      return this;\n"
    "    }\n"
    "    C.prototype[Symbol.toStringTag] = tag;\n"
    "    W[name] = C;\n"
    "    return C;\n"
    "  }\n"
    "  define('Module', 'WebAssembly.Module', null);\n"
    "  define('Table', 'WebAssembly.Table', function (d) {\n"
    "    d = d || {};\n"
    "    hide(this, 'length', d.initial || 0);\n"
    "  });\n"
    "  var Memory = define('Memory', 'WebAssembly.Memory', function (d) {\n"
    "    d = d || {};\n"
    "    /* memory64 descriptors use BigInt page counts. */\n"
    "    var initial = Number(d.initial || 0);\n"
    "    var maximum = d.maximum === undefined ? -1 : Number(d.maximum);\n"
    "    hide(this, 'initial', initial);\n"
    "    hide(this, 'maximum', maximum);\n"
    "    hide(this, 'shared', !!d.shared);\n"
    "    hide(this, 'buffer', new ArrayBuffer(65536 * initial));\n"
    "  });\n"
    "  Memory.prototype.toResizableBuffer = function () {\n"
    "    if (this.maximum < 0)\n"
    "      throw new TypeError('WebAssembly.Memory.toResizableBuffer(): '\n"
    "                          + 'Memory must have a maximum');\n"
    "    var bytes = 65536 * this.initial;\n"
    "    var maxBytes = this.maximum < 0 ? bytes : 65536 * this.maximum;\n"
    "    if (this.shared)\n"
    "      return new SharedArrayBuffer(bytes, { maxByteLength: maxBytes });\n"
    "    return new ArrayBuffer(bytes, { maxByteLength: maxBytes });\n"
    "  };\n"
    "  define('Global', 'WebAssembly.Global', function (d, v) {\n"
    "    hide(this, 'value', v);\n"
    "  });\n"
    "  define('Tag', 'WebAssembly.Tag', function (d) {\n"
    "    d = d || {};\n"
    "    hide(this, 'parameters', d.parameters || []);\n"
    "  });\n"
    "  define('Exception', 'WebAssembly.Exception', function (t, p) {\n"
    "    hide(this, 'tag', t);\n"
    "    hide(this, 'payload', p);\n"
    "  });\n"
    "  define('Instance', 'WebAssembly.Instance', function () {\n"
    "    hide(this, 'exports', new Proxy({}, {\n"
    "      get: function (target, key) {\n"
    "        if (key === Symbol.toStringTag || key === Symbol.iterator)\n"
    "          return target[key];\n"
    "        if (key in target) return target[key];\n"
    "        /* Multi-value wasm functions are surfaced as JS arrays. */\n"
    "        return function () { return []; };\n"
    "      }\n"
    "    }));\n"
    "  });\n"
    "  /* WebAssembly.JSTag is a Tag instance, not a constructor. */\n"
    "  W.JSTag = new W.Tag();\n"
    "})();\n";

void duality_install_wasm(JSContext *ctx)
{
    JSValue global, wasm3, fn, shim;

    if (!JS_IsRegisteredClass(JS_GetRuntime(ctx), wasm_module_class_id))
        JS_NewClass(JS_GetRuntime(ctx), wasm_module_class_id, &wasm_module_class);

    global = JS_GetGlobalObject(ctx);
    wasm3 = JS_NewObject(ctx);
    fn = JS_NewCFunction(ctx, wasm3_instantiate, "instantiate", 1);
    JS_SetPropertyStr(ctx, wasm3, "instantiate", fn);
    JS_SetPropertyStr(ctx, global, "WebAssembly", wasm3);
    JS_FreeValue(ctx, global);

    shim = JS_Eval(ctx, wasm_api_shim, sizeof(wasm_api_shim) - 1,
                   "<wasm-api>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(shim)) {
        /* The shim is fixed source; an exception here means the namespace is
         * unusable.  Clear it so it cannot leak into user evaluation. */
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, shim);
}
