/*
 * lc-api-key-private.h - Library-internal checks on an #LcApiKey
 *
 * Not installed and not part of the GIR.  Include after libreclaw.h.
 * Shared by the API server and the bridge listener, which read the same
 * keys and must hold them to the same rules (VENTURE #799).
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_API_KEY_PRIVATE_H
#define LC_API_KEY_PRIVATE_H

#include <gio/gio.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/* Per key name request counters for a key's rate_limit ("60/min"). */
typedef struct _LcApiRateLimiter LcApiRateLimiter;

G_GNUC_INTERNAL LcApiRateLimiter *lc_api_rate_limiter_new(void);
G_GNUC_INTERNAL void lc_api_rate_limiter_free(LcApiRateLimiter *self);

/*
 * lc_api_rate_limiter_check:
 *
 * Counts one use of @ak and says whether it is within its rate_limit.
 * A key with no (or an unparseable) limit is always within it.
 */
G_GNUC_INTERNAL gboolean lc_api_rate_limiter_check(LcApiRateLimiter *self,
                                                   const LcApiKey   *ak);

/*
 * lc_api_key_warn_rate_limit:
 *
 * Warns when @ak, read from @path, has a rate_limit this cannot read:
 * such a key has no limit (VENTURE #1002).  Called where keys are loaded.
 */
G_GNUC_INTERNAL void lc_api_key_warn_rate_limit(const LcApiKey *ak,
                                                const gchar    *path);

/*
 * lc_api_rate_limiter_retry_after:
 *
 * How many seconds until a use of @ak that was refused is counted
 * afresh, at least 1: what Retry-After says.
 */
G_GNUC_INTERNAL guint lc_api_rate_limiter_retry_after(LcApiRateLimiter *self,
                                                      const LcApiKey   *ak);

/*
 * lc_api_key_allows_address:
 *
 * Whether @remote is inside @ak's allowed_ips (CIDR masks).  A key
 * without the list allows every address; a key with one refuses an
 * address that is not an inet address at all.
 */
G_GNUC_INTERNAL gboolean lc_api_key_allows_address(const LcApiKey *ak,
                                                   GSocketAddress *remote);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_API_KEY_PRIVATE_H */
