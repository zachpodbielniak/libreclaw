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

/*
 * What of the messages table is read at all.  The tracker's own limits
 * come after the row is in memory, and the load is on the caller's thread,
 * so a store somebody else wrote could hold the process for seconds.  A
 * text past its limit is replaced in the query by one just as unusable: it
 * is longer than the limit too, so the tracker takes the row as unknown.  An id
 * past LC_DB_MESSAGE_ID_READ comes back NULL, and the row is left out: a
 * shortened id would name no row that could be removed again.
 *
 * Strings, because they are words of a query.  They follow the tracker's
 * limits; test-message-tracker's load-bounds fails when they do not.
 */
#define LC_DB_MESSAGE_ROWS_MAX   10000
#define LC_DB_MESSAGE_ROWS_LIMIT "10001"
#define LC_DB_MESSAGE_ID_READ    "4096"
#define LC_DB_MESSAGE_WORD_READ  "1024"
#define LC_DB_MESSAGE_PATH_READ  "4095"
#define LC_DB_MESSAGE_BODY_READ  "65536"

G_END_DECLS

#endif
