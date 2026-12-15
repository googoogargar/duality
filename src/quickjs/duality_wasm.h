#ifndef DUALITY_WASM_H
#define DUALITY_WASM_H

#include "quickjs.h"

/* Install the WebAssembly global (interpreter-only wasm3 bridge) into a context. */
void duality_install_wasm(JSContext *ctx);

#endif /* DUALITY_WASM_H */
