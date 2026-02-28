/*
 * lc-api-key.c - Boxed type for REST API key with scoped permissions
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

struct _LcApiKey {
    gchar  *name;
    gchar  *key;
    GStrv   scopes;          /* NULL-terminated array */
    gchar  *rate_limit;      /* nullable, e.g. "60/min" */
    GStrv   allowed_ips;     /* nullable, CIDR notation */
};

G_DEFINE_BOXED_TYPE(LcApiKey, lc_api_key,
                    lc_api_key_copy,
                    lc_api_key_free)

LcApiKey *
lc_api_key_new(
    const gchar *name,
    const gchar *key,
    GStrv        scopes,
    const gchar *rate_limit,
    GStrv        allowed_ips
){
    LcApiKey *ak;

    g_return_val_if_fail(name != NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);
    g_return_val_if_fail(scopes != NULL, NULL);

    ak = g_slice_new0(LcApiKey);
    ak->name        = g_strdup(name);
    ak->key         = g_strdup(key);
    ak->scopes      = g_strdupv(scopes);
    ak->rate_limit  = g_strdup(rate_limit);
    ak->allowed_ips = g_strdupv(allowed_ips);

    return ak;
}

LcApiKey *
lc_api_key_copy(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);

    return lc_api_key_new(ak->name, ak->key, ak->scopes,
                          ak->rate_limit, ak->allowed_ips);
}

void
lc_api_key_free(LcApiKey *ak)
{
    if (ak == NULL)
        return;

    g_free(ak->name);
    g_free(ak->key);
    g_strfreev(ak->scopes);
    g_free(ak->rate_limit);
    g_strfreev(ak->allowed_ips);
    g_slice_free(LcApiKey, ak);
}

const gchar *
lc_api_key_get_name(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);
    return ak->name;
}

const gchar *
lc_api_key_get_key(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);
    return ak->key;
}

GStrv
lc_api_key_get_scopes(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);
    return ak->scopes;
}

const gchar *
lc_api_key_get_rate_limit(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);
    return ak->rate_limit;
}

GStrv
lc_api_key_get_allowed_ips(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);
    return ak->allowed_ips;
}

gboolean
lc_api_key_has_scope(const LcApiKey *ak, const gchar *scope)
{
    guint i;

    g_return_val_if_fail(ak != NULL, FALSE);
    g_return_val_if_fail(scope != NULL, FALSE);

    if (ak->scopes == NULL)
        return FALSE;

    for (i = 0; ak->scopes[i] != NULL; i++) {
        if (g_str_equal(ak->scopes[i], "*") ||
            g_str_equal(ak->scopes[i], scope))
        {
            return TRUE;
        }
    }

    return FALSE;
}
