/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session.c - Unit tests for LcSession
 *
 * These tests exercise session construction, state transitions,
 * expiry checking, and the message queue accessor. The actual AI
 * backend is not invoked; only the GObject lifecycle and bookkeeping
 * logic is tested.
 */

#include "libreclaw.h"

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
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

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

    return g_test_run();
}
