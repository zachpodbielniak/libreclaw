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
 * The one gate a stored CLI session id goes through: the store can be a
 * file the agent writes, and the id becomes a word of the CLI's command
 * line and a file name.  ai_cli_session_id_is_valid() is the rule.
 *
 * Returns: (transfer full) (nullable): the id, or %NULL with a warning
 *     when it is not one -- the conversation then starts fresh
 */
G_GNUC_INTERNAL
gchar *lc_stored_session_id(const gchar *what, const gchar *id);

G_END_DECLS

#endif
