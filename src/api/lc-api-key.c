/*
 * lc-api-key.c - Boxed type for REST API key with scoped permissions
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "api/lc-api-key-private.h"

struct _LcApiKey {
    gchar  *name;
    gchar  *key;
    GStrv   scopes;          /* NULL-terminated array */
    gchar  *rate_limit;      /* nullable, e.g. "60/min" */
    GStrv   allowed_ips;     /* nullable, CIDR notation */
    gchar  *session_key;     /* nullable; binds the key to one session */
    gint64  expires_at;      /* unix seconds, 0 = never */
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

void
lc_api_key_set_session_key(LcApiKey *ak, const gchar *session_key)
{
    g_return_if_fail(ak != NULL);

    g_free(ak->session_key);
    ak->session_key = g_strdup(session_key);
}

const gchar *
lc_api_key_get_session_key(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);
    return ak->session_key;
}

void
lc_api_key_set_expires_at(LcApiKey *ak, gint64 expires_at)
{
    g_return_if_fail(ak != NULL);
    ak->expires_at = expires_at;
}

gint64
lc_api_key_get_expires_at(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, 0);
    return ak->expires_at;
}

gboolean
lc_api_key_is_expired(const LcApiKey *ak, gint64 now)
{
    g_return_val_if_fail(ak != NULL, TRUE);

    if (ak->expires_at <= 0)
        return FALSE;

    if (now <= 0)
        now = g_get_real_time() / G_USEC_PER_SEC;

    return now >= ak->expires_at;
}

LcApiKey *
lc_api_key_copy(const LcApiKey *ak)
{
    g_return_val_if_fail(ak != NULL, NULL);

    LcApiKey *copy = lc_api_key_new(ak->name, ak->key, ak->scopes,
                                    ak->rate_limit, ak->allowed_ips);

    /* Carrying these across a copy is not optional: a copy that dropped
     * them would be an unbound, never-expiring version of a key that was
     * deliberately scoped to one session and one lifetime. */
    if (copy != NULL) {
        copy->session_key = g_strdup(ak->session_key);
        copy->expires_at  = ak->expires_at;
    }

    return copy;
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
    g_free(ak->session_key);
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

/* ------------------------------------------------------------------ */
/* Rate-limit bucket                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    gint64  window_start;    /* monotonic seconds */
    guint   count;           /* requests in current window */
    guint   limit;           /* max per window */
    guint   window_seconds;  /* window duration */
} RateBucket;

static RateBucket *
rate_bucket_new(guint limit, guint window_seconds)
{
    RateBucket *b;

    b = g_slice_new0(RateBucket);
    b->limit          = limit;
    b->window_seconds = window_seconds;
    b->window_start   = g_get_monotonic_time() / G_USEC_PER_SEC;
    b->count          = 0;

    return b;
}

static void
rate_bucket_free(gpointer p)
{
    if (p != NULL)
        g_slice_free(RateBucket, p);
}

/* Returns TRUE if the request is allowed. */
static gboolean
rate_bucket_check(RateBucket *b)
{
    gint64 now;

    now = g_get_monotonic_time() / G_USEC_PER_SEC;

    /* Reset window if expired */
    if (now - b->window_start >= (gint64)b->window_seconds) {
        b->window_start = now;
        b->count = 0;
    }

    if (b->count >= b->limit)
        return FALSE;

    b->count++;
    return TRUE;
}

/* Parse "60/min" or "1000/hour" → (limit, window_seconds). */
static gboolean
parse_rate_limit(const gchar *spec, guint *out_limit, guint *out_window)
{
    gchar **parts;
    gboolean ok = FALSE;

    if (spec == NULL || spec[0] == '\0')
        return FALSE;

    parts = g_strsplit(spec, "/", 2);
    if (parts[0] != NULL && parts[1] != NULL) {
        gint64 n;

        n = g_ascii_strtoll(parts[0], NULL, 10);
        if (n > 0) {
            *out_limit = (guint)n;
            if (g_str_equal(parts[1], "min")) {
                *out_window = 60;
                ok = TRUE;
            } else if (g_str_equal(parts[1], "hour")) {
                *out_window = 3600;
                ok = TRUE;
            } else if (g_str_equal(parts[1], "sec")) {
                *out_window = 1;
                ok = TRUE;
            }
        }
    }
    g_strfreev(parts);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Shared key checks (VENTURE #799)                                    */
/*                                                                     */
/* The API server enforced allowed_ips and rate_limit; the bridge read */
/* the same keys and enforced neither, so a key limited to one address */
/* was accepted from anywhere on the bridge.  One copy, here.          */
/* ------------------------------------------------------------------ */

struct _LcApiRateLimiter {
    GHashTable *buckets;   /* key name -> RateBucket* */
};

LcApiRateLimiter *
lc_api_rate_limiter_new(void)
{
    LcApiRateLimiter *self = g_new0(LcApiRateLimiter, 1);

    self->buckets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          rate_bucket_free);
    return self;
}

void
lc_api_rate_limiter_free(LcApiRateLimiter *self)
{
    if (self == NULL)
        return;
    g_hash_table_unref(self->buckets);
    g_free(self);
}

gboolean
lc_api_rate_limiter_check(
    LcApiRateLimiter *self,
    const LcApiKey   *ak
){
    const gchar *spec;
    const gchar *name;
    RateBucket  *bucket;

    g_return_val_if_fail(self != NULL, TRUE);
    g_return_val_if_fail(ak != NULL, TRUE);

    spec = lc_api_key_get_rate_limit(ak);
    if (spec == NULL)
        return TRUE;     /* no limit configured */

    name = lc_api_key_get_name(ak);
    bucket = (RateBucket *)g_hash_table_lookup(self->buckets, name);

    if (bucket == NULL) {
        guint limit, window;

        if (!parse_rate_limit(spec, &limit, &window))
            return TRUE;     /* no limit; warned about when it was read */

        bucket = rate_bucket_new(limit, window);
        g_hash_table_insert(self->buckets, g_strdup(name), bucket);
    }

    return rate_bucket_check(bucket);
}

void
lc_api_key_warn_rate_limit(
    const LcApiKey *ak,
    const gchar    *path
){
    guint limit, window;

    if (ak->rate_limit == NULL ||
        parse_rate_limit(ak->rate_limit, &limit, &window))
        return;
    g_warning("%s: key '%s': rate_limit '%s' is not understood, so the key "
              "has NO limit; write it as COUNT/sec, COUNT/min or COUNT/hour",
              path, ak->name, ak->rate_limit);
}

guint
lc_api_rate_limiter_retry_after(
    LcApiRateLimiter *self,
    const LcApiKey   *ak
){
    RateBucket *bucket;
    gint64      left;

    g_return_val_if_fail(self != NULL, 1);
    g_return_val_if_fail(ak != NULL, 1);

    bucket = g_hash_table_lookup(self->buckets, lc_api_key_get_name(ak));
    if (bucket == NULL)
        return 1;
    left = bucket->window_start + (gint64)bucket->window_seconds -
           g_get_monotonic_time() / G_USEC_PER_SEC;
    return (guint)MAX(left, 1);
}

gboolean
lc_api_key_allows_address(
    const LcApiKey *ak,
    GSocketAddress *remote
){
    GStrv         allowed;
    GInetAddress *inet_addr;
    guint         i;

    g_return_val_if_fail(ak != NULL, FALSE);

    allowed = lc_api_key_get_allowed_ips(ak);
    if (allowed == NULL || allowed[0] == NULL)
        return TRUE;     /* no allowlist = allow all */

    if (remote == NULL || !G_IS_INET_SOCKET_ADDRESS(remote))
        return FALSE;

    inet_addr = g_inet_socket_address_get_address(
        G_INET_SOCKET_ADDRESS(remote));

    for (i = 0; allowed[i] != NULL; i++) {
        g_autoptr(GInetAddressMask) mask = NULL;

        mask = g_inet_address_mask_new_from_string(allowed[i], NULL);
        if (mask != NULL && g_inet_address_mask_matches(mask, inet_addr))
            return TRUE;
    }

    return FALSE;
}
