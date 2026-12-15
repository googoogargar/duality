#ifndef DUALITY_SHADOWREALM_H
#define DUALITY_SHADOWREALM_H

#include "quickjs.h"

/* Private header: not part of the public duality API. */

/* Install the ShadowRealm global into a context. */
void duality_install_shadowrealm(JSContext *ctx);

/* Internal context-scope helpers, defined in quickjs.c.  See the comment
 * next to their definitions for the ownership rules. */
void js_realm_swap_scope(JSContext *ctx, JSValueConst global,
                         JSValueConst global_var,
                         JSValue *out_old_global, JSValue *out_old_global_var);
void js_realm_restore_scope(JSContext *ctx, JSValue old_global,
                            JSValue old_global_var);
JSValue js_realm_new_global_object(JSContext *ctx, JSValueConst proto);

#endif /* DUALITY_SHADOWREALM_H */
