/*
 * lc-api-key.h - Boxed type for REST API key with scoped permissions
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_API_KEY (lc_api_key_get_type())

GType lc_api_key_get_type(void) G_GNUC_CONST;

/**
 * lc_api_key_new:
 * @name: human-readable key name (for logging/auditing)
 * @key: the secret token value
 * @scopes: (element-type utf8): array of scope strings (e.g. "read", "send", "*")
 * @rate_limit: (nullable): rate limit spec (e.g. "60/min", "1000/hour")
 * @allowed_ips: (nullable) (element-type utf8): CIDR ranges (e.g. "192.168.1.0/24")
 *
 * Creates a new API key definition.  All parameters are deep-copied.
 *
 * Returns: (transfer full): a new #LcApiKey
 */
LcApiKey *
lc_api_key_new(
    const gchar *name,
    const gchar *key,
    GStrv        scopes,
    const gchar *rate_limit,
    GStrv        allowed_ips
);

LcApiKey *   lc_api_key_copy(const LcApiKey *ak);
void         lc_api_key_free(LcApiKey *ak);

const gchar * lc_api_key_get_name(const LcApiKey *ak);
const gchar * lc_api_key_get_key(const LcApiKey *ak);
/**
 * lc_api_key_get_scopes:
 * @ak: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
GStrv         lc_api_key_get_scopes(const LcApiKey *ak);
const gchar * lc_api_key_get_rate_limit(const LcApiKey *ak);
/**
 * lc_api_key_get_allowed_ips:
 * @ak: the instance to query
 *
 * Returns: (transfer none) (nullable): the borrowed value; valid while the instance is unchanged
 */
GStrv         lc_api_key_get_allowed_ips(const LcApiKey *ak);

/**
 * lc_api_key_has_scope:
 * @ak: an #LcApiKey
 * @scope: the scope to check (e.g. "send", "read")
 *
 * Checks whether this key has the given scope.  The wildcard
 * scope "*" grants access to everything.
 *
 * Returns: %TRUE if the key has the scope
 */
gboolean lc_api_key_has_scope(const LcApiKey *ak, const gchar *scope);

/**
 * lc_api_key_set_session_key:
 * @ak: an #LcApiKey
 * @session_key: (nullable): the session to bind to, or %NULL to unbind
 *
 * Binds this key to a single session.  A bound key sees only that
 * session's inbox items and subagent jobs, and cannot widen the filter
 * by naming another session in a request.
 *
 * The binding is a *session key*, not a credential -- the credential is
 * the key string itself, which is minted randomly per session.  Session
 * keys look like `matrix:!room:server:@user`: everyone in the room knows
 * one and agents quote them into chat constantly, so a session key alone
 * must never be enough to act as that session.
 *
 * Since: 0.25.0
 */
void lc_api_key_set_session_key(LcApiKey *ak, const gchar *session_key);

/**
 * lc_api_key_get_session_key:
 * @ak: an #LcApiKey
 *
 * Returns: (transfer none) (nullable): the bound session key, or %NULL
 *   for an unbound (operator) key
 *
 * Since: 0.25.0
 */
const gchar * lc_api_key_get_session_key(const LcApiKey *ak);

/**
 * lc_api_key_set_expires_at:
 * @ak: an #LcApiKey
 * @expires_at: unix seconds, or 0 for a key that never expires
 *
 * Since: 0.25.0
 */
void lc_api_key_set_expires_at(LcApiKey *ak, gint64 expires_at);

/**
 * lc_api_key_get_expires_at:
 * @ak: an #LcApiKey
 *
 * Returns: unix seconds, or 0 when the key never expires
 *
 * Since: 0.25.0
 */
gint64 lc_api_key_get_expires_at(const LcApiKey *ak);

/**
 * lc_api_key_is_expired:
 * @ak: an #LcApiKey
 * @now: unix seconds to compare against, or 0 to use the current time
 *
 * @now is a parameter rather than always being read from the clock so a
 * test can pin it; passing 0 is the normal case.
 *
 * Returns: %TRUE if the key has an expiry and it has passed
 *
 * Since: 0.25.0
 */
gboolean lc_api_key_is_expired(const LcApiKey *ak, gint64 now);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcApiKey, lc_api_key_free)

G_END_DECLS
