/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-failover.c - Limit failover: classification, ordering, holds,
 * the return to the primary, the same-subscription refusal, and a real
 * session moving a turn to a fallback and back.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/* A fixed clock: Sat 14 Nov 2026 12:00:00 UTC. */
#define NOW ((gint64)1794657600)

/* ------------------------------------------------------------------ */
/* Classification                                                      */
/* ------------------------------------------------------------------ */

static LcFailoverReason
classify(gint code, const gchar *message, gint64 *reset)
{
    g_autoptr(GError) error = g_error_new_literal(AI_ERROR, code, message);

    return lc_failover_classify(error, NOW, reset);
}

static void
test_classify_codes(void)
{
    g_autofree gchar *notice = ai_session_limit_notice_new(NOW + 3600);
    g_autofree gchar *limited = g_strdup_printf("limit reached %s", notice);
    gint64 reset = -1;

    /* Claude Code's own classification, with ai-glib's notice. */
    g_assert_cmpint(classify(AI_ERROR_SESSION_LIMIT, limited, &reset), ==,
                    LC_FAILOVER_REASON_USAGE_LIMIT);
    g_assert_cmpint(reset, ==, NOW + 3600);

    g_assert_cmpint(classify(AI_ERROR_INSUFFICIENT_QUOTA, "no credit", &reset),
                    ==, LC_FAILOVER_REASON_USAGE_LIMIT);
    g_assert_cmpint(reset, ==, 0);

    g_assert_cmpint(classify(AI_ERROR_RATE_LIMITED, "slow down", NULL), ==,
                    LC_FAILOVER_REASON_RATE_LIMIT);

    /* A 429 that names a quota is the account's limit, not a throttle. */
    g_assert_cmpint(classify(AI_ERROR_RATE_LIMITED,
                             "You exceeded your current quota", NULL), ==,
                    LC_FAILOVER_REASON_USAGE_LIMIT);

    /*
     * ai-glib's own CLI classification (v0.11.0) already chose a rate
     * limit, and quotes the CLI -- whose words may say "quota".  Its
     * code wins over the word test.
     */
    g_assert_cmpint(classify(AI_ERROR_RATE_LIMITED,
                             "codex is rate limited (codex: 429 Too Many "
                             "Requests -- slow down, per-minute quota)",
                             NULL), ==,
                    LC_FAILOVER_REASON_RATE_LIMIT);

    g_assert_cmpint(classify(AI_ERROR_INVALID_API_KEY, "bad key", NULL), ==,
                    LC_FAILOVER_REASON_SIGNED_OUT);
    g_assert_cmpint(classify(AI_ERROR_SERVICE_UNAVAILABLE, "down", NULL), ==,
                    LC_FAILOVER_REASON_UNAVAILABLE);
    g_assert_cmpint(classify(AI_ERROR_CLI_NOT_FOUND, "no codex", NULL), ==,
                    LC_FAILOVER_REASON_UNAVAILABLE);
}

/*
 * Before ai-glib v0.11.0 every CLI but Claude Code reported a refusal as
 * an execution failure carrying whatever it wrote.  ai-glib now
 * classifies each wrapper's limits itself, so these are the cases its
 * table does not know -- a CLI's new wording -- which the text still
 * decides.
 */
static void
test_classify_cli_text(void)
{
    g_assert_cmpint(classify(AI_ERROR_CLI_EXECUTION,
                             "CLI exited with status 1: You've hit your "
                             "usage limit. Upgrade or try again in 3h",
                             NULL), ==, LC_FAILOVER_REASON_USAGE_LIMIT);
    g_assert_cmpint(classify(AI_ERROR_CLI_EXECUTION,
                             "stream error: HTTP 429 Too Many Requests",
                             NULL), ==, LC_FAILOVER_REASON_RATE_LIMIT);
    g_assert_cmpint(classify(AI_ERROR_CLI_EXECUTION,
                             "Invalid API key - Please run /login", NULL), ==,
                    LC_FAILOVER_REASON_SIGNED_OUT);
    g_assert_cmpint(classify(AI_ERROR_CLI_EXECUTION,
                             "error: 401 Unauthorized", NULL), ==,
                    LC_FAILOVER_REASON_SIGNED_OUT);
    g_assert_cmpint(classify(AI_ERROR_CLI_EXECUTION,
                             "API Error: 529 {\"type\":\"overloaded_error\"}",
                             NULL), ==, LC_FAILOVER_REASON_UNAVAILABLE);
}

/*
 * What another backend would meet too, or what clears in a moment, does
 * not move a conversation -- and a status code's digits inside a larger
 * number are not that status.
 */
static void
test_classify_none(void)
{
    g_autoptr(GError) other = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                                  "usage limit");

    g_assert_cmpint(lc_failover_classify(NULL, NOW, NULL), ==,
                    LC_FAILOVER_REASON_NONE);
    g_assert_cmpint(lc_failover_classify(other, NOW, NULL), ==,
                    LC_FAILOVER_REASON_NONE);
    g_assert_cmpint(classify(AI_ERROR_CONTEXT_LENGTH_EXCEEDED, "too long",
                             NULL), ==, LC_FAILOVER_REASON_NONE);
    g_assert_cmpint(classify(AI_ERROR_NETWORK_ERROR, "rate limit", NULL), ==,
                    LC_FAILOVER_REASON_NONE);
    g_assert_cmpint(classify(AI_ERROR_TIMEOUT, "usage limit", NULL), ==,
                    LC_FAILOVER_REASON_NONE);
    g_assert_cmpint(classify(AI_ERROR_SERVER_ERROR, "internal error 500",
                             NULL), ==, LC_FAILOVER_REASON_NONE);
    g_assert_cmpint(classify(AI_ERROR_CLI_EXECUTION,
                             "wrote 14290 lines, then segfault", NULL), ==,
                    LC_FAILOVER_REASON_NONE);

    /* One answer over the limit for answers; its text may say anything. */
    g_assert_cmpint(classify(AI_ERROR_RESPONSE_TOO_LARGE,
                             "usage limit reached", NULL), ==,
                    LC_FAILOVER_REASON_NONE);

    /* One conversation is gone; the login under it is fine. */
    g_assert_cmpint(classify(AI_ERROR_SESSION_NOT_FOUND,
                             "No session found with ID: x. Run `grok login` "
                             "first: not logged in", NULL), ==,
                    LC_FAILOVER_REASON_NONE);
}

static void
test_parse_reset(void)
{
    g_autofree gchar *notice = ai_session_limit_notice_new(NOW + 600);
    gint64 reset = 0;

    g_assert_true(lc_failover_parse_reset(notice, NOW, &reset));
    g_assert_cmpint(reset, ==, NOW + 600);

    /* Claude's clock-and-zone form: 13:30 UTC is 90 minutes away. */
    g_assert_true(lc_failover_parse_reset(
        "You've hit your session limit · resets 1:30pm (UTC)", NOW, &reset));
    g_assert_cmpint(reset, ==, NOW + 90 * 60);

    g_assert_true(lc_failover_parse_reset("Try again in 3h 20m.", NOW,
                                          &reset));
    g_assert_cmpint(reset, ==, NOW + 3 * 3600 + 20 * 60);

    g_assert_true(lc_failover_parse_reset("Retry after 45 seconds", NOW,
                                          &reset));
    g_assert_cmpint(reset, ==, NOW + 45);

    g_assert_true(lc_failover_parse_reset("retry-after: 30", NOW, &reset));
    g_assert_cmpint(reset, ==, NOW + 30);

    g_assert_true(lc_failover_parse_reset(
        "limit resets in 1 hour and 5 minutes", NOW, &reset));
    g_assert_cmpint(reset, ==, NOW + 3900);

    g_assert_false(lc_failover_parse_reset("usage limit reached", NOW, NULL));
    g_assert_false(lc_failover_parse_reset(NULL, NOW, NULL));
}

/* ------------------------------------------------------------------ */
/* The list                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    guint changes;
} Changes;

static void
on_changed(LcFailover *failover, gpointer user_data)
{
    Changes *changes = user_data;

    (void)failover;
    changes->changes++;
}

static LcFailover *
three_entries(void)
{
    g_autoptr(LcFailoverEntry) primary =
        lc_failover_entry_new("claude-code", "opus", NULL, FALSE);
    g_autoptr(LcFailoverEntry) codex =
        lc_failover_entry_new("codex", "gpt-5.5", NULL, FALSE);
    g_autoptr(LcFailoverEntry) grok =
        lc_failover_entry_new("grok", "grok-5", NULL, FALSE);
    g_autoptr(GError) error = NULL;
    LcFailover *failover = lc_failover_new(primary);

    g_assert_true(lc_failover_add_fallback(failover, codex, &error));
    g_assert_no_error(error);
    g_assert_true(lc_failover_add_fallback(failover, grok, &error));
    g_assert_no_error(error);

    return failover;
}

/* The spellings are normalised, so the list compares what actually runs. */
static void
test_entries_normalised(void)
{
    g_autoptr(LcFailover) failover = three_entries();

    g_assert_cmpuint(lc_failover_get_n_entries(failover), ==, 3);
    g_assert_cmpstr(lc_failover_entry_get_provider(
                        lc_failover_get_entry(failover, 1)), ==, "codex-cli");
    g_assert_cmpstr(lc_failover_entry_get_provider(
                        lc_failover_get_entry(failover, 2)), ==, "grok-build");
    g_assert_null(lc_failover_get_entry(failover, 3));
}

/* In order: each refusal moves the next turn one entry down the list. */
static void
test_pick_in_order(void)
{
    g_autoptr(LcFailover) failover = three_entries();

    g_assert_cmpint(lc_failover_pick(failover, NOW), ==, 0);

    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             NOW + 7200, NOW);
    g_assert_cmpint(lc_failover_pick(failover, NOW), ==, 1);

    lc_failover_note_refusal(failover, 1, LC_FAILOVER_REASON_RATE_LIMIT,
                             0, NOW);
    g_assert_cmpint(lc_failover_pick(failover, NOW), ==, 2);

    lc_failover_note_refusal(failover, 2, LC_FAILOVER_REASON_SIGNED_OUT,
                             0, NOW);
    g_assert_cmpint(lc_failover_pick(failover, NOW), ==, -1);

    /* The rate limit's minute passes first, and only it comes back. */
    g_assert_cmpint(lc_failover_pick(failover, NOW + 61), ==, 1);

    /* At the primary's own reset it is first in line again. */
    g_assert_cmpint(lc_failover_pick(failover, NOW + 7200), ==, 0);
}

/*
 * No reset named: a backoff, doubling on each refusal in a row up to a
 * cap, and gone after a success.  A reset already past counts as none.
 */
static void
test_backoff(void)
{
    g_autoptr(LcFailover) failover = three_entries();

    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             0, NOW);
    g_assert_cmpint(lc_failover_get_held_until(failover, 0), ==, NOW + 3600);
    g_assert_cmpint(lc_failover_get_reset(failover, 0), ==, 0);

    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             NOW - 5, NOW);
    g_assert_cmpint(lc_failover_get_held_until(failover, 0), ==, NOW + 7200);

    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             0, NOW);
    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             0, NOW);
    g_assert_cmpint(lc_failover_get_held_until(failover, 0), ==, NOW + 14400);

    lc_failover_note_success(failover, 0);
    g_assert_cmpint(lc_failover_get_held_until(failover, 0), ==, 0);

    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_RATE_LIMIT,
                             0, NOW);
    g_assert_cmpint(lc_failover_get_held_until(failover, 0), ==, NOW + 60);
}

/*
 * A stated reset is believed only as far as such a limit can honestly
 * be (VENTURE #890).  The reset comes from the refusal's text, which
 * for a CLI can carry the model's own output, so "try again in 3000
 * days" held the primary for eight years.  A usage limit is believed up
 * to eight days (weekly subscriptions); anything else up to the
 * four-hour backoff cap.  A duration too large for 64 bits saturates
 * rather than wrapping into the past.
 */
static void
test_stated_reset_is_capped(void)
{
    g_autoptr(LcFailover) failover = three_entries();
    GError *error;
    gint64 reset = 0;

    error = g_error_new_literal(AI_ERROR, AI_ERROR_CLI_EXECUTION,
        "the page says: usage limit reached, try again in 3000 days");
    g_assert_cmpint(lc_failover_classify(error, NOW, &reset), ==,
                    LC_FAILOVER_REASON_USAGE_LIMIT);
    g_error_free(error);
    g_assert_cmpint(reset, ==, NOW + (gint64)3000 * 86400);

    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             reset, NOW);
    g_assert_cmpint(lc_failover_get_held_until(failover, 0), ==,
                    NOW + 8 * 86400);

    /* an honest weekly reset is kept as said */
    lc_failover_note_refusal(failover, 1, LC_FAILOVER_REASON_USAGE_LIMIT,
                             NOW + 6 * 86400, NOW);
    g_assert_cmpint(lc_failover_get_held_until(failover, 1), ==,
                    NOW + 6 * 86400);

    /* a rate limit is never a day long */
    lc_failover_note_refusal(failover, 2, LC_FAILOVER_REASON_RATE_LIMIT,
                             NOW + 86400, NOW);
    g_assert_cmpint(lc_failover_get_held_until(failover, 2), ==,
                    NOW + 14400);

    /* 2^64 seconds: saturates, and is still in the future */
    g_assert_true(lc_failover_parse_reset(
        "retry after 18446744073709551615 years", NOW, &reset));
    g_assert_cmpint(reset, >, NOW);
}

/*
 * The state a supervisor sees: a turn starting on a fallback is the
 * switch, the primary refusing again moves the time it comes back, and
 * only a *successful* turn on the primary is the return -- a probe that
 * fails again must not report the agent home.
 */
static void
test_switch_and_return(void)
{
    g_autoptr(LcFailover) failover = three_entries();
    g_autoptr(JsonObject) away = NULL;
    g_autoptr(JsonObject) home = NULL;
    Changes changes = { 0 };

    g_signal_connect(failover, "changed", G_CALLBACK(on_changed), &changes);

    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             NOW + 600, NOW);
    g_assert_cmpuint(changes.changes, ==, 0);

    lc_failover_note_routed(failover, 1);
    g_assert_cmpuint(changes.changes, ==, 1);
    g_assert_cmpuint(lc_failover_get_active(failover), ==, 1);

    /* Another turn on the same fallback is not news. */
    lc_failover_note_routed(failover, 1);
    g_assert_cmpuint(changes.changes, ==, 1);

    away = lc_failover_to_json(failover);
    g_assert_cmpstr(json_object_get_string_member(away, "state"), ==,
                    "fallback");
    g_assert_cmpstr(json_object_get_string_member(away, "reason"), ==,
                    "usage-limit");
    g_assert_cmpint(json_object_get_int_member(away, "reset_at"), ==,
                    NOW + 600);
    g_assert_cmpint(json_object_get_int_member(away, "retry_at"), ==,
                    NOW + 600);
    g_assert_true(json_object_get_boolean_member(away, "context_lost"));
    g_assert_cmpstr(json_object_get_string_member(
                        json_object_get_object_member(away, "active"),
                        "provider"), ==, "codex-cli");
    g_assert_cmpstr(json_object_get_string_member(
                        json_object_get_object_member(away, "primary"),
                        "model"), ==, "opus");
    g_assert_nonnull(strstr(json_object_get_string_member(away, "message"),
                            "codex-cli (gpt-5.5) took over"));

    /* The probe at the reset fails: the hold moves, and that is news. */
    lc_failover_note_routed(failover, 0);
    g_assert_cmpuint(changes.changes, ==, 1);
    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT,
                             NOW + 1800, NOW + 600);
    g_assert_cmpuint(changes.changes, ==, 2);
    g_assert_cmpuint(lc_failover_get_active(failover), ==, 1);

    /* A success on the fallback changes nothing visible. */
    lc_failover_note_success(failover, 1);
    g_assert_cmpuint(changes.changes, ==, 2);

    /* The primary answers: back home. */
    lc_failover_note_success(failover, 0);
    g_assert_cmpuint(changes.changes, ==, 3);
    g_assert_cmpuint(lc_failover_get_active(failover), ==, 0);

    home = lc_failover_to_json(failover);
    g_assert_cmpstr(json_object_get_string_member(home, "state"), ==,
                    "primary");
    g_assert_false(json_object_get_boolean_member(home, "context_lost"));
    g_assert_cmpint(json_object_get_int_member(home, "retry_at"), ==, 0);
}

/* A fallback on the same CLI and login keeps the conversation. */
static void
test_same_login_keeps_context(void)
{
    g_autoptr(LcFailoverEntry) primary =
        lc_failover_entry_new("claude-code", "opus", NULL, FALSE);
    g_autoptr(LcFailoverEntry) sonnet =
        lc_failover_entry_new("claude", "sonnet", NULL, FALSE);
    g_autoptr(LcFailover) failover = lc_failover_new(primary);
    g_autoptr(JsonObject) state = NULL;

    g_assert_true(lc_failover_add_fallback(failover, sonnet, NULL));
    lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_RATE_LIMIT,
                             0, NOW);
    lc_failover_note_routed(failover, 1);

    state = lc_failover_to_json(failover);
    g_assert_false(json_object_get_boolean_member(state, "context_lost"));
}

/* ------------------------------------------------------------------ */
/* The same-subscription refusal                                       */
/* ------------------------------------------------------------------ */

static gboolean
accepts(LcFailover *failover, const gchar *provider, const gchar *model,
        const gchar *dir, gboolean pay_per_use, GError **error)
{
    g_autoptr(LcFailoverEntry) entry =
        lc_failover_entry_new(provider, model, dir, pay_per_use);

    return lc_failover_add_fallback(failover, entry, error);
}

static void
test_same_subscription_refused(void)
{
    g_autoptr(LcFailoverEntry) primary =
        lc_failover_entry_new("claude-code", "opus", NULL, FALSE);
    g_autoptr(LcFailover) failover = lc_failover_new(primary);
    g_autoptr(GError) error = NULL;

    /* Another Claude login: rotating subscription accounts. */
    g_assert_false(accepts(failover, "claude-code", "opus", "/home/x/.claude-b",
                           FALSE, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(error->message, "same claude subscription"));
    g_clear_error(&error);

    /* claude-tmux is the same subscription driven another way. */
    g_assert_false(accepts(failover, "claude-tmux", "opus", "/home/x/.claude-b",
                           FALSE, &error));
    g_clear_error(&error);

    /* The same thing again would meet the same refusal. */
    g_assert_false(accepts(failover, "claude", "opus", NULL, FALSE, &error));
    g_assert_nonnull(strstr(error->message, "same refusal"));
    g_clear_error(&error);

    /* A pay-per-use key on the same engine bills the work: allowed. */
    g_assert_true(accepts(failover, "claude-code", "opus", "/home/x/.claude-api",
                          TRUE, &error));
    g_assert_no_error(error);

    /* The same login on another model is not another account. */
    g_assert_true(accepts(failover, "claude-code", "sonnet", NULL, FALSE,
                          &error));
    g_assert_no_error(error);

    /* Another provider is always fine... */
    g_assert_true(accepts(failover, "codex", "gpt-5.5", "/home/x/.codex-a",
                          FALSE, &error));
    g_assert_no_error(error);

    /* ...but not a second sign-in to *that* provider's subscription. */
    g_assert_false(accepts(failover, "codex-cli", "gpt-5.5", "/home/x/.codex-b",
                           FALSE, &error));
    g_assert_nonnull(strstr(error->message, "codex-cli"));
    g_clear_error(&error);

    g_assert_cmpuint(lc_failover_get_n_entries(failover), ==, 4);
}

/* The predicate on its own, in both directions. */
static void
test_rotation_predicate(void)
{
    g_autoptr(LcFailoverEntry) a =
        lc_failover_entry_new("claude-code", "opus", "/a", FALSE);
    g_autoptr(LcFailoverEntry) b =
        lc_failover_entry_new("claude-tmux", "opus", "/b", FALSE);
    g_autoptr(LcFailoverEntry) b_api =
        lc_failover_entry_new("claude-tmux", "opus", "/b", TRUE);
    g_autoptr(LcFailoverEntry) codex =
        lc_failover_entry_new("codex-cli", "gpt-5.5", "/b", FALSE);

    g_assert_true(lc_failover_entry_rotates_subscription(a, b));
    g_assert_true(lc_failover_entry_rotates_subscription(b, a));
    g_assert_false(lc_failover_entry_rotates_subscription(a, b_api));
    g_assert_false(lc_failover_entry_rotates_subscription(a, codex));
    g_assert_false(lc_failover_entry_rotates_subscription(a, a));
    g_assert_true(lc_failover_entry_same_login(b, b_api));
    g_assert_false(lc_failover_entry_same_cli(a, b));
}

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */

static void
test_config_fallbacks(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autoptr(LcConfig) config = lc_config_new();
    g_autoptr(GPtrArray) entries = NULL;
    g_autoptr(GError) error = NULL;
    GLogLevelFlags old_fatal;
    LcFailoverEntry *entry;

    g_assert_true(g_file_set_contents(path,
        "ai:\n"
        "  provider: claude-code\n"
        "  model: opus\n"
        "  fallbacks:\n"
        "    - provider: codex\n"
        "      model: gpt-5.5\n"
        "      config_dir: /srv/codex\n"
        "    - provider: claude-code\n"
        "      model: opus\n"
        "      config_dir: /srv/claude-api\n"
        "      pay_per_use: true\n"
        "    - provider: grok-build\n", -1, NULL));
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    /* The entry with no model is skipped, with a warning. */
    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    entries = lc_config_get_ai_fallbacks(config);
    g_log_set_always_fatal(old_fatal);

    g_assert_cmpuint(entries->len, ==, 2);

    entry = g_ptr_array_index(entries, 0);
    g_assert_cmpstr(lc_failover_entry_get_provider(entry), ==, "codex-cli");
    g_assert_cmpstr(lc_failover_entry_get_model(entry), ==, "gpt-5.5");
    g_assert_cmpstr(lc_failover_entry_get_config_dir(entry), ==, "/srv/codex");
    g_assert_false(lc_failover_entry_get_pay_per_use(entry));

    entry = g_ptr_array_index(entries, 1);
    g_assert_true(lc_failover_entry_get_pay_per_use(entry));

    g_unlink(path);
    g_rmdir(dir);
}

/* ------------------------------------------------------------------ */
/* Sessions                                                            */
/* ------------------------------------------------------------------ */

/*
 * A session id belongs to the CLI and login that issued it.  A move to
 * another CLI parks it and the move back picks it up; the other CLI
 * starts with none, which is the context a cross-CLI failover loses.
 */
static void
test_session_ids_per_login(void)
{
    g_autoptr(LcSession) session = lc_session_new("failover:sid", "opus",
                                                  NULL, "/tmp");

    ai_cli_client_set_session_id(lc_session_get_ai_client(session),
                                 "claude-sid");

    lc_session_swap_cli_client(session, "gpt-5.5", "codex-cli");
    g_assert_null(ai_cli_client_get_session_id(
                      lc_session_get_ai_client(session)));
    ai_cli_client_set_session_id(lc_session_get_ai_client(session),
                                 "codex-sid");

    lc_session_swap_cli_client(session, "opus", "claude-code");
    g_assert_cmpstr(ai_cli_client_get_session_id(
                        lc_session_get_ai_client(session)), ==, "claude-sid");

    /* Within one CLI and login the id carries across a model change. */
    lc_session_swap_cli_client(session, "sonnet", "claude-code");
    g_assert_cmpstr(ai_cli_client_get_session_id(
                        lc_session_get_ai_client(session)), ==, "claude-sid");

    lc_session_swap_cli_client(session, "gpt-5.5", "codex-cli");
    g_assert_cmpstr(ai_cli_client_get_session_id(
                        lc_session_get_ai_client(session)), ==, "codex-sid");
}

typedef struct {
    gboolean           done;
    LcOutboundMessage *out;
    GError            *error;
} TurnResult;

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    TurnResult *r = data;

    r->out = lc_session_process_message_finish(LC_SESSION(source), result,
                                               &r->error);
    r->done = TRUE;
}

static void
pump_until(gboolean *done, gint64 limit_us)
{
    gint64 start = g_get_monotonic_time();

    while (!*done && g_get_monotonic_time() - start < limit_us) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
}

static void
run_turn(LcSession *session, TurnResult *r)
{
    LcInboundMessage *msg = lc_inbound_message_new("test", "user", NULL,
                                                   "room", NULL, "hello", 0);
    GLogLevelFlags old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    lc_session_process_message_async(session, msg, NULL, on_turn_finish, r);
    lc_inbound_message_free(msg);
    pump_until(&r->done, 20 * G_USEC_PER_SEC);
    g_log_set_always_fatal(old_fatal);
    g_assert_true(r->done);
}

/*
 * End to end, through a fake `claude`: opus is refused on a usage limit
 * while a flag file exists, sonnet answers.  The caller hears only the
 * answer; the list reports the switch; once the stated reset passes and
 * the limit has lifted, the next turn is back on opus and the list
 * reports the return.
 */
static void
count_turn_started(LcSession *session, LcInboundMessage *msg,
                   gpointer user_data)
{
    (void)session;
    (void)msg;
    (*(guint *)user_data)++;
}

static void
count_turn_finished(LcSession *session, gpointer user_data)
{
    (void)session;
    (*(guint *)user_data)++;
}

static void
test_session_fails_over_and_back(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autofree gchar *flag = g_build_filename(dir, "limited", NULL);
    g_autofree gchar *body = NULL;
    g_autoptr(LcFailoverEntry) primary =
        lc_failover_entry_new("claude-code", "opus", NULL, FALSE);
    g_autoptr(LcFailoverEntry) sonnet =
        lc_failover_entry_new("claude-code", "sonnet", NULL, FALSE);
    g_autoptr(LcFailover) failover = lc_failover_new(primary);
    g_autoptr(LcSession) session = NULL;
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult second = { FALSE, NULL, NULL };
    Changes changes = { 0 };
    gint64 deadline;
    guint started = 0;
    guint finished = 0;

    body = g_strdup_printf(
        "#!/bin/sh\n"
        "model=\"\"\n"
        "while [ $# -gt 0 ]; do\n"
        "  case \"$1\" in --model) model=\"$2\"; shift ;; esac\n"
        "  shift\n"
        "done\n"
        "cat > /dev/null\n"
        "if [ \"$model\" = opus ] && [ -e '%s' ]; then\n"
        "  echo 'API Error: Claude usage limit reached, try again in 2 "
        "seconds' >&2\n"
        "  exit 1\n"
        "fi\n"
        "printf '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"answer from %%s\","
        "\"session_id\":\"sid-%%s\"}' \"$model\" \"$model\"\n",
        flag);
    g_assert_true(g_file_set_contents(script, body, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0755), ==, 0);
    g_assert_true(g_file_set_contents(flag, "", -1, NULL));
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);

    g_assert_true(lc_failover_add_fallback(failover, sonnet, NULL));
    g_signal_connect(failover, "changed", G_CALLBACK(on_changed), &changes);

    session = lc_session_new("failover:e2e", "opus", "sys", dir);
    lc_session_set_failover(session, failover);
    g_signal_connect(session, "turn-started",
                     G_CALLBACK(count_turn_started), &started);
    g_signal_connect(session, "turn-finished",
                     G_CALLBACK(count_turn_finished), &finished);

    /* Refused on opus, answered on sonnet; the caller sees the answer. */
    run_turn(session, &first);
    g_assert_no_error(first.error);
    g_assert_nonnull(first.out);
    g_assert_cmpstr(lc_outbound_message_get_body(first.out), ==,
                    "answer from sonnet");
    g_assert_cmpuint(lc_failover_get_active(failover), ==, 1);
    g_assert_cmpint(lc_session_get_failover_index(session), ==, 1);
    g_assert_cmpint(lc_failover_get_reason(failover, 0), ==,
                    LC_FAILOVER_REASON_USAGE_LIMIT);
    g_assert_cmpint(lc_failover_get_reset(failover, 0), >, 0);
    g_assert_cmpuint(changes.changes, ==, 1);

    /*
     * One turn, moved to another backend: one start, one finish
     * (VENTURE #909 item 3).  The requeue used to start it again with
     * no finish between, which the app logs as a broken pairing.
     */
    g_assert_cmpuint(started, ==, 1);
    g_assert_cmpuint(finished, ==, 1);

    /* The limit lifts and its reset passes. */
    g_unlink(flag);
    deadline = lc_failover_get_held_until(failover, 0);
    while (g_get_real_time() / G_USEC_PER_SEC <= deadline)
        g_usleep(100 * 1000);

    run_turn(session, &second);
    g_assert_no_error(second.error);
    g_assert_nonnull(second.out);
    g_assert_cmpstr(lc_outbound_message_get_body(second.out), ==,
                    "answer from opus");
    g_assert_cmpuint(lc_failover_get_active(failover), ==, 0);
    g_assert_cmpint(lc_session_get_failover_index(session), ==, 0);
    g_assert_cmpuint(changes.changes, ==, 2);

    lc_outbound_message_free(first.out);
    lc_outbound_message_free(second.out);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script);
    g_rmdir(dir);
}

/*
 * What gets saved while a session is on a fallback on another login: the
 * primary's conversation, not the fallback's.  After a restart the session
 * comes back on the primary, and the fallback's id would resume nothing.
 */
static void
test_session_persists_the_primary_id(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autofree gchar *flag = g_build_filename(dir, "limited", NULL);
    g_autofree gchar *api = g_build_filename(dir, "api", NULL);
    g_autofree gchar *body = NULL;
    g_autoptr(LcFailoverEntry) primary =
        lc_failover_entry_new("claude-code", "opus", NULL, FALSE);
    g_autoptr(LcFailoverEntry) paid = NULL;
    g_autoptr(LcFailover) failover = lc_failover_new(primary);
    g_autoptr(LcSession) session = NULL;
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult second = { FALSE, NULL, NULL };

    body = g_strdup_printf(
        "#!/bin/sh\n"
        "model=\"\"\n"
        "while [ $# -gt 0 ]; do\n"
        "  case \"$1\" in --model) model=\"$2\"; shift ;; esac\n"
        "  shift\n"
        "done\n"
        "cat > /dev/null\n"
        "if [ \"$model\" = opus ] && [ -e '%s' ]; then\n"
        "  echo 'usage limit reached' >&2\n"
        "  exit 1\n"
        "fi\n"
        "printf '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"ok\","
        "\"session_id\":\"sid-%%s\"}' \"$model\"\n",
        flag);
    g_assert_true(g_file_set_contents(script, body, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0755), ==, 0);
    g_assert_cmpint(g_mkdir(api, 0700), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);

    /* Another Claude login, allowed because it bills each use. */
    paid = lc_failover_entry_new("claude-code", "sonnet", api, TRUE);
    g_assert_true(lc_failover_add_fallback(failover, paid, NULL));

    session = lc_session_new("failover:persist", "opus", "sys", dir);
    lc_session_set_failover(session, failover);

    run_turn(session, &first);
    g_assert_no_error(first.error);
    g_assert_cmpstr(lc_session_get_persistent_session_id(session), ==,
                    "sid-opus");

    g_assert_true(g_file_set_contents(flag, "", -1, NULL));
    run_turn(session, &second);
    g_assert_no_error(second.error);
    g_assert_cmpint(lc_session_get_failover_index(session), ==, 1);

    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==, "sid-sonnet");
    g_assert_cmpstr(lc_session_get_persistent_session_id(session), ==,
                    "sid-opus");

    lc_outbound_message_free(first.out);
    lc_outbound_message_free(second.out);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(flag);
    g_unlink(script);
    g_rmdir(api);
    g_rmdir(dir);
}

/*
 * The two lines a real `claude -p --output-format stream-json` wrote for a
 * login that had reached its time limit, then its exit status.  The CLI
 * answers rather than failing: the failure is the text of a synthetic
 * assistant message and of a result line marked "is_error".
 */
#define LOGIN_ENDED_TEXT \
    "Failed to authenticate: this login reached its time limit and " \
    "cannot be renewed. Run `claude auth login` to sign in again, or use " \
    "`claude setup-token` and set CLAUDE_CODE_OAUTH_TOKEN for unattended " \
    "jobs"

static const gchar *LOGIN_ENDED_CLI =
    "#!/bin/sh\n"
    "cat > /dev/null\n"
    "if [ -e \"$(dirname \"$0\")/answer\" ]; then\n"
    "  printf '{\"type\":\"result\",\"subtype\":\"success\","
    "\"is_error\":false,\"result\":\"answered\",\"session_id\":\"s1\"}\\n'\n"
    "  exit 0\n"
    "fi\n"
    "printf '%s\\n' '{\"type\":\"assistant\",\"message\":{\"id\":\"m1\","
    "\"model\":\"<synthetic>\",\"role\":\"assistant\",\"type\":\"message\","
    "\"content\":[{\"type\":\"text\",\"text\":\"" LOGIN_ENDED_TEXT "\"}]},"
    "\"session_id\":\"s1\",\"error\":\"authentication_failed\","
    "\"is_api_error_message\":true}'\n"
    "printf '%s\\n' '{\"type\":\"result\",\"subtype\":\"success\","
    "\"is_error\":true,\"terminal_reason\":\"api_error\","
    "\"session_id\":\"s1\",\"total_cost_usd\":0,"
    "\"result\":\"" LOGIN_ENDED_TEXT "\"}'\n"
    "exit 1\n";

static gchar *
write_cli(const gchar *dir, const gchar *body)
{
    gchar *script = g_build_filename(dir, "claude", NULL);

    g_assert_true(g_file_set_contents(script, body, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);

    return script;
}

/*
 * A login that is gone is a refusal even with no failover list.
 *
 * Streamed, as a session that reports steps runs every turn (the
 * clawtilla channel's sessions do).  Since ai-glib 0.20.0 the CLI's
 * "is_error" result line ends the turn in a GError on the stream path
 * too, with the CLI's text in its message, so the turn is not answered
 * with that text any more: the worker's error branch records the
 * failure, session_note_refusal() classifies it, and lc-app tells the
 * room the turn failed and why.  Before, only a failover list ever
 * classified a failure, so an agent with no ai.fallbacks reported
 * nothing at all while every turn it took failed.
 */
static void
test_session_login_ended_is_a_refusal(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = write_cli(dir, LOGIN_ENDED_CLI);
    g_autoptr(LcSession) session = NULL;
    TurnResult result = { FALSE, NULL, NULL };
    const gchar *message = NULL;
    gint64 reset = -1;

    session = lc_session_new("refusal:login", "opus", "sys", dir);
    lc_session_set_steps_enabled(session, TRUE);
    g_assert_null(lc_session_get_failover(session));

    run_turn(session, &result);
    g_assert_error(result.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
    g_assert_nonnull(strstr(result.error->message, LOGIN_ENDED_TEXT));
    g_assert_null(result.out);

    g_assert_cmpint(lc_session_get_last_refusal(session, &reset, &message),
                    ==, LC_FAILOVER_REASON_SIGNED_OUT);
    g_assert_cmpint(reset, ==, 0);
    g_assert_nonnull(message);
    g_assert_nonnull(strstr(message, "reached its time limit"));
    g_assert_false(lc_session_get_last_turn_answered(session));

    g_clear_error(&result.error);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script);
    g_rmdir(dir);
}

/*
 * Not streamed, the same CLI's turn is an error as well; it is
 * classified the same way.
 *
 * The error is asserted before the reason.  Since ai-glib 0.22.0 the
 * non-streaming path reads the CLI's stream-json transcript, and the
 * login-ended assistant line has the session limit's shape (a
 * <synthetic> model, no tokens); read as a limit, the turn ended as
 * AI_ERROR_SESSION_LIMIT with the CLI's words gone and was classified a
 * usage limit.  Checking the code first says which layer went wrong.
 */
static void
test_session_login_ended_unstreamed_is_a_refusal(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = write_cli(dir, LOGIN_ENDED_CLI);
    g_autoptr(LcSession) session = NULL;
    TurnResult result = { FALSE, NULL, NULL };

    session = lc_session_new("refusal:login-sync", "opus", "sys", dir);

    run_turn(session, &result);
    g_assert_error(result.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
    g_assert_nonnull(strstr(result.error->message, LOGIN_ENDED_TEXT));
    g_assert_cmpint(lc_session_get_last_refusal(session, NULL, NULL), ==,
                    LC_FAILOVER_REASON_SIGNED_OUT);
    g_assert_false(lc_session_get_last_turn_answered(session));

    g_clear_error(&result.error);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script);
    g_rmdir(dir);
}

/*
 * A refusal the client reports as an error is classified the same way
 * with no list: a usage limit, with the reset it states.
 */
static void
test_session_error_with_no_list_is_a_refusal(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = write_cli(dir,
        "#!/bin/sh\ncat > /dev/null\n"
        "echo 'API Error: Claude usage limit reached, try again in 2 "
        "hours' >&2\nexit 1\n");
    g_autoptr(LcSession) session = NULL;
    TurnResult result = { FALSE, NULL, NULL };
    gint64 reset = 0;

    session = lc_session_new("refusal:usage", "opus", "sys", dir);

    run_turn(session, &result);
    g_assert_nonnull(result.error);
    g_assert_cmpint(lc_session_get_last_refusal(session, &reset, NULL), ==,
                    LC_FAILOVER_REASON_USAGE_LIMIT);
    g_assert_cmpint(reset, >, g_get_real_time() / G_USEC_PER_SEC);
    g_assert_false(lc_session_get_last_turn_answered(session));

    g_clear_error(&result.error);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script);
    g_rmdir(dir);
}

static void
run_streamed(LcSessionManager *manager, const gchar *key, TurnResult *r)
{
    LcSession *session = lc_session_manager_get_or_create(manager, key);

    g_assert_nonnull(session);
    lc_session_set_steps_enabled(session, TRUE);
    run_turn(session, r);
}

static void
on_hold_changed(LcSessionManager *manager, gpointer data)
{
    (*(guint *)data)++;
}

/*
 * The account-wide hold, as the supervisor hears it.  Two sessions behind
 * the same dead login are one hold, not two: the frame says "held" with
 * the reason and the CLI's words.  The first answered turn ends it, and
 * the frame says so.  A turn that fails for a reason of its own -- here
 * a plain crash -- neither starts a hold nor ends one.
 */
static void
test_manager_holds_once_and_releases(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = write_cli(dir, LOGIN_ENDED_CLI);
    g_autofree gchar *answer = g_build_filename(dir, "answer", NULL);
    g_autoptr(LcSessionManager) manager = NULL;
    g_autoptr(JsonObject) held = NULL;
    g_autoptr(JsonObject) released = NULL;
    TurnResult a = { FALSE, NULL, NULL };
    TurnResult b = { FALSE, NULL, NULL };
    TurnResult c = { FALSE, NULL, NULL };
    guint changes = 0;

    manager = lc_session_manager_new(4, -1, "opus", "sys", dir);
    g_signal_connect(manager, "hold-changed", G_CALLBACK(on_hold_changed),
                     &changes);
    g_assert_cmpint(lc_session_manager_get_hold(manager, NULL, NULL), ==,
                    LC_FAILOVER_REASON_NONE);

    run_streamed(manager, "room-a", &a);
    run_streamed(manager, "room-b", &b);
    g_assert_cmpuint(changes, ==, 1);
    g_assert_cmpint(lc_session_manager_get_hold(manager, NULL, NULL), ==,
                    LC_FAILOVER_REASON_SIGNED_OUT);

    held = lc_session_manager_hold_to_json(manager);
    g_assert_cmpstr(json_object_get_string_member(held, "state"), ==,
                    "held");
    g_assert_cmpstr(json_object_get_string_member(held, "reason"), ==,
                    "signed-out");
    g_assert_cmpint(json_object_get_int_member(held, "retry_at"), ==, 0);
    g_assert_nonnull(strstr(json_object_get_string_member(held, "message"),
                            "reached its time limit"));

    /* the login is back */
    g_assert_true(g_file_set_contents(answer, "", -1, NULL));
    run_streamed(manager, "room-a", &c);
    g_assert_no_error(c.error);
    g_assert_cmpuint(changes, ==, 2);
    g_assert_cmpint(lc_session_manager_get_hold(manager, NULL, NULL), ==,
                    LC_FAILOVER_REASON_NONE);

    released = lc_session_manager_hold_to_json(manager);
    g_assert_cmpstr(json_object_get_string_member(released, "state"), ==,
                    "primary");
    g_assert_cmpstr(json_object_get_string_member(released, "reason"), ==,
                    "none");

    lc_outbound_message_free(a.out);
    lc_outbound_message_free(b.out);
    lc_outbound_message_free(c.out);
    /* The two refused turns' errors; ASan's leak check caught them. */
    g_clear_error(&a.error);
    g_clear_error(&b.error);
    g_clear_object(&manager);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(answer);
    g_unlink(script);
    g_rmdir(dir);
}

/* A crash is the turn's own failure: no hold. */
static void
test_manager_crash_is_not_a_hold(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = write_cli(dir,
        "#!/bin/sh\ncat > /dev/null\necho 'segmentation fault' >&2\n"
        "exit 139\n");
    g_autoptr(LcSessionManager) manager = NULL;
    TurnResult a = { FALSE, NULL, NULL };
    guint changes = 0;

    manager = lc_session_manager_new(4, -1, "opus", "sys", dir);
    g_signal_connect(manager, "hold-changed", G_CALLBACK(on_hold_changed),
                     &changes);

    run_turn(lc_session_manager_get_or_create(manager, "room-a"), &a);
    g_assert_nonnull(a.error);
    g_assert_cmpuint(changes, ==, 0);
    g_assert_cmpint(lc_session_manager_get_hold(manager, NULL, NULL), ==,
                    LC_FAILOVER_REASON_NONE);

    g_clear_error(&a.error);
    g_clear_object(&manager);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script);
    g_rmdir(dir);
}

/*
 * Nowhere left to go: the refusal is the turn's answer, reported as the
 * error it is rather than swallowed.
 */
static void
test_session_all_held_reports(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failover-XXXXXX", NULL);
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autoptr(LcFailoverEntry) primary =
        lc_failover_entry_new("claude-code", "opus", NULL, FALSE);
    g_autoptr(LcFailoverEntry) sonnet =
        lc_failover_entry_new("claude-code", "sonnet", NULL, FALSE);
    g_autoptr(LcFailover) failover = lc_failover_new(primary);
    g_autoptr(LcSession) session = NULL;
    TurnResult result = { FALSE, NULL, NULL };

    g_assert_true(g_file_set_contents(script,
        "#!/bin/sh\ncat > /dev/null\n"
        "echo 'Error: rate limit exceeded' >&2\nexit 1\n", -1, NULL));
    g_assert_cmpint(g_chmod(script, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);

    g_assert_true(lc_failover_add_fallback(failover, sonnet, NULL));
    session = lc_session_new("failover:held", "opus", "sys", dir);
    lc_session_set_failover(session, failover);

    run_turn(session, &result);
    g_assert_null(result.out);
    g_assert_error(result.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
    g_assert_cmpint(lc_failover_get_held_until(failover, 0), >, 0);
    g_assert_cmpint(lc_failover_get_held_until(failover, 1), >, 0);

    g_clear_error(&result.error);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script);
    g_rmdir(dir);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/failover/classify/codes", test_classify_codes);
    g_test_add_func("/failover/classify/cli-text", test_classify_cli_text);
    g_test_add_func("/failover/classify/none", test_classify_none);
    g_test_add_func("/failover/parse-reset", test_parse_reset);
    g_test_add_func("/failover/entries-normalised", test_entries_normalised);
    g_test_add_func("/failover/pick-in-order", test_pick_in_order);
    g_test_add_func("/failover/backoff", test_backoff);
    g_test_add_func("/failover/stated-reset-is-capped",
                    test_stated_reset_is_capped);
    g_test_add_func("/failover/switch-and-return", test_switch_and_return);
    g_test_add_func("/failover/same-login-keeps-context",
                    test_same_login_keeps_context);
    g_test_add_func("/failover/same-subscription-refused",
                    test_same_subscription_refused);
    g_test_add_func("/failover/rotation-predicate", test_rotation_predicate);
    g_test_add_func("/failover/config", test_config_fallbacks);
    g_test_add_func("/failover/session/ids-per-login",
                    test_session_ids_per_login);
    g_test_add_func("/failover/session/fails-over-and-back",
                    test_session_fails_over_and_back);
    g_test_add_func("/failover/session/persists-the-primary-id",
                    test_session_persists_the_primary_id);
    g_test_add_func("/failover/session/login-ended-is-a-refusal",
                    test_session_login_ended_is_a_refusal);
    g_test_add_func("/failover/session/login-ended-unstreamed-is-a-refusal",
                    test_session_login_ended_unstreamed_is_a_refusal);
    g_test_add_func("/failover/session/error-with-no-list-is-a-refusal",
                    test_session_error_with_no_list_is_a_refusal);
    g_test_add_func("/failover/manager/holds-once-and-releases",
                    test_manager_holds_once_and_releases);
    g_test_add_func("/failover/manager/crash-is-not-a-hold",
                    test_manager_crash_is_not_a_hold);
    g_test_add_func("/failover/session/all-held-reports",
                    test_session_all_held_reports);

    return g_test_run();
}
