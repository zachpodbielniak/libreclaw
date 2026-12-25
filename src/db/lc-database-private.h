/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#ifndef __GI_SCANNER__

#include <glib.h>

G_BEGIN_DECLS

G_GNUC_INTERNAL
gint64 lc_db_token_usage_step(gint64 previous_total, gint64 total);

G_GNUC_INTERNAL
void lc_db_token_usage_restate_totals(GPtrArray  *rows,
                                      GHashTable *cli_sessions);

/*
 * lc_stored_session_id:
 * @what: whose id it is, for the log
 * @id: (nullable): an AI session id as a store, a file or a record has it
 *
 * The first gate a stored CLI session id goes through: the store can be a
 * file the agent writes.  ai_cli_session_id_is_text() is the rule, since
 * whose id it is need not be known here.  The second is the session's: once
 * the CLI is known, every one but ACP asks for ai_cli_session_id_is_valid(),
 * because there it becomes a word of a command line.
 *
 * Returns: (transfer full) (nullable): the id, or %NULL with a warning
 *     when it is not one -- the conversation then starts fresh
 */
G_GNUC_INTERNAL
gchar *lc_stored_session_id(const gchar *what, const gchar *id);

G_END_DECLS

#endif
