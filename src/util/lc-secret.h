/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-secret.h - Values that have to be unguessable, and comparing them.
 *
 * The API server minted its bearer secrets with g_uuid_string_random(),
 * which is a pure function of GLib's global #GRand -- a Mersenne
 * Twister.  MT19937's internal state is recoverable from a few hundred
 * consecutive outputs, so a secret drawn from it is predictable to
 * anybody who has seen enough of the stream.
 *
 * They had somewhere to see it, too: the same generator produced the
 * `X-Request-Id` echoed back on the *401* path, before authentication,
 * so an unauthenticated peer could harvest the stream a few hundred
 * requests at a time and then predict the next minted key.
 *
 * There is no fallback here on purpose.  A generator that quietly
 * degrades to g_random_* when the kernel source is unavailable produces
 * a secret that is no better than the one this replaces, and reports
 * success -- which is the failure that is worth refusing outright.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/**
 * lc_secret_new_hex:
 * @bytes: how many random bytes to draw; 16 or more for a credential
 * @error: (out) (optional): return location for a #GError
 *
 * Draws @bytes from the kernel's random source and returns them
 * hex-encoded, so the result is 2 * @bytes characters.
 *
 * Fails rather than falling back.  Any caller of this wants a value
 * nobody can guess, and there is no weaker generator that is still an
 * answer to that.
 *
 * Returns: (transfer full) (nullable): the hex string, or %NULL on error
 */
gchar *lc_secret_new_hex(gsize bytes, GError **error);

/**
 * lc_secret_equals:
 * @a: (nullable): one value
 * @b: (nullable): the other
 *
 * Compares two secrets without leaking where they first differ.
 *
 * g_str_equal() stops at the first differing byte, so the time it takes
 * is a measurement of how much of the secret the caller already has --
 * which is enough to recover the rest a byte at a time.  This reads
 * both strings to their full length and folds the length difference
 * into the result rather than returning early on it.
 *
 * Returns: %TRUE if they are the same value
 */
gboolean lc_secret_equals(const gchar *a, const gchar *b);

G_END_DECLS
