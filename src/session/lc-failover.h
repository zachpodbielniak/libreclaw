/*
 * lc-failover.h - Limit failover: an ordered list of backends to continue on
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
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * LcFailoverReason:
 * @LC_FAILOVER_REASON_NONE: not a reason to move anywhere: the turn
 *   failed for a reason another backend would meet too, or did not fail
 * @LC_FAILOVER_REASON_USAGE_LIMIT: the account's usage (session, weekly
 *   or credit) limit refused the turn; it holds until a stated reset
 * @LC_FAILOVER_REASON_RATE_LIMIT: the provider throttled the request;
 *   short-lived, usually seconds to minutes
 * @LC_FAILOVER_REASON_SIGNED_OUT: the CLI is not logged in, or its
 *   login or key was refused; it holds until somebody signs in again
 * @LC_FAILOVER_REASON_UNAVAILABLE: the provider is overloaded or down,
 *   or its CLI is not installed
 *
 * Why a backend refused a turn, as far as failover is concerned.
 *
 * Coarser than #AiError on purpose.  Failover asks one question of an
 * error -- would the next backend in the list meet it too? -- and the
 * answer is the same for every code in each of these groups.  A context
 * overflow, a refused prompt or a malformed request is %NONE: moving to
 * another backend would only fail there as well, with the conversation's
 * context lost on the way.
 *
 * Since: 0.29.0
 */
typedef enum {
    LC_FAILOVER_REASON_NONE = 0,
    LC_FAILOVER_REASON_USAGE_LIMIT,
    LC_FAILOVER_REASON_RATE_LIMIT,
    LC_FAILOVER_REASON_SIGNED_OUT,
    LC_FAILOVER_REASON_UNAVAILABLE
} LcFailoverReason;

/**
 * lc_failover_reason_to_string:
 * @reason: a #LcFailoverReason
 *
 * The wire spelling: "none", "usage-limit", "rate-limit", "signed-out"
 * or "unavailable".  The same strings the `agent.failover` frame carries.
 *
 * Returns: (transfer none): a static string
 *
 * Since: 0.29.0
 */
const gchar *
lc_failover_reason_to_string(LcFailoverReason reason);

/**
 * lc_failover_reason_describe:
 * @reason: a #LcFailoverReason
 *
 * A phrase for a sentence about the refusal: "hit its usage limit",
 * "is rate limited", "is signed out", "is unavailable".
 *
 * Returns: (transfer none): a static string
 *
 * Since: 0.29.0
 */
const gchar *
lc_failover_reason_describe(LcFailoverReason reason);

/**
 * lc_failover_classify:
 * @error: (nullable): the error a turn failed with
 * @now: the current time, as a Unix timestamp in seconds
 * @reset_out: (out) (optional): when the limit resets, as a Unix
 *   timestamp, or 0 when the error does not say
 *
 * Whether a failed turn is one another backend could take over, and why.
 *
 * ai-glib classifies a Claude Code session limit itself
 * (%AI_ERROR_SESSION_LIMIT, with a machine-readable reset notice in the
 * message), and an HTTP status where it has one.  Every other CLI -- codex,
 * grok, opencode, cursor, antigravity -- reports a refusal as
 * %AI_ERROR_CLI_EXECUTION carrying whatever the CLI wrote, so those are
 * read from the text: "usage limit", "rate limit", "429", "not logged
 * in", "/login", "401", "overloaded", "503" and their relatives.
 *
 * Network errors, timeouts and 5xx server errors are deliberately not
 * here: they are transient, the existing per-provider model chain
 * already retries them, and moving a conversation to another CLI loses
 * its context -- a price worth paying for an hours-long limit and not
 * for one dropped connection.
 *
 * Returns: the reason, or %LC_FAILOVER_REASON_NONE
 *
 * Since: 0.29.0
 */
LcFailoverReason
lc_failover_classify(const GError *error,
                     gint64        now,
                     gint64       *reset_out);

/**
 * lc_failover_parse_reset:
 * @text: (nullable): what the provider wrote
 * @now: the current time, as a Unix timestamp in seconds
 * @reset_out: (out) (optional): the reset, as a Unix timestamp
 *
 * Reads a reset time out of a refusal.  Understands ai-glib's own
 * session-limit notice, Claude's "resets 6:50pm (Zone)" (through
 * ai_session_limit_parse_reset()), and the relative forms other CLIs
 * write: "try again in 3h 20m", "retry after 45 seconds",
 * "retry-after: 30".
 *
 * Returns: %TRUE if a reset later than @now was found
 *
 * Since: 0.29.0
 */
gboolean
lc_failover_parse_reset(const gchar *text,
                        gint64       now,
                        gint64      *reset_out);

/* ------------------------------------------------------------------ */
/* LcFailoverEntry                                                     */
/* ------------------------------------------------------------------ */

/**
 * LcFailoverEntry:
 *
 * One backend a conversation can run on: a CLI, a model, and the login
 * (config directory) the CLI uses.  Opaque; use the accessors.
 *
 * Since: 0.29.0
 */
typedef struct _LcFailoverEntry LcFailoverEntry;

#define LC_TYPE_FAILOVER_ENTRY (lc_failover_entry_get_type())

GType lc_failover_entry_get_type(void) G_GNUC_CONST;

/**
 * lc_failover_entry_new:
 * @provider: (nullable): the CLI, any spelling lc_provider_type_normalize()
 *   accepts; %NULL is claude-code
 * @model: (nullable): the model the CLI is asked for; %NULL is the CLI's
 *   own default
 * @config_dir: (nullable): the login directory, or %NULL for the CLI's
 *   default login
 * @pay_per_use: whether this login bills each use (an API key) rather
 *   than drawing on a subscription's limit
 *
 * Returns: (transfer full): a new entry
 *
 * Since: 0.29.0
 */
LcFailoverEntry *
lc_failover_entry_new(const gchar *provider,
                      const gchar *model,
                      const gchar *config_dir,
                      gboolean     pay_per_use);

/**
 * lc_failover_entry_copy:
 * @entry: a #LcFailoverEntry
 *
 * Returns: (transfer full): a deep copy
 *
 * Since: 0.29.0
 */
LcFailoverEntry *
lc_failover_entry_copy(const LcFailoverEntry *entry);

/**
 * lc_failover_entry_free:
 * @entry: (nullable): a #LcFailoverEntry
 *
 * Since: 0.29.0
 */
void
lc_failover_entry_free(LcFailoverEntry *entry);

/**
 * lc_failover_entry_get_provider:
 * @entry: a #LcFailoverEntry
 *
 * Returns: (transfer none): the normalised CLI type
 *
 * Since: 0.29.0
 */
const gchar *
lc_failover_entry_get_provider(const LcFailoverEntry *entry);

/**
 * lc_failover_entry_get_model:
 * @entry: a #LcFailoverEntry
 *
 * Returns: (transfer none) (nullable): the model
 *
 * Since: 0.29.0
 */
const gchar *
lc_failover_entry_get_model(const LcFailoverEntry *entry);

/**
 * lc_failover_entry_get_config_dir:
 * @entry: a #LcFailoverEntry
 *
 * Returns: (transfer none) (nullable): the login directory, %NULL for
 *   the CLI's default login
 *
 * Since: 0.29.0
 */
const gchar *
lc_failover_entry_get_config_dir(const LcFailoverEntry *entry);

/**
 * lc_failover_entry_get_pay_per_use:
 * @entry: a #LcFailoverEntry
 *
 * Returns: whether this login bills each use
 *
 * Since: 0.29.0
 */
gboolean
lc_failover_entry_get_pay_per_use(const LcFailoverEntry *entry);

/**
 * lc_failover_entry_label:
 * @entry: a #LcFailoverEntry
 *
 * "codex-cli (gpt-5.5)", or just the CLI when no model is named.
 *
 * Returns: (transfer full): the label
 *
 * Since: 0.29.0
 */
gchar *
lc_failover_entry_label(const LcFailoverEntry *entry);

/**
 * lc_failover_entry_same_login:
 * @a: a #LcFailoverEntry
 * @b: another
 *
 * Whether the two run as one sign-in: the same subscription family
 * (claude-code and claude-tmux are one Claude login) and the same login
 * directory.  A session's context survives a move between two entries
 * on the same CLI and login; it does not survive any other move.
 *
 * Returns: %TRUE if @a and @b are one login
 *
 * Since: 0.29.0
 */
gboolean
lc_failover_entry_same_login(const LcFailoverEntry *a,
                             const LcFailoverEntry *b);

/**
 * lc_failover_entry_same_cli:
 * @a: a #LcFailoverEntry
 * @b: another
 *
 * Whether the two are the same CLI type and the same login, which is
 * when a conversation's session id can be handed from one to the other.
 *
 * Returns: %TRUE if a session moves between them with its context
 *
 * Since: 0.29.0
 */
gboolean
lc_failover_entry_same_cli(const LcFailoverEntry *a,
                           const LcFailoverEntry *b);

/**
 * lc_failover_entry_rotates_subscription:
 * @from: the entry a limit refused
 * @to: the entry that would take over
 *
 * Whether moving from @from to @to is another sign-in to the same
 * subscription: the same subscription family, a different login, and
 * neither login bills each use.
 *
 * That move is refused, always.  Rotating accounts to get past a
 * provider's usage limit breaks the provider's terms and can get the
 * accounts closed; a pay-per-use key on the same engine bills the work
 * it does and is fine, and so is another provider altogether.
 *
 * Returns: %TRUE if the move would rotate subscription accounts
 *
 * Since: 0.29.0
 */
gboolean
lc_failover_entry_rotates_subscription(const LcFailoverEntry *from,
                                       const LcFailoverEntry *to);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcFailoverEntry, lc_failover_entry_free)

/* ------------------------------------------------------------------ */
/* LcFailover                                                          */
/* ------------------------------------------------------------------ */

#define LC_TYPE_FAILOVER (lc_failover_get_type())

G_DECLARE_FINAL_TYPE(LcFailover, lc_failover, LC, FAILOVER, GObject)

/**
 * lc_failover_new:
 * @primary: the backend the agent is configured for; copied
 *
 * An ordered list holding only @primary.  Add backups with
 * lc_failover_add_fallback().
 *
 * One #LcFailover is shared by every session of an app, because a
 * usage limit belongs to the account rather than to a conversation:
 * when one session meets it, every other session would too.
 *
 * Main thread only.  Sessions consult it when a turn is taken off the
 * queue and when one finishes, both of which are on the loop.
 *
 * Returns: (transfer full): a new #LcFailover
 *
 * Since: 0.29.0
 */
LcFailover *
lc_failover_new(const LcFailoverEntry *primary);

/**
 * lc_failover_add_fallback:
 * @self: a #LcFailover
 * @entry: the next backend to try; copied
 * @error: return location for why it was refused
 *
 * Appends @entry to the list.  Refused when it duplicates an entry
 * already in the list (same CLI, login and model: it would meet the same
 * refusal), or when any earlier entry could fail over to it by rotating
 * subscription accounts (lc_failover_entry_rotates_subscription()).
 *
 * Returns: %TRUE if @entry was added
 *
 * Since: 0.29.0
 */
gboolean
lc_failover_add_fallback(LcFailover            *self,
                         const LcFailoverEntry *entry,
                         GError               **error);

/**
 * lc_failover_get_n_entries:
 * @self: a #LcFailover
 *
 * Returns: the number of entries, the primary included
 *
 * Since: 0.29.0
 */
guint
lc_failover_get_n_entries(LcFailover *self);

/**
 * lc_failover_get_entry:
 * @self: a #LcFailover
 * @index: 0 for the primary, 1.. for the fallbacks in order
 *
 * Returns: (transfer none) (nullable): the entry, or %NULL out of range
 *
 * Since: 0.29.0
 */
const LcFailoverEntry *
lc_failover_get_entry(LcFailover *self,
                      guint       index);

/**
 * lc_failover_pick:
 * @self: a #LcFailover
 * @now: the current time, as a Unix timestamp in seconds
 *
 * The entry the next turn should run on: the first one, in order, that
 * no refusal is holding.  The primary comes back by itself once its hold
 * runs out -- at the reset the provider named, or after a backoff when
 * it named none -- and the turn that runs on it then is the probe.
 *
 * Returns: the index, or -1 when every entry is held
 *
 * Since: 0.29.0
 */
gint
lc_failover_pick(LcFailover *self,
                 gint64      now);

/**
 * lc_failover_note_routed:
 * @self: a #LcFailover
 * @index: the entry a turn is starting on
 *
 * Tells the list a turn has started on @index.  Starting one on a
 * fallback that was not already the active entry makes it active and
 * emits #LcFailover::changed.  Starting one on the primary changes
 * nothing yet: until it succeeds it is only a probe.
 *
 * Since: 0.29.0
 */
void
lc_failover_note_routed(LcFailover *self,
                        guint       index);

/**
 * lc_failover_note_refusal:
 * @self: a #LcFailover
 * @index: the entry that refused
 * @reason: why, from lc_failover_classify(); %NONE is ignored
 * @reset: when the provider said the limit resets, or 0 if it did not
 * @now: the current time, as a Unix timestamp in seconds
 *
 * Holds @index until @reset, or for a backoff when the reset is unknown
 * or already past: an hour for a usage limit, a minute for a rate
 * limit, five minutes for a sign-out and two for an outage, doubling on
 * each refusal in a row up to four hours.  A stated @reset is believed
 * up to eight days away for a usage limit and four hours for anything
 * else, since it is read from text that can quote the model's output
 * (since 0.45.2).
 *
 * Since: 0.29.0
 */
void
lc_failover_note_refusal(LcFailover       *self,
                         guint             index,
                         LcFailoverReason  reason,
                         gint64            reset,
                         gint64            now);

/**
 * lc_failover_note_success:
 * @self: a #LcFailover
 * @index: the entry a turn just succeeded on
 *
 * Ends any hold on @index.  A success on the primary while a fallback
 * was active is the return: the primary becomes active again and
 * #LcFailover::changed is emitted.
 *
 * Since: 0.29.0
 */
void
lc_failover_note_success(LcFailover *self,
                         guint       index);

/**
 * lc_failover_get_active:
 * @self: a #LcFailover
 *
 * Returns: the entry turns are running on: 0 for the primary
 *
 * Since: 0.29.0
 */
guint
lc_failover_get_active(LcFailover *self);

/**
 * lc_failover_get_held_until:
 * @self: a #LcFailover
 * @index: an entry
 *
 * Returns: when @index will be tried again, or 0 when it is not held
 *
 * Since: 0.29.0
 */
gint64
lc_failover_get_held_until(LcFailover *self,
                           guint       index);

/**
 * lc_failover_get_reset:
 * @self: a #LcFailover
 * @index: an entry
 *
 * Returns: the reset the provider named for @index's hold, or 0 when it
 *   named none (the hold is then a backoff)
 *
 * Since: 0.29.0
 */
gint64
lc_failover_get_reset(LcFailover *self,
                      guint       index);

/**
 * lc_failover_get_reason:
 * @self: a #LcFailover
 * @index: an entry
 *
 * Returns: why @index was last refused, or %NONE
 *
 * Since: 0.29.0
 */
LcFailoverReason
lc_failover_get_reason(LcFailover *self,
                       guint       index);

/**
 * lc_failover_to_json:
 * @self: a #LcFailover
 *
 * The state as the `agent.failover` frame carries it: `state`
 * ("primary" or "fallback"), `primary` and `active` (each `provider`,
 * `model`, and `index` on the second), `reason`, `reset_at` (the
 * provider's own reset, 0 when unknown), `retry_at` (when the primary
 * is tried again), `context_lost` and a one-line `message`.
 *
 * Returns: (transfer full): the payload
 *
 * Since: 0.29.0
 */
JsonObject *
lc_failover_to_json(LcFailover *self);

/**
 * lc_failover_held_to_json:
 * @reason: why the agent's turns fail, or %LC_FAILOVER_REASON_NONE when
 *   they answer again
 * @reset_at: when the failure says it lifts, as Unix seconds, or 0
 * @message: (nullable): the failure's own words
 *
 * The `agent.failover` frame for an agent with nowhere to go: every
 * turn on its own backend is refused for @reason, and no failover list
 * can take it.  `state` is "held" (or "primary" once a turn answers
 * again, @reason %LC_FAILOVER_REASON_NONE), with `reason`, `reset_at`,
 * `retry_at` (the reset when one is known, else 0: nobody can say when
 * a login that is gone comes back) and `message`.  The supervisor holds
 * the agent's deliveries on it, so it is sent whether or not the agent
 * has fallbacks.
 *
 * Returns: (transfer full): the payload
 *
 * Since: 0.30.16
 */
JsonObject *
lc_failover_held_to_json(LcFailoverReason  reason,
                         gint64            reset_at,
                         const gchar      *message);

/**
 * lc_failover_describe:
 * @self: a #LcFailover
 *
 * One line for a log or a person: which backend the agent is on and why.
 *
 * Returns: (transfer full): the sentence
 *
 * Since: 0.29.0
 */
gchar *
lc_failover_describe(LcFailover *self);

/**
 * lc_failover_set_client_config:
 * @self: a #LcFailover
 * @config: (nullable): the app's config, for lc_client_factory_apply_config()
 *
 * A session builds a fallback's client itself and knows nothing about
 * #LcConfig, so the tuning every other client gets (ai.tmux.*,
 * ai.process_timeout_ms) is carried here.
 *
 * Since: 0.29.0
 */
void
lc_failover_set_client_config(LcFailover *self,
                              GObject    *config);

/**
 * lc_failover_get_client_config:
 * @self: a #LcFailover
 *
 * Returns: (transfer none) (nullable): what lc_failover_set_client_config()
 *   was given
 *
 * Since: 0.29.0
 */
GObject *
lc_failover_get_client_config(LcFailover *self);

G_END_DECLS
