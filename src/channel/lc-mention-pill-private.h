/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-mention-pill-private.h - Matrix mention links ("pills") in a reply
 *
 * Both Matrix channels use this; it is not installed.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * lc_mention_pill_inject:
 * @html: (nullable): a reply's formatted body
 * @mentions: (nullable) (element-type utf8): the user ids it mentions
 * @names: (nullable): this room's user id -> display name table
 *
 * Replaces the first mention of each user in @html with a matrix.to link.
 * A mention is "@" and the display name, the localpart, or the full id,
 * in any case, ending at a character that is not alphanumeric.  The
 * earliest one is taken, and at one place the longest, so
 * "@zach:example.com" is not cut down to "@zach".  The link shows the
 * display name, or what was matched when the user has none.
 *
 * Returns: (transfer full) (nullable): the new body; NULL for NULL
 */
gchar *lc_mention_pill_inject(const gchar *html,
                              GPtrArray   *mentions,
                              GHashTable  *names);

G_END_DECLS
