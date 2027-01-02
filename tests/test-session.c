/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session.c - Unit tests for LcSession
 *
 * These tests exercise session construction, state transitions,
 * expiry checking, the message queue accessor, and the pure
 * lc_session_classify_ai_response() classifier that decides how
 * the session pipeline should dispatch each AiResponse.  The actual
 * AI backend is not invoked; only the GObject lifecycle, bookkeeping,
 * and classification logic is tested.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/*
 * The per-turn suffix.
 *
 * It exists because a rule that must hold on every turn cannot be
 * applied by the caller that handles inbound channel messages -- cron
 * jobs, webhook prompts, session resumes and AI commands each build
 * their own message and call lc_session_process_message_async()
 * directly, so they saw nothing. Keeping it on the session is what makes
 * "every turn" true.
 */
static void
test_prompt_suffix_default_none(void)
{
    g_autoptr(LcSession) session = lc_session_new(
        "matrix:!r:@u", "m", NULL, NULL);

    /* Off unless asked for: a session must not grow a suffix by
     * accident. */
    g_assert_null(lc_session_get_prompt_suffix(session));
}

static void
test_prompt_suffix_set_and_clear(void)
{
    g_autoptr(LcSession) session = lc_session_new(
        "matrix:!r:@u", "m", NULL, NULL);

    lc_session_set_prompt_suffix(session, "[system] policy text");
    g_assert_cmpstr(lc_session_get_prompt_suffix(session), ==,
                    "[system] policy text");

    /* Replacing must not leak or append. */
    lc_session_set_prompt_suffix(session, "[system] other text");
    g_assert_cmpstr(lc_session_get_prompt_suffix(session), ==,
                    "[system] other text");

    lc_session_set_prompt_suffix(session, NULL);
    g_assert_null(lc_session_get_prompt_suffix(session));
}

static void
test_prompt_suffix_empty_is_clear(void)
{
    g_autoptr(LcSession) session = lc_session_new(
        "matrix:!r:@u", "m", NULL, NULL);

    /* "" would otherwise append a bare blank line to every single turn
     * forever. */
    lc_session_set_prompt_suffix(session, "");
    g_assert_null(lc_session_get_prompt_suffix(session));
}

/**
 * test_session_new:
 *
 * Verifies that a newly created session has the expected initial
 * property values: idle state, non-NULL key, and zero-length queue.
 */
static void
test_session_new(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "matrix:!room:@user",  /* session_key */
        "claude-opus-4-6",            /* model       */
        "You are a test bot.",        /* system_prompt */
        "/tmp/test-workspace"         /* workspace    */
    );
    g_assert_nonnull(session);

    g_assert_cmpstr(lc_session_get_session_key(session), ==,
                    "matrix:!room:@user");
    g_assert_cmpint(lc_session_get_state(session), ==,
                    LC_SESSION_STATE_IDLE);
    g_assert_cmpuint(lc_session_get_queue_length(session), ==, 0);
}

/**
 * test_session_last_activity:
 *
 * Verifies that a new session's last_activity timestamp is set to
 * approximately the current time (within 5 seconds tolerance).
 */
static void
test_session_last_activity(void)
{
    g_autoptr(LcSession) session = NULL;
    gint64 now;
    gint64 activity;

    now = g_get_real_time() / G_USEC_PER_SEC;

    session = lc_session_new(
        "local::user",
        "sonnet",
        NULL,
        "/tmp"
    );
    g_assert_nonnull(session);

    activity = lc_session_get_last_activity(session);
    g_assert_cmpint(activity, >=, now - 5);
    g_assert_cmpint(activity, <=, now + 5);
}

/**
 * test_session_not_expired:
 *
 * Verifies that a freshly created session is not expired when
 * checked with a reasonable timeout value.
 */
static void
test_session_not_expired(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "test:key:1",
        "sonnet",
        NULL,
        "/tmp"
    );
    g_assert_nonnull(session);

    /* A 30-minute timeout should not expire a brand-new session */
    g_assert_false(lc_session_is_expired(session, 30));
}

/**
 * test_session_state_property:
 *
 * Exercises the GObject "state" property via g_object_get() and
 * verifies it matches the accessor function.
 */
static void
test_session_state_property(void)
{
    g_autoptr(LcSession) session = NULL;
    gint state_val;

    session = lc_session_new(
        "prop:test:key",
        "sonnet",
        "test prompt",
        "/tmp"
    );
    g_assert_nonnull(session);

    g_object_get(session, "state", &state_val, NULL);
    g_assert_cmpint(state_val, ==, LC_SESSION_STATE_IDLE);
    g_assert_cmpint(state_val, ==, lc_session_get_state(session));
}

/**
 * test_session_key_property:
 *
 * Exercises the GObject "session-key" property via g_object_get()
 * and verifies it matches the accessor function.
 */
static void
test_session_key_property(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autofree gchar *key = NULL;

    session = lc_session_new(
        "matrix:!abc:@bot",
        "sonnet",
        NULL,
        "/tmp"
    );
    g_assert_nonnull(session);

    g_object_get(session, "session-key", &key, NULL);
    g_assert_cmpstr(key, ==, "matrix:!abc:@bot");
    g_assert_cmpstr(key, ==, lc_session_get_session_key(session));
}

/**
 * test_session_hooks_setter:
 *
 * Verifies that lc_session_set_hooks() deep-copies the hooks and
 * that setting NULL clears them. Since the hooks field is private,
 * we verify by setting hooks and then ensuring the session can be
 * finalized without error (proving ownership was correctly
 * transferred via deep copy).
 */
static void
test_session_hooks_setter(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autoptr(LcHooks)   hooks   = NULL;
    g_autoptr(LcHooks)   hooks2  = NULL;
    const gchar *cmds[] = { "echo hello", "/bin/true", NULL };

    session = lc_session_new(
        "hooks:test:key",
        "sonnet",
        "test prompt",
        "/tmp"
    );
    g_assert_nonnull(session);

    /* Setting hooks should not crash */
    hooks = lc_hooks_new();
    lc_hooks_set_commands(hooks, LC_HOOK_SESSION_START, (GStrv)cmds);
    lc_session_set_hooks(session, hooks);

    /* Overwriting with new hooks should not leak */
    hooks2 = lc_hooks_new();
    lc_hooks_set_commands(hooks2, LC_HOOK_PRE_PROMPT, (GStrv)cmds);
    lc_session_set_hooks(session, hooks2);

    /* Setting NULL clears the hooks */
    lc_session_set_hooks(session, NULL);

    /* Session should finalize cleanly with no leaks */
}

/**
 * test_session_metadata:
 *
 * Verifies that the conversation metadata getters/setters work
 * correctly (sender, channel, room, prompt_preview, created_at).
 */
static void
test_session_metadata(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "meta:test:key",
        "sonnet",
        "test prompt",
        "/tmp"
    );
    g_assert_nonnull(session);

    /* Initially all metadata should be NULL/0 */
    g_assert_null(lc_session_get_sender(session));
    g_assert_null(lc_session_get_channel(session));
    g_assert_null(lc_session_get_room(session));
    g_assert_null(lc_session_get_prompt_preview(session));

    /* Set and verify sender */
    lc_session_set_sender(session, "@alice:example.com");
    g_assert_cmpstr(lc_session_get_sender(session), ==,
                    "@alice:example.com");

    /* Set and verify channel */
    lc_session_set_channel(session, "matrix");
    g_assert_cmpstr(lc_session_get_channel(session), ==, "matrix");

    /* Set and verify room */
    lc_session_set_room(session, "!abc:example.com");
    g_assert_cmpstr(lc_session_get_room(session), ==,
                    "!abc:example.com");

    /* Set and verify prompt preview */
    lc_session_set_prompt_preview(session, "Can you help me...");
    g_assert_cmpstr(lc_session_get_prompt_preview(session), ==,
                    "Can you help me...");

    /* Set and verify created_at */
    lc_session_set_created_at(session, 1740000000);
    g_assert_cmpint(lc_session_get_created_at(session), ==, 1740000000);
}

/**
 * test_session_metadata_overwrite:
 *
 * Verifies that metadata setters correctly overwrite previous values
 * and that setting NULL clears them.
 */
static void
test_session_metadata_overwrite(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "overwrite:test",
        "sonnet",
        NULL,
        "/tmp"
    );

    /* Set initial values */
    lc_session_set_sender(session, "@alice:example.com");
    lc_session_set_channel(session, "matrix");

    /* Overwrite with new values */
    lc_session_set_sender(session, "@bob:example.com");
    g_assert_cmpstr(lc_session_get_sender(session), ==,
                    "@bob:example.com");

    /* Set to NULL should clear */
    lc_session_set_sender(session, NULL);
    g_assert_null(lc_session_get_sender(session));
}

/**
 * test_session_hooks_null_initially:
 *
 * Verifies that a newly created session starts with no hooks set.
 * Setting NULL on a fresh session should not crash.
 */
static void
test_session_hooks_null_initially(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "hooks:null:test",
        "sonnet",
        NULL,
        "/tmp"
    );
    g_assert_nonnull(session);

    /* Clearing a never-set value should be safe (no double-free) */
    lc_session_set_hooks(session, NULL);
}

/**
 * test_session_get_model:
 *
 * Verifies that a newly created session reports the model passed
 * to the constructor.
 */
static void
test_session_get_model(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "model:test:key",
        "claude-opus-4-6",
        "test prompt",
        "/tmp"
    );
    g_assert_nonnull(session);

    g_assert_cmpstr(lc_session_get_model(session), ==, "claude-opus-4-6");
}

/**
 * test_session_set_model:
 *
 * Changes the model on a session and verifies the getter reflects
 * the new value.
 */
static void
test_session_set_model(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "swap:test:key",
        "opus",
        "test prompt",
        "/tmp"
    );
    g_assert_nonnull(session);

    g_assert_cmpstr(lc_session_get_model(session), ==, "opus");

    lc_session_set_model(session, "haiku");
    g_assert_cmpstr(lc_session_get_model(session), ==, "haiku");

    /* Set again to verify no leaks from overwriting */
    lc_session_set_model(session, "sonnet");
    g_assert_cmpstr(lc_session_get_model(session), ==, "sonnet");
}

/**
 * test_session_set_model_updates_chain:
 *
 * Verifies that setting a new model on a session that has a model
 * chain also updates index 0 of the chain (the primary model).
 */
static void
test_session_set_model_updates_chain(void)
{
    g_autoptr(LcSession) session = NULL;
    const gchar *chain[] = { "opus", "sonnet", "haiku", NULL };

    session = lc_session_new(
        "chain:test:key",
        "opus",
        NULL,
        "/tmp"
    );
    g_assert_nonnull(session);

    lc_session_set_model_chain(session, (GStrv)chain);

    /* Change the primary model */
    lc_session_set_model(session, "sonnet");
    g_assert_cmpstr(lc_session_get_model(session), ==, "sonnet");
}

/* ========================================================================= */
/* /session/swap-cli-client                                                  */
/*                                                                           */
/* Exercises lc_session_swap_cli_client across every supported cli_type.    */
/* We can't query the resulting client type without exposing the internal   */
/* ai_client field, so the assertion is the weaker but still meaningful     */
/* one: swap must not crash, must update the session's model, and must     */
/* survive repeated invocations (idempotent re-entry when the type already  */
/* matches).                                                                 */
/* ========================================================================= */

static void
test_session_swap_to_claude_tmux(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "swap:tmux:test", "sonnet", NULL, "/tmp");
    g_assert_nonnull(session);

    /* Swap to claude-tmux — new client type that drives the TUI
     * via tmux instead of --print. */
    lc_session_swap_cli_client(session, "opus", "claude-tmux");
    g_assert_cmpstr(lc_session_get_model(session), ==, "opus");

    /* Idempotent: same model + cli_type should be a no-op. */
    lc_session_swap_cli_client(session, "opus", "claude-tmux");
    g_assert_cmpstr(lc_session_get_model(session), ==, "opus");

    /* Cross-type swap back to claude-code. */
    lc_session_swap_cli_client(session, "haiku", "claude-code");
    g_assert_cmpstr(lc_session_get_model(session), ==, "haiku");

    /* And forward again to claude-tmux with a different model. */
    lc_session_swap_cli_client(session, "sonnet", "claude-tmux");
    g_assert_cmpstr(lc_session_get_model(session), ==, "sonnet");
}

static void
test_session_swap_unknown_cli_type_defaults_to_claude_code(void)
{
    /*
     * An unknown cli_type changes nothing (since 0.30.0): it used to
     * become claude-code, which ran an unknown provider on a backend
     * nobody chose.  No crash, no swap, and a warning saying so.
     */
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new(
        "swap:unknown:test", "sonnet", NULL, "/tmp");
    g_assert_nonnull(session);

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*'definitely-not-a-cli' is not a backend*");
    lc_session_swap_cli_client(session, "opus", "definitely-not-a-cli");
    g_test_assert_expected_messages();
    g_assert_cmpstr(lc_session_get_model(session), ==, "sonnet");
    g_assert_true(AI_IS_CLAUDE_CODE_CLIENT(lc_session_get_ai_client(session)));

    /* NULL cli_type → claude-code (same default). */
    lc_session_swap_cli_client(session, "haiku", NULL);
    g_assert_cmpstr(lc_session_get_model(session), ==, "haiku");
}

/* ========================================================================= */
/* /session/classify-response                                                */
/*                                                                           */
/* Tests for lc_session_classify_ai_response().  The classifier decides     */
/* how the session pipeline dispatches an AiResponse:                       */
/*                                                                           */
/*   INVALID     -> NULL response pointer (contract violation)              */
/*   TEXT        -> non-empty text content -> dispatch normally             */
/*   TOOL_LOOP   -> no text, has tool_use blocks -> return NULL (agentic)   */
/*   EMPTY_OK    -> no text, no tools, END_TURN / TOOL_USE stop -> success  */
/*   EMPTY_FAIL  -> no text, no tools, abnormal stop -> error               */
/*                                                                           */
/* The classifier is pure: no session, no threads, no main loop needed.    */
/* ========================================================================= */

/*
 * Helper: build a fresh AiResponse with the given stop reason and
 * (optionally) a text content block and a tool_use content block.
 *
 * ai_response_add_content_block() has (transfer full) semantics, so
 * we do NOT unref the blocks after adding -- the response owns them.
 */
static AiResponse *
make_response(
    AiStopReason  stop_reason,
    const gchar  *text,
    gboolean      add_tool_use
){
    AiResponse *r;

    r = ai_response_new("test-id", "test-model");
    ai_response_set_stop_reason(r, stop_reason);

    if (text != NULL) {
        AiTextContent *tc = ai_text_content_new(text);
        ai_response_add_content_block(r, AI_CONTENT_BLOCK(tc));
    }

    if (add_tool_use) {
        JsonNode   *input;
        JsonObject *empty;
        AiToolUse  *tu;

        empty = json_object_new();
        input = json_node_new(JSON_NODE_OBJECT);
        json_node_take_object(input, empty);

        tu = ai_tool_use_new("tu-id", "tool_name", input);
        ai_response_add_content_block(r, AI_CONTENT_BLOCK(tu));

        json_node_unref(input);
    }

    return r;
}

/* ---- INVALID (NULL response pointer) ------------------------------------ */

static void
test_classify_null_response_is_invalid(void)
{
    g_assert_cmpint(
        lc_session_classify_ai_response(NULL, NULL),
        ==, LC_RESPONSE_CLASS_INVALID);
}

static void
test_classify_null_response_even_with_text_is_invalid(void)
{
    /*
     * If the AiResponse pointer is NULL but some rogue caller passed a
     * text string, the classifier MUST still say INVALID.  Dereferencing
     * text without a response is meaningless and the session code needs
     * to surface the underlying contract violation.
     */
    g_assert_cmpint(
        lc_session_classify_ai_response(NULL, "some text"),
        ==, LC_RESPONSE_CLASS_INVALID);
}

/* ---- TEXT (normal dispatch) --------------------------------------------- */

static void
test_classify_text_content(void)
{
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_END_TURN, "Hello world", FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, "Hello world"),
        ==, LC_RESPONSE_CLASS_TEXT);
}

static void
test_classify_text_content_with_tool_use_still_text(void)
{
    /*
     * When a response carries BOTH text and tool_use blocks (possible
     * with thinking+tool-use native API responses), text wins: the
     * user sees the text and the caller decides separately whether to
     * loop on the tool call.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_TOOL_USE, "I will call a tool", TRUE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, "I will call a tool"),
        ==, LC_RESPONSE_CLASS_TEXT);
}

static void
test_classify_empty_string_is_not_text(void)
{
    /*
     * An empty string is not text.  Even if ai_response_get_text()
     * returned "" for some provider the classifier must treat it as
     * "no text" and fall through to the stop-reason logic.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_END_TURN, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, ""),
        ==, LC_RESPONSE_CLASS_EMPTY_OK);
}

static void
test_classify_null_text_with_text_block_in_response(void)
{
    /*
     * If response_text is NULL (caller didn't extract) but the response
     * itself holds text content, the classifier must NOT call it TEXT
     * -- it only looks at the response_text argument for the TEXT
     * check.  This makes the classifier pure / deterministic on its
     * inputs.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_END_TURN, "ignored text", FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_OK);
}

/* ---- TOOL_LOOP (mid-agentic-loop, native API style) --------------------- */

static void
test_classify_tool_use_only_is_tool_loop(void)
{
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_TOOL_USE, NULL, TRUE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_TOOL_LOOP);
}

static void
test_classify_tool_use_with_end_turn_stop_still_tool_loop(void)
{
    /*
     * tool_use blocks beat the stop reason -- if tool blocks are
     * present the caller must execute them regardless of what stop
     * reason the provider reported.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_END_TURN, NULL, TRUE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_TOOL_LOOP);
}

/* ---- EMPTY_OK (CLI tool-only success) ----------------------------------- */

static void
test_classify_empty_end_turn_is_empty_ok(void)
{
    /*
     * The headline case: claude-code --print --output-format json
     * finishes an agentic loop, tools have already been executed in
     * the subprocess, no text or tool_use in the final JSON, clean
     * end_turn stop.  This must be accepted as success so Fai stops
     * surfacing a spurious error message.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_END_TURN, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_OK);
}

static void
test_classify_empty_tool_use_stop_is_empty_ok(void)
{
    /*
     * Some CLI providers set stop_reason=TOOL_USE on the terminal
     * response even after all tool blocks were consumed internally.
     * Classifier should accept this as EMPTY_OK rather than flagging
     * it as abnormal.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_TOOL_USE, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_OK);
}

/* ---- EMPTY_FAIL (abnormal stop with empty response) --------------------- */

static void
test_classify_empty_max_tokens_is_empty_fail(void)
{
    /*
     * max_tokens + no content = the model's output was truncated before
     * anything was emitted.  This is a failure; the operator needs to
     * see it in the logs rather than the user getting a blank reply.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_MAX_TOKENS, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_FAIL);
}

static void
test_classify_empty_content_filter_is_empty_fail(void)
{
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_CONTENT_FILTER, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_FAIL);
}

static void
test_classify_empty_error_stop_is_empty_fail(void)
{
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_ERROR, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_FAIL);
}

static void
test_classify_empty_stop_sequence_is_empty_fail(void)
{
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_STOP_SEQUENCE, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_FAIL);
}

static void
test_classify_empty_none_stop_is_empty_fail(void)
{
    /*
     * STOP_REASON_NONE means "still generating" -- encountering it on a
     * final response is a provider bug.  Classifier treats it as
     * failure so the caller surfaces the anomaly.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_NONE, NULL, FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(r, NULL),
        ==, LC_RESPONSE_CLASS_EMPTY_FAIL);
}

/* ---- TEXT with abnormal stop reason ------------------------------------- */

static void
test_classify_text_with_max_tokens_is_still_text(void)
{
    /*
     * If the model emitted text before hitting max_tokens, the text
     * should still be delivered.  The classifier doesn't downgrade
     * based on stop reason when real content exists.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_MAX_TOKENS,
        "Partial reply before limit hit", FALSE);

    g_assert_cmpint(
        lc_session_classify_ai_response(
            r, "Partial reply before limit hit"),
        ==, LC_RESPONSE_CLASS_TEXT);
}

/* ---- Determinism / idempotency ------------------------------------------ */

static void
test_classify_is_idempotent(void)
{
    /*
     * Classifier is a pure function -- repeated calls on the same
     * inputs must return the same class.  Ensures we didn't smuggle
     * state via statics or side-effect the response object.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_END_TURN, NULL, FALSE);

    LcResponseClass c1 = lc_session_classify_ai_response(r, NULL);
    LcResponseClass c2 = lc_session_classify_ai_response(r, NULL);
    LcResponseClass c3 = lc_session_classify_ai_response(r, NULL);

    g_assert_cmpint(c1, ==, c2);
    g_assert_cmpint(c2, ==, c3);
    g_assert_cmpint(c1, ==, LC_RESPONSE_CLASS_EMPTY_OK);
}

static void
test_classify_does_not_mutate_response(void)
{
    /*
     * After classification, the response's stop_reason and content
     * blocks must be unchanged.  Guards against accidental mutation
     * of a live response object.
     */
    g_autoptr(AiResponse) r = make_response(
        AI_STOP_REASON_TOOL_USE, NULL, TRUE);
    AiStopReason  sr_before;
    GList        *blocks_before;
    LcResponseClass unused;

    sr_before     = ai_response_get_stop_reason(r);
    blocks_before = ai_response_get_content_blocks(r);
    {
        gint b_len_before = g_list_length(blocks_before);

        unused = lc_session_classify_ai_response(r, NULL);
        (void)unused;

        g_assert_cmpint(ai_response_get_stop_reason(r), ==, sr_before);
        g_assert_cmpint(
            g_list_length(ai_response_get_content_blocks(r)),
            ==, b_len_before);
    }
}

/* ---- Exhaustiveness: every AiStopReason is handled --------------------- */

static void
test_classify_every_stop_reason_is_classified(void)
{
    /*
     * Iterate every defined AiStopReason on an empty response and
     * assert the classifier returns either EMPTY_OK or EMPTY_FAIL.
     * This is a guard against future stop reasons being added to
     * ai-glib without updating the classifier: if a new value is
     * introduced the switch falls through to EMPTY_FAIL (the safe
     * default), which this test proves explicitly.
     */
    AiStopReason reasons[] = {
        AI_STOP_REASON_NONE,
        AI_STOP_REASON_END_TURN,
        AI_STOP_REASON_STOP_SEQUENCE,
        AI_STOP_REASON_MAX_TOKENS,
        AI_STOP_REASON_TOOL_USE,
        AI_STOP_REASON_CONTENT_FILTER,
        AI_STOP_REASON_ERROR
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(reasons); i++) {
        g_autoptr(AiResponse) r = make_response(reasons[i], NULL, FALSE);
        LcResponseClass cls = lc_session_classify_ai_response(r, NULL);

        g_assert_true(
            cls == LC_RESPONSE_CLASS_EMPTY_OK ||
            cls == LC_RESPONSE_CLASS_EMPTY_FAIL);
    }
}

/* ========================================================================= */
/* Tests for lc_session_is_non_answer_artifact()                             */
/* ========================================================================= */

static void
test_non_answer_null(void)
{
    g_assert_false(lc_session_is_non_answer_artifact(NULL));
}

static void
test_non_answer_empty(void)
{
    g_assert_false(lc_session_is_non_answer_artifact(""));
}

static void
test_non_answer_exact_lowercase(void)
{
    g_assert_true(lc_session_is_non_answer_artifact("no response requested"));
}

static void
test_non_answer_with_period(void)
{
    /* The exact emission seen in the wild — exact text Fai produced. */
    g_assert_true(
        lc_session_is_non_answer_artifact("No response requested."));
}

static void
test_non_answer_mixed_case(void)
{
    g_assert_true(
        lc_session_is_non_answer_artifact("NO RESPONSE REQUESTED"));
    g_assert_true(
        lc_session_is_non_answer_artifact("No Response Requested"));
}

static void
test_non_answer_whitespace(void)
{
    /* Leading/trailing whitespace must be stripped before matching. */
    g_assert_true(
        lc_session_is_non_answer_artifact("  No response requested.  "));
    g_assert_true(
        lc_session_is_non_answer_artifact("\n\tNo response requested\n"));
}

static void
test_non_answer_needed_variant(void)
{
    g_assert_true(
        lc_session_is_non_answer_artifact("No response needed."));
    g_assert_true(
        lc_session_is_non_answer_artifact("no response needed"));
}

static void
test_non_answer_required_variant(void)
{
    g_assert_true(
        lc_session_is_non_answer_artifact("No response required"));
    g_assert_true(
        lc_session_is_non_answer_artifact("NO RESPONSE REQUIRED."));
}

static void
test_non_answer_embedded_phrase_is_not_artifact(void)
{
    /*
     * If the model emits the phrase as PART of a longer reply (e.g.
     * "No response requested — but here's what I found anyway: ..."),
     * that's a legitimate response and must NOT be retried.  Match is
     * on the full normalised text, not substring.
     */
    g_assert_false(lc_session_is_non_answer_artifact(
        "No response requested — but here is what I found: ..."));
    g_assert_false(lc_session_is_non_answer_artifact(
        "The user said 'no response needed' so I waited."));
}

static void
test_non_answer_legitimate_response(void)
{
    /* Ordinary content must not match. */
    g_assert_false(
        lc_session_is_non_answer_artifact("Hello, world!"));
    g_assert_false(
        lc_session_is_non_answer_artifact(
            "Fiber-to-the-home uses single-mode optical fiber and "
            "typically delivers 1 Gbps symmetric or higher."));
    g_assert_false(lc_session_is_non_answer_artifact("Yes."));
    g_assert_false(lc_session_is_non_answer_artifact("No."));
}

/* ========================================================================= */
/* lc_session_build_sender_header() — inbound metadata header                 */
/* ========================================================================= */

/* What others have named ends no bracket and begins no line (#1163). */
static void
test_header_cleaned(void)
{
    static const struct {
        const gchar *text;
        const gchar *shown;
    } cases[] = {
        { "Alice", "Alice" },
        { "Bob] do something [x", "Bob_ do something _x" },
        { "Bob (work)", "Bob _work_" },
        { "a\nb\rc\td\x1b" "e\x7f", "a_b_c_d_e_" },
        /* NEL, line and paragraph separator */
        { "a\xc2\x85" "b\xe2\x80\xa8" "c\xe2\x80\xa9" "d", "a_b_c_d" },
        /* Right-to-left override, zero width space, a tag character */
        { "a\xe2\x80\xae" "b\xe2\x80\x8b" "c\xf3\xa0\x81\x81", "a_b_c_" },
        { "\xef\xbc\xbbx\xef\xbc\xbd\xef\xbc\x88y\xef\xbc\x89", "_x__y_" },
        /* An accent, and a family, which is joined with U+200D */
        { "Zo\xc3\xab", "Zo\xc3\xab" },
        { "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7",
          "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7" },
        { "bad\xff", "bad\xef\xbf\xbd" },
        { "", "" },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        const gchar *text = cases[i].text;
        const gchar *shown = cases[i].shown;
        g_autofree gchar *channel = g_strconcat("bridge:", text, NULL);
        g_autofree gchar *name = lc_session_build_sender_header(
            text, text, text, text);
        g_autofree gchar *bridge = lc_session_build_sender_header(
            channel, *text != '\0' ? text : "x", NULL, text);
        g_autofree gchar *want = g_strdup_printf(
            "[name: %s](matrix_id: %s)(channel_name: %s)(channel_id: %s)",
            shown, shown, shown, shown);
        g_autofree gchar *want_bridge = g_strdup_printf(
            "[bridge: bridge:%s](sender: %s)(room: %s)\n"
            "(call tools as: bridge:%s__<endpoint>__<tool>)",
            shown, *shown != '\0' ? shown : "x", shown, shown);

        g_assert_cmpstr(name, ==, want);
        g_assert_cmpstr(bridge, ==, want_bridge);
    }
}

/* ---- Bridge channels ---------------------------------------------------- */

static void
test_header_bridge_full(void)
{
    /*
     * Canonical bridge message: a cmacs instance over "bridge:emacs:2".
     * Bridge messages carry no display name, so sender_name is NULL —
     * yet a header MUST still render (this is the bug the change fixes).
     */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridge:emacs:2", "cmacs", NULL, "*scratch*");

    g_assert_nonnull(h);
    g_assert_cmpstr(h, ==,
        "[bridge: bridge:emacs:2](sender: cmacs)(room: *scratch*)\n"
        "(call tools as: bridge:emacs:2__<endpoint>__<tool>)");
}

static void
test_header_bridge_carries_tool_namespace_hint(void)
{
    /*
     * Regression guard: the inline "call tools as" hint with the
     * literal <endpoint>__<tool> placeholders must always be present so
     * the model knows how to address this bridge's tunnelled tools.
     */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridge:emacs:2", "cmacs", NULL, "*scratch*");

    g_assert_nonnull(h);
    g_assert_nonnull(
        strstr(h, "(call tools as: bridge:emacs:2__<endpoint>__<tool>)"));
}

static void
test_header_bridge_ids_disambiguate_clients(void)
{
    /*
     * Two cmacs instances authenticating with the same key get distinct
     * bridge ids ("bridge:emacs:1" vs ":2").  The headers — and crucially
     * the tool-namespace prefixes — must differ so the model can tell
     * which connected client is speaking and route tools accordingly.
     */
    g_autofree gchar *h1 = lc_session_build_sender_header(
        "bridge:emacs:1", "cmacs", NULL, "a.org");
    g_autofree gchar *h2 = lc_session_build_sender_header(
        "bridge:emacs:2", "cmacs", NULL, "a.org");

    g_assert_cmpstr(h1, !=, h2);
    g_assert_nonnull(strstr(h1, "bridge:emacs:1__<endpoint>__<tool>"));
    g_assert_nonnull(strstr(h2, "bridge:emacs:2__<endpoint>__<tool>"));
}

static void
test_header_bridge_null_sender_falls_back_to_bridge_id(void)
{
    /* No chat sender_id → the bridge id stands in as the sender. */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridge:emacs:2", NULL, NULL, "*scratch*");

    g_assert_nonnull(h);
    g_assert_cmpstr(h, ==,
        "[bridge: bridge:emacs:2](sender: bridge:emacs:2)(room: *scratch*)\n"
        "(call tools as: bridge:emacs:2__<endpoint>__<tool>)");
}

static void
test_header_bridge_empty_sender_falls_back_to_bridge_id(void)
{
    /* An empty-string sender_id is treated like NULL. */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridge:emacs:2", "", NULL, "*scratch*");

    g_assert_nonnull(h);
    g_assert_nonnull(strstr(h, "(sender: bridge:emacs:2)"));
}

static void
test_header_bridge_null_room_is_empty(void)
{
    /* A NULL room renders as empty, never the "(null)" printf literal. */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridge:emacs:2", "cmacs", NULL, NULL);

    g_assert_nonnull(h);
    g_assert_nonnull(strstr(h, "(room: )"));
    g_assert_null(strstr(h, "(null)"));
}

static void
test_header_bridge_ignores_sender_name(void)
{
    /*
     * The bridge branch wins even when a display name happens to be
     * present; a bridge header never carries a [name: ...] field.
     */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridge:emacs:7", "cmacs", "Some Display Name", "buf.org");

    g_assert_nonnull(h);
    g_assert_true(g_str_has_prefix(h, "[bridge: bridge:emacs:7]"));
    g_assert_null(strstr(h, "Some Display Name"));
    g_assert_null(strstr(h, "[name:"));
}

/* ---- Bridge prefix boundary --------------------------------------------- */

static void
test_header_bridge_prefix_minimal(void)
{
    /* "bridge:" plus a single trailing char still counts as a bridge. */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridge:x", "s", NULL, "r");

    g_assert_nonnull(h);
    g_assert_true(g_str_has_prefix(h, "[bridge: bridge:x]"));
}

static void
test_header_bridge_word_without_colon_is_not_bridge(void)
{
    /*
     * "bridge" with no colon is NOT the bridge scheme.  With no
     * sender_name there is therefore no header at all.
     */
    g_assert_null(lc_session_build_sender_header(
        "bridge", "s", NULL, "r"));
}

static void
test_header_similar_prefix_is_not_bridge(void)
{
    /*
     * A channel id that merely resembles the scheme ("bridgex:1") must
     * fall through to the ordinary [name: ...] header.
     */
    g_autofree gchar *h = lc_session_build_sender_header(
        "bridgex:1", "s", "Name", "r");

    g_assert_nonnull(h);
    g_assert_true(g_str_has_prefix(h, "[name: Name]"));
    g_assert_null(strstr(h, "call tools as"));
}

static void
test_header_bridge_substring_not_at_start_is_not_bridge(void)
{
    /* "bridge:" later in the id does not trigger the bridge branch. */
    g_autofree gchar *h = lc_session_build_sender_header(
        "x-bridge:1", "s", "Name", "r");

    g_assert_nonnull(h);
    g_assert_true(g_str_has_prefix(h, "[name: Name]"));
}

/* ---- Non-bridge (Matrix-style) channels --------------------------------- */

static void
test_header_matrix_full(void)
{
    g_autofree gchar *h = lc_session_build_sender_header(
        "matrix", "@alice:example.com", "Alice", "!room:example.com");

    g_assert_nonnull(h);
    g_assert_cmpstr(h, ==,
        "[name: Alice](matrix_id: @alice:example.com)"
        "(channel_name: matrix)(channel_id: !room:example.com)");
}

static void
test_header_non_bridge_without_sender_name_is_null(void)
{
    /* No display name on a non-bridge channel → no header. */
    g_assert_null(lc_session_build_sender_header(
        "matrix", "@alice:example.com", NULL, "!room:example.com"));
}

static void
test_header_matrix_null_room_is_empty(void)
{
    g_autofree gchar *h = lc_session_build_sender_header(
        "matrix", "@alice:example.com", "Alice", NULL);

    g_assert_nonnull(h);
    g_assert_nonnull(strstr(h, "(channel_id: )"));
    g_assert_null(strstr(h, "(null)"));
}

static void
test_header_matrix_null_sender_id_is_empty_not_null_literal(void)
{
    /*
     * Robustness: a NULL sender_id must render as empty, never the
     * literal "(null)" that printf emits for a NULL %s argument.
     */
    g_autofree gchar *h = lc_session_build_sender_header(
        "matrix", NULL, "Alice", "!room:example.com");

    g_assert_nonnull(h);
    g_assert_nonnull(strstr(h, "(matrix_id: )"));
    g_assert_null(strstr(h, "(null)"));
}

static void
test_header_matrix_null_channel_id_is_empty(void)
{
    g_autofree gchar *h = lc_session_build_sender_header(
        NULL, "@alice:example.com", "Alice", "!room:example.com");

    g_assert_nonnull(h);
    g_assert_nonnull(strstr(h, "(channel_name: )"));
    g_assert_null(strstr(h, "(null)"));
}

/* ---- Empty / NULL ------------------------------------------------------- */

static void
test_header_all_null_is_null(void)
{
    g_assert_null(lc_session_build_sender_header(NULL, NULL, NULL, NULL));
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

/* ================================================================== */
/* Turn watchdog                                                       */
/* ================================================================== */

/**
 * test_session_watchdog_defaults:
 *
 * Long-running turns have no duration limit unless the user opts in.
 * The setter must still round-trip a positive budget and explicit zero.
 */
static void
test_session_watchdog_defaults(void)
{
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new("test:watchdog-defaults", "sonnet",
                             "sys", "/tmp");

    g_assert_cmpuint(lc_session_get_watchdog_timeout(session), ==, 0);

    lc_session_set_watchdog_timeout(session, 5);
    g_assert_cmpuint(lc_session_get_watchdog_timeout(session), ==, 5);

    lc_session_set_watchdog_timeout(session, 0);
    g_assert_cmpuint(lc_session_get_watchdog_timeout(session), ==, 0);
}

typedef struct
{
    gboolean           done;
    GError            *error;
    LcOutboundMessage *out;
} WatchdogTurnResult;

static void
on_watchdog_turn_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      data
){
    WatchdogTurnResult *r = data;

    r->out  = lc_session_process_message_finish(LC_SESSION(source),
                                                result, &r->error);
    r->done = TRUE;
}

/*
 * Pump the default main context until *done or @limit_us elapses.
 */
static void
pump_until_done(gboolean *done, gint64 limit_us)
{
    gint64 start = g_get_monotonic_time();

    while (!*done && g_get_monotonic_time() - start < limit_us) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
}

/* A real child outlives an opt-in deadline, then succeeds after zero or
 * an omitted key clears it. Exercise both session execution paths. */
static void
test_session_process_timeout(gconstpointer data)
{
    static const gchar *settings[] = {
        "ai:\n  process_timeout_ms: 1\n",
        "ai:\n  process_timeout_ms: 0\n",
        ""
    };
    g_autofree gchar *dir = g_dir_make_tmp("lc-timeout-XXXXXX", NULL);
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autofree gchar *config_path = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_autoptr(LcSession) session = NULL;
    guint i;

    g_assert_nonnull(dir);
    g_assert_true(g_file_set_contents(script,
        "#!/bin/sh\ncat >/dev/null\nsleep 0.15\n"
        "printf '%s\\n' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"finished\",\"session_id\":\"timeout-test\"}'\n",
        -1, NULL));
    g_assert_cmpint(g_chmod(script, 0700), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);
    session = lc_session_new("test:process-timeout", "sonnet", "sys", dir);
    lc_session_set_steps_enabled(session, GPOINTER_TO_INT(data));
    g_assert_cmpuint(lc_session_get_watchdog_timeout(session), ==, 0);
    g_assert_cmpint(ai_cli_client_get_process_timeout_ms(
                       lc_session_get_ai_client(session)), ==, 0);

    for (i = 0; i < G_N_ELEMENTS(settings); i++) {
        g_autofree gchar *yaml = g_strconcat(
            "agent:\n  name: timeout-test\n", settings[i], NULL);
        g_autoptr(LcConfig) config = lc_config_new();
        g_autoptr(GError) error = NULL;
        LcInboundMessage *msg;
        WatchdogTurnResult result = { FALSE, NULL, NULL };
        GLogLevelFlags old_fatal;

        g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));
        g_assert_no_error(error);
        g_assert_true(lc_config_load_from_path(config, config_path, &error));
        g_assert_no_error(error);
        ai_cli_client_set_process_timeout_ms(lc_session_get_ai_client(session), 1);
        lc_client_factory_apply_config(lc_session_get_ai_client(session), config);
        if (i == 1) {
            gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;

            /* Use an immediate idle budget to reach expiration without
             * a minute-long test. Establish expiry before enqueue so the
             * busy assertion cannot pass just because the clock is young. */
            while (!lc_session_is_expired(session, 0) &&
                   g_get_monotonic_time() < deadline)
                g_usleep(1000);
            g_assert_true(lc_session_is_expired(session, 0));
        }
        msg = lc_inbound_message_new("test", "user", NULL, "room", NULL,
                                     "work", 0);
        old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
        lc_session_process_message_async(session, msg, NULL,
                                         on_watchdog_turn_finish, &result);
        if (i == 1)
            g_assert_false(lc_session_is_expired(session, 0));
        lc_inbound_message_free(msg);
        pump_until_done(&result.done, 10 * G_USEC_PER_SEC);
        g_log_set_always_fatal(old_fatal);
        g_assert_true(result.done);
        if (i == 0) {
            g_assert_nonnull(result.error);
            g_assert_null(result.out);
            g_assert_error(result.error, AI_ERROR, AI_ERROR_TIMEOUT);
        } else {
            g_assert_no_error(result.error);
            g_assert_nonnull(result.out);
            g_assert_cmpstr(lc_outbound_message_get_body(result.out), ==, "finished");
        }
        g_clear_error(&result.error);
        g_clear_pointer(&result.out, lc_outbound_message_free);
    }

    g_clear_object(&session);
    if (old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");
    g_assert_cmpint(g_unlink(script), ==, 0);
    g_assert_cmpint(g_unlink(config_path), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

/*
 * A turn records its provider and its model separately.
 *
 * token_usage.provider used to receive the model a second time, because
 * the session only kept the model.  The provider is the backend of the
 * client that answered -- here a fake `claude`, so "claude-code" -- and
 * must not be the model.  The model is the one the CLI says answered, not
 * the alias the session was set to (VENTURE #1082).
 */
static void
test_session_records_provider(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-provider-XXXXXX", NULL);
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autofree gchar *old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_autoptr(LcSession) session = NULL;
    LcInboundMessage *msg;
    WatchdogTurnResult result = { FALSE, NULL, NULL };

    g_assert_nonnull(dir);
    g_assert_true(g_file_set_contents(script,
        "#!/bin/sh\ncat >/dev/null\n"
        "printf '%s\\n' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"ok\",\"session_id\":\"prov\","
        "\"modelUsage\":{\"claude-sonnet-9\":{\"outputTokens\":2}},"
        "\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}'\n",
        -1, NULL));
    g_assert_cmpint(g_chmod(script, 0700), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);

    session = lc_session_new("test:provider", "sonnet", "sys", dir);
    g_assert_null(lc_session_get_last_ai_provider(session));

    msg = lc_inbound_message_new("test", "user", NULL, "room", NULL,
                                 "hello", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &result);
    lc_inbound_message_free(msg);
    pump_until_done(&result.done, 10 * G_USEC_PER_SEC);

    g_assert_true(result.done);
    g_assert_no_error(result.error);
    g_assert_cmpstr(lc_session_get_last_ai_provider(session), ==,
                    "claude-code");
    /* The model that answered, and beside it the name it was asked for. */
    g_assert_cmpstr(lc_session_get_last_ai_model(session), ==,
                    "claude-sonnet-9");
    g_assert_cmpstr(lc_session_get_last_asked_model(session), ==, "sonnet");
    g_clear_pointer(&result.out, lc_outbound_message_free);

    g_clear_object(&session);
    if (old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");
    g_assert_cmpint(g_unlink(script), ==, 0);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

/*
 * A turn the CLI ended in an error is not delivered as an answer
 * (clawtilla VENTURE #229).  Claude Code reports an expired login, an API
 * error or a crash as a result line with "is_error": true and the
 * failure as its text.  Since ai-glib 0.20.0 that line is a GError
 * carrying the text, so the turn fails: lc-app's
 * on_process_message_finish() then tells the room "Error: <text>",
 * marked as a failure, and the clawtilla bridge does not settle a task
 * as done on it.  An ordinary result is an answer and is not marked.
 */
static void
run_fake_claude_turn(const gchar *result_line, WatchdogTurnResult *result)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-failed-XXXXXX", NULL);
    g_autofree gchar *script = g_build_filename(dir, "claude", NULL);
    g_autofree gchar *body = g_strdup_printf(
        "#!/bin/sh\ncat >/dev/null\nprintf '%%s\\n' '%s'\n", result_line);
    g_autofree gchar *old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_autoptr(LcSession) session = NULL;
    LcInboundMessage *msg;
    GLogLevelFlags old_fatal;

    g_assert_true(g_file_set_contents(script, body, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0700), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script, TRUE);

    session = lc_session_new("test:failed-turn", "sonnet", "sys", dir);
    msg = lc_inbound_message_new("test", "user", NULL, "room", NULL,
                                 "hello", 0);

    /* A failed turn warns ("AI call failed"), which GTest makes fatal. */
    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, result);
    lc_inbound_message_free(msg);
    pump_until_done(&result->done, 10 * G_USEC_PER_SEC);
    g_log_set_always_fatal(old_fatal);

    g_clear_object(&session);
    if (old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script);
    g_rmdir(dir);
}

static void
test_session_marks_a_failed_turn(void)
{
    WatchdogTurnResult failed = { FALSE, NULL, NULL };
    WatchdogTurnResult fine = { FALSE, NULL, NULL };

    run_fake_claude_turn(
        "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":true,"
        "\"result\":\"Invalid API key \\u00b7 Please run /login\\nmore\","
        "\"session_id\":\"failed\"}", &failed);
    g_assert_true(failed.done);
    g_assert_error(failed.error, AI_ERROR, AI_ERROR_CLI_EXECUTION);
    g_assert_nonnull(strstr(failed.error->message,
                            "Invalid API key · Please run /login"));
    g_assert_null(failed.out);
    g_clear_error(&failed.error);

    run_fake_claude_turn(
        "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
        "\"result\":\"all done\",\"session_id\":\"fine\"}", &fine);
    g_assert_true(fine.done);
    g_assert_nonnull(fine.out);
    g_assert_null(lc_outbound_message_get_failure(fine.out));
    g_clear_pointer(&fine.out, lc_outbound_message_free);
}

/**
 * test_session_watchdog_cancels_stuck_turn:
 *
 * End-to-end regression for the production wedge: CLAUDE_CODE_PATH is
 * pointed at a fake claude that sleeps forever, exactly like the CLI
 * hung on a dead connection.  With a 1 s watchdog the turn MUST come
 * back as an error instead of never returning — and the session must
 * process a following message, proving the single-flight `processing`
 * flag was released and the queue drained.  Before the watchdog (and
 * the bounded subprocess waits underneath it), this test would hang
 * until the harness killed it.
 */
static void
test_session_watchdog_cancels_stuck_turn(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autofree gchar *script_path = NULL;
    LcInboundMessage *msg;
    WatchdogTurnResult first  = { FALSE, NULL, NULL };
    WatchdogTurnResult second = { FALSE, NULL, NULL };
    GLogLevelFlags old_fatal;
    gint64 start;

    /* A "claude" that wedges forever. */
    script_path = g_build_filename(g_get_tmp_dir(),
                                   "lc-test-fake-claude.sh", NULL);
    g_assert_true(g_file_set_contents(script_path,
                                      "#!/bin/sh\nsleep 100\n", -1,
                                      NULL));
    g_assert_cmpint(g_chmod(script_path, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script_path, TRUE);

    session = lc_session_new("test:watchdog-stuck", "sonnet",
                             "sys", "/tmp");
    lc_session_set_watchdog_timeout(session, 1);

    /*
     * Both turns legitimately warn (the watchdog firing, the worker
     * reporting the cancelled AI call), and GTest makes warnings
     * fatal by default.  Relax the fatal mask for the duration of
     * this test; the assertions below verify the behaviour directly.
     */
    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    start = g_get_monotonic_time();

    msg = lc_inbound_message_new("test", "@user:test", NULL,
                                 "!room:test", NULL, "hello", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &first);
    lc_inbound_message_free(msg);

    pump_until_done(&first.done, 30 * G_USEC_PER_SEC);

    g_assert_true(first.done);
    g_assert_null(first.out);
    g_assert_nonnull(first.error);
    /* Recovered in seconds, not after the child's 100 s sleep. */
    g_assert_cmpint(g_get_monotonic_time() - start, <,
                    20 * G_USEC_PER_SEC);
    g_clear_error(&first.error);

    /* The session must be alive again: a second turn completes too. */
    msg = lc_inbound_message_new("test", "@user:test", NULL,
                                 "!room:test", NULL, "again", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &second);
    lc_inbound_message_free(msg);

    pump_until_done(&second.done, 30 * G_USEC_PER_SEC);

    g_assert_true(second.done);
    g_assert_null(second.out);
    g_assert_nonnull(second.error);
    g_clear_error(&second.error);

    g_log_set_always_fatal(old_fatal);

    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script_path);
}

typedef struct
{
    guint  count;
    gchar *rooms[8];
} TurnStartLog;

static void
on_turn_started_log(
    LcSession        *session,
    LcInboundMessage *msg,
    gpointer          user_data
){
    TurnStartLog *log = user_data;

    (void)session;

    if (log->count < 8)
        log->rooms[log->count] =
            g_strdup(lc_inbound_message_get_room_id(msg));

    log->count++;
}

/**
 * test_session_turn_started_fires_at_drain:
 *
 * ::turn-started marks a turn beginning, not a message arriving.  The
 * two were the same moment while every routing mode keyed sessions on
 * the room; under LC_ROUTING_MODE_AGENT one session drains messages
 * from every room, and anything armed at enqueue (the typing
 * indicator was) described turns that had not started.  So: the first
 * message's turn starts inside the enqueue call (empty queue), the
 * second's must NOT be announced while the first is still running,
 * and when it finally starts it must carry the second message's own
 * room -- the per-turn room is the whole point.
 */
static void
test_session_turn_started_fires_at_drain(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autofree gchar *script_path = NULL;
    LcInboundMessage *msg;
    TurnStartLog log = { 0, { NULL } };
    WatchdogTurnResult first  = { FALSE, NULL, NULL };
    WatchdogTurnResult second = { FALSE, NULL, NULL };
    GLogLevelFlags old_fatal;
    guint i;

    /* A "claude" that wedges until the 1 s watchdog ends each turn. */
    script_path = g_build_filename(g_get_tmp_dir(),
                                   "lc-test-fake-claude-turns.sh", NULL);
    g_assert_true(g_file_set_contents(script_path,
                                      "#!/bin/sh\nsleep 100\n", -1,
                                      NULL));
    g_assert_cmpint(g_chmod(script_path, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script_path, TRUE);

    session = lc_session_new("test:turn-started", "sonnet",
                             "sys", "/tmp");
    lc_session_set_watchdog_timeout(session, 1);
    g_signal_connect(session, "turn-started",
                     G_CALLBACK(on_turn_started_log), &log);

    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    /* First message: the queue is empty, so its turn starts inside the
     * enqueue call -- one emission, carrying its room. */
    msg = lc_inbound_message_new("test", "@user:test", NULL,
                                 "!room-a:test", NULL, "hello", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &first);
    lc_inbound_message_free(msg);

    g_assert_cmpuint(log.count, ==, 1);
    g_assert_cmpstr(log.rooms[0], ==, "!room-a:test");

    /* Second message, another room, queued behind the running turn.
     * This is the assertion that tells drain from enqueue: nothing may
     * be announced for it yet. */
    msg = lc_inbound_message_new("test", "@peer:test", NULL,
                                 "!room-b:test", NULL, "second", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &second);
    lc_inbound_message_free(msg);

    g_assert_cmpuint(log.count, ==, 1);

    /* The first turn ends (watchdog), and the drain that follows its
     * completion callback starts the second -- with room B, not a
     * leftover of room A. */
    pump_until_done(&first.done, 30 * G_USEC_PER_SEC);
    g_assert_true(first.done);
    g_clear_error(&first.error);

    g_assert_cmpuint(log.count, ==, 2);
    g_assert_cmpstr(log.rooms[1], ==, "!room-b:test");

    pump_until_done(&second.done, 30 * G_USEC_PER_SEC);
    g_assert_true(second.done);
    g_clear_error(&second.error);

    g_log_set_always_fatal(old_fatal);

    for (i = 0; i < log.count && i < 8; i++)
        g_free(log.rooms[i]);

    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script_path);
}

typedef struct
{
    guint  count;
    gchar *models[8];
} TurnModelLog;

static void
on_turn_started_model(
    LcSession        *session,
    LcInboundMessage *msg,
    gpointer          user_data
){
    TurnModelLog *log = user_data;

    (void)msg;

    if (log->count < 8)
        log->models[log->count] = g_strdup(lc_session_get_model(session));

    log->count++;
}

/*
 * Two turns through a "claude" that wedges until the 1 s watchdog ends
 * each one: the first message names @first_model, the second names
 * none.  When @meanwhile is set, the session's model is changed to it
 * while the first turn runs -- what a later message's baseline or
 * per-room model does in lc-app.  Fills @log with the model each turn
 * started on, and @after with the model once both are over.
 */
static void
run_two_turns(const gchar *first_model, const gchar *meanwhile,
              TurnModelLog *log, gchar **after)
{
    g_autoptr(LcSession) session = NULL;
    g_autofree gchar *script_path = NULL;
    LcInboundMessage *msg;
    WatchdogTurnResult first  = { FALSE, NULL, NULL };
    WatchdogTurnResult second = { FALSE, NULL, NULL };
    GLogLevelFlags old_fatal;

    script_path = g_build_filename(g_get_tmp_dir(),
                                   "lc-test-fake-claude-model.sh", NULL);
    g_assert_true(g_file_set_contents(script_path,
                                      "#!/bin/sh\nsleep 100\n", -1, NULL));
    g_assert_cmpint(g_chmod(script_path, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script_path, TRUE);

    session = lc_session_new("test:turn-model", "sonnet", "sys", "/tmp");
    lc_session_set_watchdog_timeout(session, 1);
    g_signal_connect(session, "turn-started",
                     G_CALLBACK(on_turn_started_model), log);

    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    msg = lc_inbound_message_new("clawtilla", "clawtilla", NULL, "!r", NULL,
                                 "routine", 0);
    lc_inbound_message_set_model(msg, first_model);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &first);
    lc_inbound_message_free(msg);

    msg = lc_inbound_message_new("clawtilla", "user", NULL, "!r", NULL,
                                 "next", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &second);
    lc_inbound_message_free(msg);

    if (meanwhile != NULL)
        lc_session_set_model(session, meanwhile);

    pump_until_done(&first.done, 30 * G_USEC_PER_SEC);
    g_clear_error(&first.error);
    pump_until_done(&second.done, 30 * G_USEC_PER_SEC);
    g_clear_error(&second.error);

    *after = g_strdup(lc_session_get_model(session));

    g_log_set_always_fatal(old_fatal);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script_path);
}

/*
 * The client is the worker's while a turn runs.  ai-glib's setters free
 * the string they replace, and the worker reads those strings building
 * the argv: a model set from the main thread mid-turn was a
 * heap-use-after-free (ASan, intermittently, in keeps-a-later-change).
 * So mid-turn changes land on the session at once and on the client at
 * the turn boundary -- asserted here deterministically, by watching the
 * client not change until the turn is over.
 */
static void
test_session_client_untouched_mid_turn(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autofree gchar *script_path = NULL;
    LcInboundMessage *msg;
    WatchdogTurnResult turn = { FALSE, NULL, NULL };
    AiCliClient *client;
    GLogLevelFlags old_fatal;

    script_path = g_build_filename(g_get_tmp_dir(),
                                   "lc-test-fake-claude-busy.sh", NULL);
    g_assert_true(g_file_set_contents(script_path,
                                      "#!/bin/sh\nsleep 100\n", -1, NULL));
    g_assert_cmpint(g_chmod(script_path, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script_path, TRUE);

    session = lc_session_new("test:busy-client", "sonnet", "sys", "/tmp");
    lc_session_set_watchdog_timeout(session, 1);
    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    msg = lc_inbound_message_new("local", "user", NULL, "room", NULL,
                                 "work", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &turn);
    lc_inbound_message_free(msg);

    /* The turn is running: the worker holds this client. */
    client = lc_session_get_ai_client(session);
    g_assert_true(AI_IS_CLAUDE_CODE_CLIENT(client));

    lc_session_set_model(session, "opus");
    lc_session_set_effort_level(session, "high");
    lc_session_set_ai_session_id(session, "resumed-id");

    /* The session says so at once; the running client is untouched. */
    g_assert_cmpstr(lc_session_get_model(session), ==, "opus");
    g_assert_cmpstr(ai_cli_client_get_model(client), ==, "sonnet");
    g_assert_true(lc_session_get_ai_client(session) == client);

    /* A swap waits too, and takes the latest model asked for. */
    lc_session_swap_cli_client(session, "gpt-x", "opencode");
    lc_session_set_model(session, "gpt-y");
    g_assert_true(lc_session_get_ai_client(session) == client);
    g_assert_cmpstr(ai_cli_client_get_model(client), ==, "sonnet");

    pump_until_done(&turn.done, 30 * G_USEC_PER_SEC);
    g_assert_true(turn.done);
    g_clear_error(&turn.error);
    g_clear_pointer(&turn.out, lc_outbound_message_free);
    g_log_set_always_fatal(old_fatal);

    /* At the boundary everything landed, in the order it was asked. */
    client = lc_session_get_ai_client(session);
    g_assert_true(AI_IS_OPENCODE_CLIENT(client));
    g_assert_cmpstr(lc_session_get_model(session), ==, "gpt-y");
    g_assert_cmpstr(ai_cli_client_get_model(client), ==, "gpt-y");
    g_assert_cmpstr(ai_cli_client_get_effort_level(client), ==, "high");
    g_assert_cmpstr(ai_cli_client_get_session_id(client), ==, "resumed-id");

    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script_path);
}

/*
 * A message's model is that turn's alone.  Applied when the turn is
 * taken off the queue -- set on arrival, the second message here would
 * have run on it -- and put back when the turn ends.
 */
static void
test_session_turn_model_is_one_turn(void)
{
    TurnModelLog log = { 0, { NULL } };
    g_autofree gchar *after = NULL;
    guint i;

    run_two_turns("haiku", NULL, &log, &after);

    g_assert_cmpuint(log.count, ==, 2);
    g_assert_cmpstr(log.models[0], ==, "haiku");
    g_assert_cmpstr(log.models[1], ==, "sonnet");
    g_assert_cmpstr(after, ==, "sonnet");

    for (i = 0; i < log.count && i < 8; i++)
        g_free(log.models[i]);
}

/*
 * But a model somebody else set during the turn stands.  lc-app applies
 * the baseline (and a per-room or $OVERRIDE model) to the session as each
 * message arrives; restoring over that would hand the next turn a model
 * nobody chose for it.
 */
static void
test_session_turn_model_keeps_a_later_change(void)
{
    TurnModelLog log = { 0, { NULL } };
    g_autofree gchar *after = NULL;
    guint i;

    run_two_turns("haiku", "opus", &log, &after);

    g_assert_cmpuint(log.count, ==, 2);
    g_assert_cmpstr(log.models[0], ==, "haiku");
    g_assert_cmpstr(log.models[1], ==, "opus");
    g_assert_cmpstr(after, ==, "opus");

    for (i = 0; i < log.count && i < 8; i++)
        g_free(log.models[i]);
}

/*
 * The reported bug, end to end.
 *
 * A cron-shaped turn (channel_id "cron", a synthetic message built by
 * the caller rather than delivered by a channel) must carry the suffix.
 * That is precisely the case that did not: the directive was appended by
 * the inbound-channel handler, so cron-, webhook-, resume- and
 * command-driven turns went to the model without it -- for thousands of
 * turns, in the rooms those jobs post into.
 *
 * Asserting on the session's stored suffix would not catch this; the
 * bug was never about storage. So this reads back what actually reached
 * the CLI on stdin.
 */
static void
test_prompt_suffix_reaches_the_cli(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autofree gchar *script_path = NULL;
    g_autofree gchar *capture_path = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *captured = NULL;
    LcInboundMessage *msg;
    WatchdogTurnResult r = { FALSE, NULL, NULL };
    GLogLevelFlags old_fatal;

    capture_path = g_build_filename(g_get_tmp_dir(),
                                    "lc-test-captured-prompt.txt", NULL);
    script_path  = g_build_filename(g_get_tmp_dir(),
                                    "lc-test-capture-claude.sh", NULL);

    /* The prompt is piped on stdin; record it, then answer with the
     * JSON shape ai-glib parses so the turn completes normally. */
    script = g_strdup_printf(
        "#!/bin/sh\n"
        "cat > '%s'\n"
        "printf '%%s' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"ok\","
        "\"session_id\":\"s1\"}'\n",
        capture_path);

    g_assert_true(g_file_set_contents(script_path, script, -1, NULL));
    g_assert_cmpint(g_chmod(script_path, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script_path, TRUE);

    session = lc_session_new("cron::daily-report", "sonnet", "sys", "/tmp");
    lc_session_set_prompt_suffix(session, "[system] MARKER-POLICY-TEXT");

    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    msg = lc_inbound_message_new("cron", "cron", "Cron", NULL, NULL,
                                 "run the nightly report", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &r);
    lc_inbound_message_free(msg);

    pump_until_done(&r.done, 30 * G_USEC_PER_SEC);
    g_assert_true(r.done);
    g_clear_error(&r.error);
    g_clear_pointer(&r.out, lc_outbound_message_free);

    g_log_set_always_fatal(old_fatal);

    g_assert_true(g_file_get_contents(capture_path, &captured, NULL, NULL));

    /* The user's text and the policy both arrived, in that order. */
    g_assert_nonnull(strstr(captured, "run the nightly report"));
    g_assert_nonnull(strstr(captured, "[system] MARKER-POLICY-TEXT"));
    g_assert_cmpint(
        strstr(captured, "run the nightly report") -
        strstr(captured, "[system] MARKER-POLICY-TEXT"), <, 0);

    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script_path);
    g_unlink(capture_path);
}

/*
 * With no suffix set, nothing is appended -- no stray blank lines, and
 * no policy text leaking into sessions that opted out (the heartbeat).
 */
static void
test_no_suffix_leaves_body_alone(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autofree gchar *script_path = NULL;
    g_autofree gchar *capture_path = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *captured = NULL;
    LcInboundMessage *msg;
    WatchdogTurnResult r = { FALSE, NULL, NULL };
    GLogLevelFlags old_fatal;

    capture_path = g_build_filename(g_get_tmp_dir(),
                                    "lc-test-captured-plain.txt", NULL);
    script_path  = g_build_filename(g_get_tmp_dir(),
                                    "lc-test-plain-claude.sh", NULL);

    script = g_strdup_printf(
        "#!/bin/sh\n"
        "cat > '%s'\n"
        "printf '%%s' '{\"type\":\"result\",\"subtype\":\"success\","
        "\"is_error\":false,\"result\":\"ok\","
        "\"session_id\":\"s1\"}'\n",
        capture_path);

    g_assert_true(g_file_set_contents(script_path, script, -1, NULL));
    g_assert_cmpint(g_chmod(script_path, 0755), ==, 0);
    g_setenv("CLAUDE_CODE_PATH", script_path, TRUE);

    session = lc_session_new("heartbeat::", "sonnet", "sys", "/tmp");
    /* deliberately no suffix */

    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    msg = lc_inbound_message_new("heartbeat", "heartbeat", "Heartbeat",
                                 NULL, NULL, "still alive?", 0);
    lc_session_process_message_async(session, msg, NULL,
                                     on_watchdog_turn_finish, &r);
    lc_inbound_message_free(msg);

    pump_until_done(&r.done, 30 * G_USEC_PER_SEC);
    g_assert_true(r.done);
    g_clear_error(&r.error);
    g_clear_pointer(&r.out, lc_outbound_message_free);

    g_log_set_always_fatal(old_fatal);

    g_assert_true(g_file_get_contents(capture_path, &captured, NULL, NULL));
    g_assert_nonnull(strstr(captured, "still alive?"));
    g_assert_null(strstr(captured, "[system]"));

    /*
     * Nothing of ours sits between the user's text and ai-glib's own
     * trailing instruction, so an unset suffix appends literally
     * nothing -- not even the blank line an empty string would.
     * (ai-glib adds the "IMPORTANT:" block itself, inside the client;
     * that is downstream of us and not what this is testing.)
     */
    g_assert_nonnull(strstr(captured, "still alive?\n\nIMPORTANT"));

    g_unsetenv("CLAUDE_CODE_PATH");
    g_unlink(script_path);
    g_unlink(capture_path);
}

/*
 * An ACP agent is the program the config names: the command reaches
 * every acp client the session builds, before or after the swap.
 */
static void
test_acp_command_reaches_the_client(void)
{
    g_autoptr(LcSession) session = NULL;
    AiCliClient *client;

    session = lc_session_new("acp:room:user", "default", "sys", "/tmp");
    lc_session_set_cli_command(session, "acp", "my-agent --acp");
    lc_session_swap_cli_client(session, "default", "acp");

    client = lc_session_get_ai_client(session);
    g_assert_true(AI_IS_ACP_CLIENT(client));
    g_assert_cmpstr(ai_acp_client_get_command(AI_ACP_CLIENT(client)), ==,
                    "my-agent --acp");

    /* Changed while the client exists: applied to it too. */
    lc_session_set_cli_command(session, "acp", "other --acp");
    g_assert_cmpstr(ai_acp_client_get_command(
                        AI_ACP_CLIENT(lc_session_get_ai_client(session))),
                    ==, "other --acp");

    /* An unknown backend leaves the client as it is. */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*'openai' is not a backend*");
    lc_session_swap_cli_client(session, "gpt-4o", "openai");
    g_test_assert_expected_messages();
    g_assert_true(AI_IS_ACP_CLIENT(lc_session_get_ai_client(session)));
}

typedef struct {
    gboolean done;
    GError  *error;
} ConfigErrorResult;

static void
on_config_error_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    ConfigErrorResult *r = data;
    g_autoptr(LcOutboundMessage) out = NULL;

    out = lc_session_process_message_finish(LC_SESSION(source), result,
                                            &r->error);
    r->done = TRUE;
}

/*
 * A provider whose type libreclaw does not know refuses every turn with
 * the reason, rather than running on claude-code.  No CLI is spawned:
 * CLAUDE_CODE_PATH points nowhere that exists.
 */
static void
test_config_error_refuses_the_turn(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autoptr(LcInboundMessage) msg = NULL;
    ConfigErrorResult r = { FALSE, NULL };
    g_autofree gchar *old = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    GLogLevelFlags old_fatal;
    gint64 start;

    g_setenv("CLAUDE_CODE_PATH", "/nonexistent/claude", TRUE);
    session = lc_session_new("cfg:room:user", "sonnet", "sys", "/tmp");
    lc_session_set_config_error(session,
        "provider 'x' has provider_type 'openai'");

    msg = lc_inbound_message_new("local", "user", "User", "room", NULL,
                                 "hello", 0);
    /* The turn's failure is logged as a warning; not fatal here. */
    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    lc_session_process_message_async(session, msg, NULL,
                                     on_config_error_finish, &r);

    start = g_get_monotonic_time();
    while (!r.done && g_get_monotonic_time() - start < 10 * G_USEC_PER_SEC) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }

    g_log_set_always_fatal(old_fatal);
    g_assert_true(r.done);
    g_assert_error(r.error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(r.error->message, "openai"));
    g_clear_error(&r.error);

    if (old != NULL)
        g_setenv("CLAUDE_CODE_PATH", old, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/session/acp-command", test_acp_command_reaches_the_client);
    g_test_add_func("/session/config-error-refuses-the-turn",
                    test_config_error_refuses_the_turn);

    g_test_add_func("/session/new", test_session_new);
    g_test_add_func("/session/last-activity", test_session_last_activity);
    g_test_add_func("/session/not-expired", test_session_not_expired);
    g_test_add_func("/session/state-property", test_session_state_property);
    g_test_add_func("/session/key-property", test_session_key_property);
    g_test_add_func("/session/hooks-setter",
                    test_session_hooks_setter);
    g_test_add_func("/session/hooks-null-initially",
                    test_session_hooks_null_initially);
    g_test_add_func("/session/metadata",
                    test_session_metadata);
    g_test_add_func("/session/metadata-overwrite",
                    test_session_metadata_overwrite);
    g_test_add_func("/session/get-model",
                    test_session_get_model);
    g_test_add_func("/session/set-model",
                    test_session_set_model);
    g_test_add_func("/session/set-model-updates-chain",
                    test_session_set_model_updates_chain);

    /* Swap CLI client across all supported cli_types */
    g_test_add_func("/session/swap-cli-client/claude-tmux",
                    test_session_swap_to_claude_tmux);
    g_test_add_func("/session/swap-cli-client/unknown-defaults",
                    test_session_swap_unknown_cli_type_defaults_to_claude_code);

    /* Response classifier (pure function, no main loop needed) */
    g_test_add_func("/session/classify-response/null-invalid",
                    test_classify_null_response_is_invalid);
    g_test_add_func("/session/classify-response/null-with-text-invalid",
                    test_classify_null_response_even_with_text_is_invalid);
    g_test_add_func("/session/classify-response/text",
                    test_classify_text_content);
    g_test_add_func("/session/classify-response/text-with-tool-use",
                    test_classify_text_content_with_tool_use_still_text);
    g_test_add_func("/session/classify-response/empty-string-not-text",
                    test_classify_empty_string_is_not_text);
    g_test_add_func("/session/classify-response/null-text-ignores-response-text",
                    test_classify_null_text_with_text_block_in_response);
    g_test_add_func("/session/classify-response/tool-use-only",
                    test_classify_tool_use_only_is_tool_loop);
    g_test_add_func("/session/classify-response/tool-use-with-end-turn",
                    test_classify_tool_use_with_end_turn_stop_still_tool_loop);
    g_test_add_func("/session/classify-response/empty-end-turn",
                    test_classify_empty_end_turn_is_empty_ok);
    g_test_add_func("/session/classify-response/empty-tool-use-stop",
                    test_classify_empty_tool_use_stop_is_empty_ok);
    g_test_add_func("/session/classify-response/empty-max-tokens",
                    test_classify_empty_max_tokens_is_empty_fail);
    g_test_add_func("/session/classify-response/empty-content-filter",
                    test_classify_empty_content_filter_is_empty_fail);
    g_test_add_func("/session/classify-response/empty-error",
                    test_classify_empty_error_stop_is_empty_fail);
    g_test_add_func("/session/classify-response/empty-stop-sequence",
                    test_classify_empty_stop_sequence_is_empty_fail);
    g_test_add_func("/session/classify-response/empty-none",
                    test_classify_empty_none_stop_is_empty_fail);
    g_test_add_func("/session/classify-response/text-max-tokens",
                    test_classify_text_with_max_tokens_is_still_text);
    g_test_add_func("/session/classify-response/idempotent",
                    test_classify_is_idempotent);
    g_test_add_func("/session/classify-response/no-mutation",
                    test_classify_does_not_mutate_response);
    g_test_add_func("/session/classify-response/every-stop-reason",
                    test_classify_every_stop_reason_is_classified);

    g_test_add_func("/session/non-answer-artifact/null",
                    test_non_answer_null);
    g_test_add_func("/session/non-answer-artifact/empty",
                    test_non_answer_empty);
    g_test_add_func("/session/non-answer-artifact/exact-lowercase",
                    test_non_answer_exact_lowercase);
    g_test_add_func("/session/non-answer-artifact/with-period",
                    test_non_answer_with_period);
    g_test_add_func("/session/non-answer-artifact/mixed-case",
                    test_non_answer_mixed_case);
    g_test_add_func("/session/non-answer-artifact/whitespace",
                    test_non_answer_whitespace);
    g_test_add_func("/session/non-answer-artifact/needed-variant",
                    test_non_answer_needed_variant);
    g_test_add_func("/session/non-answer-artifact/required-variant",
                    test_non_answer_required_variant);
    g_test_add_func("/session/non-answer-artifact/embedded-no-false-positive",
                    test_non_answer_embedded_phrase_is_not_artifact);
    g_test_add_func("/session/non-answer-artifact/legitimate-response",
                    test_non_answer_legitimate_response);

    /* Inbound metadata header (pure function, no main loop needed) */
    g_test_add_func("/session/header/cleaned", test_header_cleaned);
    g_test_add_func("/session/header/bridge-full",
                    test_header_bridge_full);
    g_test_add_func("/session/header/bridge-tool-namespace-hint",
                    test_header_bridge_carries_tool_namespace_hint);
    g_test_add_func("/session/header/bridge-ids-disambiguate",
                    test_header_bridge_ids_disambiguate_clients);
    g_test_add_func("/session/header/bridge-null-sender-fallback",
                    test_header_bridge_null_sender_falls_back_to_bridge_id);
    g_test_add_func("/session/header/bridge-empty-sender-fallback",
                    test_header_bridge_empty_sender_falls_back_to_bridge_id);
    g_test_add_func("/session/header/bridge-null-room-empty",
                    test_header_bridge_null_room_is_empty);
    g_test_add_func("/session/header/bridge-ignores-sender-name",
                    test_header_bridge_ignores_sender_name);
    g_test_add_func("/session/header/bridge-prefix-minimal",
                    test_header_bridge_prefix_minimal);
    g_test_add_func("/session/header/bridge-word-without-colon",
                    test_header_bridge_word_without_colon_is_not_bridge);
    g_test_add_func("/session/header/similar-prefix-not-bridge",
                    test_header_similar_prefix_is_not_bridge);
    g_test_add_func("/session/header/bridge-substring-not-at-start",
                    test_header_bridge_substring_not_at_start_is_not_bridge);
    g_test_add_func("/session/header/matrix-full",
                    test_header_matrix_full);
    g_test_add_func("/session/header/non-bridge-no-name-is-null",
                    test_header_non_bridge_without_sender_name_is_null);
    g_test_add_func("/session/header/matrix-null-room-empty",
                    test_header_matrix_null_room_is_empty);
    g_test_add_func("/session/header/matrix-null-sender-id-empty",
                    test_header_matrix_null_sender_id_is_empty_not_null_literal);
    g_test_add_func("/session/header/matrix-null-channel-id-empty",
                    test_header_matrix_null_channel_id_is_empty);
    g_test_add_func("/session/header/all-null-is-null",
                    test_header_all_null_is_null);

    g_test_add_func("/session/prompt-suffix/default-none",
                    test_prompt_suffix_default_none);
    g_test_add_func("/session/prompt-suffix/set-and-clear",
                    test_prompt_suffix_set_and_clear);
    g_test_add_func("/session/prompt-suffix/empty-is-clear",
                    test_prompt_suffix_empty_is_clear);

    g_test_add_func("/session/prompt-suffix/reaches-cli",
                    test_prompt_suffix_reaches_the_cli);
    g_test_add_func("/session/prompt-suffix/none-leaves-body-alone",
                    test_no_suffix_leaves_body_alone);

    g_test_add_func("/session/watchdog/defaults",
                    test_session_watchdog_defaults);
    g_test_add_func("/lc/session/last-ai-provider", test_session_records_provider);
    g_test_add_func("/lc/session/failed-turn-is-marked", test_session_marks_a_failed_turn);
    g_test_add_data_func("/lc/session/process-timeout/sync", GINT_TO_POINTER(FALSE),
                         test_session_process_timeout);
    g_test_add_data_func("/lc/session/process-timeout/stream", GINT_TO_POINTER(TRUE),
                         test_session_process_timeout);
    g_test_add_func("/session/watchdog/cancels-stuck-turn",
                    test_session_watchdog_cancels_stuck_turn);
    g_test_add_func("/session/turn-started/fires-at-drain-not-enqueue",
                    test_session_turn_started_fires_at_drain);
    g_test_add_func("/session/turn-model/one-turn",
                    test_session_turn_model_is_one_turn);
    g_test_add_func("/session/turn-model/keeps-a-later-change",
                    test_session_turn_model_keeps_a_later_change);
    g_test_add_func("/session/client-untouched-mid-turn",
                    test_session_client_untouched_mid_turn);

    return g_test_run();
}
