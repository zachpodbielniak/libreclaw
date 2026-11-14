/*
 * lc-steer-journal.h - The record of messages folded into a running turn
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

#define LC_TYPE_STEER_JOURNAL (lc_steer_journal_get_type())
G_DECLARE_FINAL_TYPE(LcSteerJournal, lc_steer_journal, LC, STEER_JOURNAL,
                     GObject)

/**
 * LcSteerJournal:
 *
 * Which messages were steered into a running turn, by the sender's id
 * for them (lc_inbound_message_get_message_id()).
 *
 * A steered message reaches the engine as words inside somebody else's
 * turn and never becomes a turn of its own, so nothing else libreclaw
 * keeps says it was handled.  The journal is that record: a message
 * that arrives again with an id the journal holds -- the sender
 * redelivering after a restart, either end's -- is answered with the
 * outcome it already had and is not delivered a second time.  Running
 * the same words twice is the one mistake steering must never make.
 *
 * Persisted as an append-only YAML sequence, one entry written per
 * steer, so a process killed straight after a steer still has it on
 * the next start.  Bounded: the oldest entries are dropped past
 * %LC_STEER_JOURNAL_MAX_ENTRIES, which is far more than any sender
 * keeps undelivered.
 *
 * Since: 0.30.0
 */

/**
 * LC_STEER_JOURNAL_MAX_ENTRIES:
 *
 * How many steers the journal remembers.
 *
 * Since: 0.30.0
 */
#define LC_STEER_JOURNAL_MAX_ENTRIES (4096)

/**
 * LC_STEER_JOURNAL_FILENAME:
 *
 * The journal's file name inside the session persist directory.
 *
 * Since: 0.30.0
 */
#define LC_STEER_JOURNAL_FILENAME "steered.yaml"

/**
 * lc_steer_journal_new:
 * @path: (nullable): the file to persist to, or %NULL to keep the
 *   journal in memory only
 *
 * Creates a journal.  Nothing is read until lc_steer_journal_load().
 *
 * Returns: (transfer full): a new #LcSteerJournal
 *
 * Since: 0.30.0
 */
LcSteerJournal *
lc_steer_journal_new(const gchar *path);

/**
 * lc_steer_journal_load:
 * @self: an #LcSteerJournal
 * @error: (nullable): return location for a #GError
 *
 * Reads the file back.  A missing file is an empty journal, not an
 * error.  A journal past %LC_STEER_JOURNAL_MAX_ENTRIES is rewritten with
 * its newest entries.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.30.0
 */
gboolean
lc_steer_journal_load(
    LcSteerJournal  *self,
    GError         **error
);

/**
 * lc_steer_journal_record:
 * @self: an #LcSteerJournal
 * @message_id: the sender's id for the message
 * @session_key: (nullable): the session whose turn took it
 * @outcome: "delivered" or "indeterminate"
 * @error: (nullable): return location for a #GError
 *
 * Records one steer, once.  A @message_id already recorded is left as
 * it was and not written again.  The entry is in memory even when the
 * write fails; the error says the next start may not know of it.
 *
 * Returns: %TRUE when recorded (or already recorded) and persisted
 *
 * Since: 0.30.0
 */
gboolean
lc_steer_journal_record(
    LcSteerJournal  *self,
    const gchar     *message_id,
    const gchar     *session_key,
    const gchar     *outcome,
    GError         **error
);

/**
 * lc_steer_journal_lookup:
 * @self: an #LcSteerJournal
 * @message_id: (nullable): the sender's id for a message
 *
 * Returns: (transfer none) (nullable): the outcome the message was
 *   steered with, or %NULL when it was never steered
 *
 * Since: 0.30.0
 */
const gchar *
lc_steer_journal_lookup(
    LcSteerJournal *self,
    const gchar    *message_id
);

/**
 * lc_steer_journal_get_count:
 * @self: an #LcSteerJournal
 *
 * Returns: how many steers the journal holds
 *
 * Since: 0.30.0
 */
guint
lc_steer_journal_get_count(LcSteerJournal *self);

G_END_DECLS
