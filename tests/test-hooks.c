/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-hooks.c - Unit tests for LcHooks boxed type
 *
 * Tests construction, copy, free, command get/set, has_commands,
 * and lc_hooks_run() with real shell commands.
 */

#include "libreclaw.h"

#include <signal.h>
#include <stdlib.h>
#include <glib/gstdio.h>
#include <string.h>

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/**
 * test_hooks_new_empty:
 *
 * Verifies that a newly created LcHooks has no commands for any
 * hook point, including all 10 points.
 */
static void
test_hooks_new_empty(void)
{
	g_autoptr(LcHooks) hooks = NULL;

	hooks = lc_hooks_new();
	g_assert_nonnull(hooks);

	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_SESSION_START));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_RECEIVE));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_POST_RECEIVE));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_PROMPT));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_POST_PROMPT));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_COMPACTION));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_STT));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_POST_STT));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_TTS));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_POST_TTS));

	g_assert_null(lc_hooks_get_commands(hooks, LC_HOOK_SESSION_START));
	g_assert_null(lc_hooks_get_commands(hooks, LC_HOOK_PRE_PROMPT));
	g_assert_null(lc_hooks_get_commands(hooks, LC_HOOK_PRE_STT));
	g_assert_null(lc_hooks_get_commands(hooks, LC_HOOK_POST_TTS));
}

/**
 * test_hooks_set_and_get:
 *
 * Verifies that set_commands deep-copies the array and get_commands
 * returns it correctly.
 */
static void
test_hooks_set_and_get(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	const gchar *cmds[] = { "echo hello", "/bin/true", NULL };
	GStrv result;

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_SESSION_START, (GStrv)cmds);

	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_SESSION_START));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_PROMPT));

	result = lc_hooks_get_commands(hooks, LC_HOOK_SESSION_START);
	g_assert_nonnull(result);
	g_assert_cmpstr(result[0], ==, "echo hello");
	g_assert_cmpstr(result[1], ==, "/bin/true");
	g_assert_null(result[2]);
}

/**
 * test_hooks_set_null_clears:
 *
 * Verifies that setting NULL clears the commands for a hook point.
 */
static void
test_hooks_set_null_clears(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	const gchar *cmds[] = { "echo test", NULL };

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, (GStrv)cmds);
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_PRE_PROMPT));

	lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, NULL);
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_PROMPT));
	g_assert_null(lc_hooks_get_commands(hooks, LC_HOOK_PRE_PROMPT));
}

/**
 * test_hooks_copy:
 *
 * Verifies that lc_hooks_copy creates a deep copy that is independent
 * of the original.
 */
static void
test_hooks_copy(void)
{
	g_autoptr(LcHooks) original = NULL;
	g_autoptr(LcHooks) copy = NULL;
	const gchar *cmds1[] = { "echo start", NULL };
	const gchar *cmds2[] = { "echo pre", "echo pre2", NULL };
	GStrv result;

	original = lc_hooks_new();
	lc_hooks_set_commands(original, LC_HOOK_SESSION_START, (GStrv)cmds1);
	lc_hooks_set_commands(original, LC_HOOK_PRE_PROMPT, (GStrv)cmds2);

	copy = lc_hooks_copy(original);
	g_assert_nonnull(copy);

	/* Copy has the same commands */
	g_assert_true(lc_hooks_has_commands(copy, LC_HOOK_SESSION_START));
	g_assert_true(lc_hooks_has_commands(copy, LC_HOOK_PRE_PROMPT));
	g_assert_false(lc_hooks_has_commands(copy, LC_HOOK_POST_PROMPT));

	result = lc_hooks_get_commands(copy, LC_HOOK_SESSION_START);
	g_assert_cmpstr(result[0], ==, "echo start");
	g_assert_null(result[1]);

	result = lc_hooks_get_commands(copy, LC_HOOK_PRE_PROMPT);
	g_assert_cmpstr(result[0], ==, "echo pre");
	g_assert_cmpstr(result[1], ==, "echo pre2");
	g_assert_null(result[2]);

	/* Modifying copy does not affect original */
	lc_hooks_set_commands(copy, LC_HOOK_SESSION_START, NULL);
	g_assert_false(lc_hooks_has_commands(copy, LC_HOOK_SESSION_START));
	g_assert_true(lc_hooks_has_commands(original, LC_HOOK_SESSION_START));
}

/**
 * test_hooks_free_null:
 *
 * Verifies that lc_hooks_free(NULL) is safe.
 */
static void
test_hooks_free_null(void)
{
	lc_hooks_free(NULL);
}

/**
 * test_hooks_run_echo:
 *
 * Verifies that lc_hooks_run executes commands and captures stdout.
 */
static void
test_hooks_run_echo(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = { "echo hello-hook", NULL };

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_PRE_PROMPT,
	                      "test-channel", "test-room",
	                      "test-sender", "test-session",
	                      "test-body", NULL, NULL, NULL, NULL);
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "hello-hook"));
}

/**
 * test_hooks_run_env_vars:
 *
 * Verifies that LC_HOOK_* environment variables are passed to
 * hook commands.
 */
static void
test_hooks_run_env_vars(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = {
		"echo $LC_HOOK_POINT:$LC_HOOK_CHANNEL:$LC_HOOK_SENDER",
		NULL
	};

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_SESSION_START, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_SESSION_START,
	                      "matrix", NULL,
	                      "user42", "sess-key",
	                      NULL, NULL, NULL, NULL, NULL);
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output,
	    "session_start:matrix:user42"));
}

/**
 * test_hooks_run_multiple_commands:
 *
 * Verifies that multiple commands have their stdout concatenated.
 */
static void
test_hooks_run_multiple_commands(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = { "echo AAA", "echo BBB", NULL };

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_POST_PROMPT, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_POST_PROMPT,
	                      NULL, NULL, NULL, NULL, NULL,
	                      NULL, NULL, NULL, NULL);
	g_assert_nonnull(output);
	g_assert_true(strstr(output, "AAA") != NULL);
	g_assert_true(strstr(output, "BBB") != NULL);
}

/**
 * test_hooks_run_no_commands:
 *
 * Verifies that running a hook point with no commands returns NULL.
 */
static void
test_hooks_run_no_commands(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	gchar *output;

	hooks = lc_hooks_new();

	output = lc_hooks_run(hooks, LC_HOOK_PRE_RECEIVE,
	                      NULL, NULL, NULL, NULL, NULL,
	                      NULL, NULL, NULL, NULL);
	g_assert_null(output);
}

/**
 * test_hooks_run_failing_command:
 *
 * Verifies that a command that exits non-zero is logged but does
 * not crash, and does not contribute stdout.
 */
static void
test_hooks_run_failing_command(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = { "echo before-fail", "false", "echo after-fail", NULL };

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_PRE_PROMPT,
	                      NULL, NULL, NULL, NULL, NULL,
	                      NULL, NULL, NULL, NULL);
	g_assert_nonnull(output);
	/* before-fail and after-fail should be present; "false" produces nothing */
	g_assert_true(strstr(output, "before-fail") != NULL);
	g_assert_true(strstr(output, "after-fail") != NULL);
}

/**
 * test_hooks_all_points:
 *
 * Verifies that commands can be set independently on all 10 hook points,
 * including the 4 audio hook points added for STT/TTS support.
 */
static void
test_hooks_all_points(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	const gchar *cmds[] = { "echo test", NULL };

	hooks = lc_hooks_new();

	lc_hooks_set_commands(hooks, LC_HOOK_SESSION_START, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_RECEIVE, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_POST_RECEIVE, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_POST_PROMPT, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_COMPACTION, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_STT, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_POST_STT, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_TTS, (GStrv)cmds);
	lc_hooks_set_commands(hooks, LC_HOOK_POST_TTS, (GStrv)cmds);

	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_SESSION_START));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_PRE_RECEIVE));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_POST_RECEIVE));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_PRE_PROMPT));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_POST_PROMPT));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_COMPACTION));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_PRE_STT));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_POST_STT));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_PRE_TTS));
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_POST_TTS));
}

/**
 * test_hooks_compaction_point:
 *
 * Verifies that the compaction hook point works and receives the
 * LC_HOOK_PREV_TOKENS and LC_HOOK_CURR_TOKENS environment variables.
 */
static void
test_hooks_compaction_point(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = {
		"echo $LC_HOOK_POINT:$LC_HOOK_PREV_TOKENS:$LC_HOOK_CURR_TOKENS",
		NULL
	};

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_COMPACTION, (GStrv)cmds);

	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_COMPACTION));

	output = lc_hooks_run(hooks, LC_HOOK_COMPACTION,
	                      "matrix", "!room:example.com",
	                      "@user:example.com", "sess-key",
	                      "Context compacted: 150000 -> 80000 tokens",
	                      "150000", "80000", NULL, NULL);
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "compaction:150000:80000"));
}

/**
 * test_hooks_compaction_no_tokens:
 *
 * Verifies that compaction hook works when token strings are NULL
 * (for other hook points that don't use them).
 */
static void
test_hooks_compaction_no_tokens(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = { "echo $LC_HOOK_POINT", NULL };

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_COMPACTION, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_COMPACTION,
	                      NULL, NULL, NULL, NULL, NULL,
	                      NULL, NULL, NULL, NULL);
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "compaction"));
}

/**
 * test_hooks_run_pre_stt:
 *
 * Verifies that LC_HOOK_PRE_STT fires and exposes LC_HOOK_AUDIO_PATH
 * and LC_HOOK_AUDIO_MIME environment variables.
 */
static void
test_hooks_run_pre_stt(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = {
		"echo $LC_HOOK_POINT:$LC_HOOK_AUDIO_MIME",
		NULL
	};

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_STT, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_PRE_STT,
	                      "matrix", "!room:example.com",
	                      "@user:example.com", "sess-key",
	                      NULL, NULL, NULL,
	                      "/tmp/audio.ogg", "audio/ogg");
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "pre_stt:audio/ogg"));
}

/**
 * test_hooks_run_pre_stt_audio_path:
 *
 * Verifies that LC_HOOK_AUDIO_PATH is exposed to PRE_STT hook commands.
 */
static void
test_hooks_run_pre_stt_audio_path(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = {
		"echo $LC_HOOK_AUDIO_PATH",
		NULL
	};

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_STT, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_PRE_STT,
	                      NULL, NULL, NULL, NULL, NULL,
	                      NULL, NULL,
	                      "/tmp/voice-clip.ogg", "audio/ogg");
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "/tmp/voice-clip.ogg"));
}

/**
 * test_hooks_run_post_stt:
 *
 * Verifies that LC_HOOK_POST_STT fires and exposes LC_HOOK_BODY
 * with the transcribed text.  Stdout is the replacement text.
 */
static void
test_hooks_run_post_stt(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = {
		"echo $LC_HOOK_POINT:$LC_HOOK_BODY",
		NULL
	};

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_POST_STT, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_POST_STT,
	                      "matrix", "!room:example.com",
	                      "@user:example.com", "sess-key",
	                      "hello world", NULL, NULL, NULL, NULL);
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "post_stt:hello world"));
}

/**
 * test_hooks_run_pre_tts:
 *
 * Verifies that LC_HOOK_PRE_TTS fires and exposes LC_HOOK_BODY
 * with the text to synthesize.  Stdout replaces the synthesis input.
 */
static void
test_hooks_run_pre_tts(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = {
		"echo $LC_HOOK_POINT:$LC_HOOK_BODY",
		NULL
	};

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_TTS, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_PRE_TTS,
	                      "matrix", "!room:example.com",
	                      "@user:example.com", "sess-key",
	                      "response text", NULL, NULL, NULL, NULL);
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "pre_tts:response text"));
}

/**
 * test_hooks_run_post_tts:
 *
 * Verifies that LC_HOOK_POST_TTS fires and exposes LC_HOOK_AUDIO_PATH
 * with the path to the synthesized audio file.
 */
static void
test_hooks_run_post_tts(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = {
		"echo $LC_HOOK_POINT:$LC_HOOK_AUDIO_PATH",
		NULL
	};

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_POST_TTS, (GStrv)cmds);

	output = lc_hooks_run(hooks, LC_HOOK_POST_TTS,
	                      "matrix", "!room:example.com",
	                      "@user:example.com", "sess-key",
	                      NULL, NULL, NULL,
	                      "/tmp/tts-output.mp3", NULL);
	g_assert_nonnull(output);
	g_assert_true(g_str_has_prefix(output, "post_tts:/tmp/tts-output.mp3"));
}

/**
 * test_hooks_run_inherited_env_filtered:
 *
 * Regression test for the LC_HOOK_* env var shadowing fix.
 *
 * lc_hooks_run() builds the child environment by copying the process
 * environment and appending LC_HOOK_* variables at the end.  Before the
 * fix, glibc getenv() in the child would return the FIRST match it found,
 * meaning a pre-set LC_HOOK_BODY=INJECTED would take priority over the
 * real message body.  After the fix, inherited LC_HOOK_* entries are
 * stripped before our values are appended, so only our values are visible.
 */
static void
test_hooks_run_inherited_env_filtered(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	g_autofree gchar *output = NULL;
	const gchar *cmds[] = { "echo $LC_HOOK_BODY", NULL };

	/* Simulate an attacker or wrapper script pre-setting LC_HOOK_BODY */
	g_setenv("LC_HOOK_BODY", "INJECTED_VALUE", TRUE);

	hooks = lc_hooks_new();
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, (GStrv)cmds);

	/* Pass the real body value through lc_hooks_run() */
	output = lc_hooks_run(hooks, LC_HOOK_PRE_PROMPT,
	                      "ch", "room", "sender", "session",
	                      "real-body", NULL, NULL, NULL, NULL);

	/* Always clean up the env var, even if assertions below fail */
	g_unsetenv("LC_HOOK_BODY");

	g_assert_nonnull(output);
	/* Hook must see "real-body", not the injected "INJECTED_VALUE" */
	g_assert_nonnull(strstr(output, "real-body"));
	g_assert_null(strstr(output, "INJECTED_VALUE"));
}

/**
 * test_hooks_audio_no_commands:
 *
 * Verifies that audio hook points with no commands registered return NULL.
 */
static void
test_hooks_audio_no_commands(void)
{
	g_autoptr(LcHooks) hooks = NULL;
	gchar *output;

	hooks = lc_hooks_new();

	output = lc_hooks_run(hooks, LC_HOOK_PRE_STT,
	                      NULL, NULL, NULL, NULL, NULL,
	                      NULL, NULL, "/tmp/audio.ogg", "audio/ogg");
	g_assert_null(output);

	output = lc_hooks_run(hooks, LC_HOOK_POST_STT,
	                      NULL, NULL, NULL, NULL, "transcribed",
	                      NULL, NULL, NULL, NULL);
	g_assert_null(output);

	output = lc_hooks_run(hooks, LC_HOOK_PRE_TTS,
	                      NULL, NULL, NULL, NULL, "synthesize me",
	                      NULL, NULL, NULL, NULL);
	g_assert_null(output);

	output = lc_hooks_run(hooks, LC_HOOK_POST_TTS,
	                      NULL, NULL, NULL, NULL, NULL,
	                      NULL, NULL, "/tmp/tts.mp3", NULL);
	g_assert_null(output);
}

/* ========================================================================= */
/* Per-channel-scoped hooks (Since 0.21.0)                                   */
/* ========================================================================= */

/**
 * test_hooks_channel_set_and_get:
 *
 * Setting per-channel commands stores them under the exact channel
 * id and does NOT bleed into the global commands array.
 */
static void
test_hooks_channel_set_and_get(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	const gchar *cmds[] = { "echo matrix-only", NULL };
	GStrv got;

	lc_hooks_set_channel_commands(hooks, "matrix",
	                               LC_HOOK_PRE_RECEIVE, (GStrv)cmds);

	/* Channel-specific lookup returns what we set. */
	got = lc_hooks_get_channel_commands(hooks, "matrix",
	                                     LC_HOOK_PRE_RECEIVE);
	g_assert_nonnull(got);
	g_assert_cmpstr(got[0], ==, "echo matrix-only");
	g_assert_null(got[1]);

	/* Global commands are unchanged (still NULL). */
	g_assert_null(lc_hooks_get_commands(hooks, LC_HOOK_PRE_RECEIVE));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_PRE_RECEIVE));

	/* Other channels still have nothing. */
	g_assert_null(lc_hooks_get_channel_commands(hooks, "local",
	                                             LC_HOOK_PRE_RECEIVE));
}

/**
 * test_hooks_channel_resolve_fallback:
 *
 * resolve() falls back to global when the channel has no override.
 */
static void
test_hooks_channel_resolve_fallback(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	const gchar *global_cmds[] = { "echo global", NULL };
	GStrv got;

	lc_hooks_set_commands(hooks, LC_HOOK_PRE_RECEIVE,
	                       (GStrv)global_cmds);

	got = lc_hooks_resolve_commands(hooks, "matrix",
	                                 LC_HOOK_PRE_RECEIVE);
	g_assert_nonnull(got);
	g_assert_cmpstr(got[0], ==, "echo global");

	/* NULL channel id also falls through to global. */
	got = lc_hooks_resolve_commands(hooks, NULL, LC_HOOK_PRE_RECEIVE);
	g_assert_nonnull(got);
	g_assert_cmpstr(got[0], ==, "echo global");

	/* Hook point with neither channel nor global commands => NULL. */
	g_assert_null(lc_hooks_resolve_commands(hooks, "matrix",
	                                         LC_HOOK_POST_PROMPT));
}

/**
 * test_hooks_channel_resolve_override:
 *
 * Channel-specific commands fully replace the global ones for the
 * matching (channel, point) combination.
 */
static void
test_hooks_channel_resolve_override(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	const gchar *global_cmds[]   = { "echo global",  NULL };
	const gchar *matrix_cmds[]   = { "echo matrix",  NULL };
	GStrv got;

	lc_hooks_set_commands(hooks, LC_HOOK_PRE_RECEIVE,
	                       (GStrv)global_cmds);
	lc_hooks_set_channel_commands(hooks, "matrix",
	                               LC_HOOK_PRE_RECEIVE,
	                               (GStrv)matrix_cmds);

	got = lc_hooks_resolve_commands(hooks, "matrix",
	                                 LC_HOOK_PRE_RECEIVE);
	g_assert_nonnull(got);
	g_assert_cmpstr(got[0], ==, "echo matrix");

	/* Other channels still get the global. */
	got = lc_hooks_resolve_commands(hooks, "email",
	                                 LC_HOOK_PRE_RECEIVE);
	g_assert_cmpstr(got[0], ==, "echo global");
}

/**
 * test_hooks_channel_resolve_bridge_prefix:
 *
 * A channel id with a ':' separator (the LcBridgeChannel pattern,
 * e.g. "bridge:cmacs-zach:1") resolves to the substring before the
 * first ':' when no exact-id override exists.  This lets operators
 * configure hooks for the bridge "type" without enumerating every
 * per-connection id.
 */
static void
test_hooks_channel_resolve_bridge_prefix(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	const gchar *bridge_cmds[] = { "echo bridge", NULL };
	GStrv got;

	lc_hooks_set_channel_commands(hooks, "bridge",
	                               LC_HOOK_SESSION_START,
	                               (GStrv)bridge_cmds);

	got = lc_hooks_resolve_commands(hooks, "bridge:cmacs-zach:1",
	                                 LC_HOOK_SESSION_START);
	g_assert_nonnull(got);
	g_assert_cmpstr(got[0], ==, "echo bridge");

	/* Exact match still wins when both are present. */
	{
		const gchar *exact_cmds[] = { "echo exact", NULL };
		lc_hooks_set_channel_commands(hooks, "bridge:cmacs-zach:1",
		                               LC_HOOK_SESSION_START,
		                               (GStrv)exact_cmds);
		got = lc_hooks_resolve_commands(hooks, "bridge:cmacs-zach:1",
		                                 LC_HOOK_SESSION_START);
		g_assert_cmpstr(got[0], ==, "echo exact");

		/* Sibling per-instance id still resolves via the type. */
		got = lc_hooks_resolve_commands(hooks, "bridge:other:9",
		                                 LC_HOOK_SESSION_START);
		g_assert_cmpstr(got[0], ==, "echo bridge");
	}
}

/**
 * test_hooks_channel_has_commands_for_channel:
 *
 * The new channel-aware has_commands reports TRUE when either a
 * channel-specific override OR the global commands have entries.
 */
static void
test_hooks_channel_has_commands_for_channel(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	const gchar *cmds[] = { "echo x", NULL };

	g_assert_false(lc_hooks_has_commands_for_channel(hooks, "matrix",
	                                                   LC_HOOK_PRE_RECEIVE));

	/* Only channel-specific => TRUE for that channel, FALSE for others. */
	lc_hooks_set_channel_commands(hooks, "matrix",
	                               LC_HOOK_PRE_RECEIVE, (GStrv)cmds);
	g_assert_true(lc_hooks_has_commands_for_channel(hooks, "matrix",
	                                                  LC_HOOK_PRE_RECEIVE));
	g_assert_false(lc_hooks_has_commands_for_channel(hooks, "email",
	                                                   LC_HOOK_PRE_RECEIVE));

	/* Add a global => other channel now reports TRUE via fallback. */
	lc_hooks_set_commands(hooks, LC_HOOK_PRE_RECEIVE, (GStrv)cmds);
	g_assert_true(lc_hooks_has_commands_for_channel(hooks, "email",
	                                                  LC_HOOK_PRE_RECEIVE));

	/* Original single-arg variant only inspects global. */
	g_assert_true(lc_hooks_has_commands(hooks, LC_HOOK_PRE_RECEIVE));
	g_assert_false(lc_hooks_has_commands(hooks, LC_HOOK_POST_PROMPT));
}

/**
 * test_hooks_channel_copy:
 *
 * lc_hooks_copy() deep-copies the per-channel block table, and
 * mutating the copy doesn't affect the original.
 */
static void
test_hooks_channel_copy(void)
{
	g_autoptr(LcHooks) orig = lc_hooks_new();
	g_autoptr(LcHooks) copy = NULL;
	const gchar *m_cmds[] = { "echo matrix", NULL };
	const gchar *e_cmds[] = { "echo email",  NULL };
	GStrv got;

	lc_hooks_set_channel_commands(orig, "matrix",
	                               LC_HOOK_PRE_RECEIVE, (GStrv)m_cmds);
	lc_hooks_set_channel_commands(orig, "email",
	                               LC_HOOK_POST_PROMPT, (GStrv)e_cmds);

	copy = lc_hooks_copy(orig);
	g_assert_nonnull(copy);

	got = lc_hooks_get_channel_commands(copy, "matrix",
	                                     LC_HOOK_PRE_RECEIVE);
	g_assert_cmpstr(got[0], ==, "echo matrix");
	got = lc_hooks_get_channel_commands(copy, "email",
	                                     LC_HOOK_POST_PROMPT);
	g_assert_cmpstr(got[0], ==, "echo email");

	/* Mutate the copy: the original must not see it. */
	{
		const gchar *new_cmds[] = { "echo NEW", NULL };
		lc_hooks_set_channel_commands(copy, "matrix",
		                               LC_HOOK_PRE_RECEIVE,
		                               (GStrv)new_cmds);
		got = lc_hooks_get_channel_commands(orig, "matrix",
		                                     LC_HOOK_PRE_RECEIVE);
		g_assert_cmpstr(got[0], ==, "echo matrix");
	}
}

/**
 * test_hooks_channel_run_fires_specific:
 *
 * lc_hooks_run() with a channel id picks the channel-specific
 * commands when present and the global when not, returning the
 * concatenated stdout of whichever ran.
 */
static void
test_hooks_channel_run_fires_specific(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	const gchar *global_cmds[] = { "echo from-global", NULL };
	const gchar *matrix_cmds[] = { "echo from-matrix", NULL };
	g_autofree gchar *out_matrix = NULL;
	g_autofree gchar *out_other  = NULL;

	lc_hooks_set_commands(hooks, LC_HOOK_PRE_RECEIVE,
	                       (GStrv)global_cmds);
	lc_hooks_set_channel_commands(hooks, "matrix",
	                               LC_HOOK_PRE_RECEIVE,
	                               (GStrv)matrix_cmds);

	out_matrix = lc_hooks_run(hooks, LC_HOOK_PRE_RECEIVE,
	                           "matrix", "room1", "alice", NULL,
	                           "hi", NULL, NULL, NULL, NULL);
	g_assert_nonnull(out_matrix);
	g_assert_true(strstr(out_matrix, "from-matrix") != NULL);
	g_assert_true(strstr(out_matrix, "from-global") == NULL);

	out_other = lc_hooks_run(hooks, LC_HOOK_PRE_RECEIVE,
	                          "email", "room2", "bob", NULL,
	                          "hi", NULL, NULL, NULL, NULL);
	g_assert_nonnull(out_other);
	g_assert_true(strstr(out_other, "from-global") != NULL);
	g_assert_true(strstr(out_other, "from-matrix") == NULL);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

static void
on_hooks_cancelled(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = lc_hooks_run_finish(result, &error);

	(void)source;
	g_assert_null(out);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_main_loop_quit(data);
}

static gboolean
cancel_when_started(gpointer data)
{
	gpointer *d = data;

	if (!g_file_test(d[0], G_FILE_TEST_EXISTS))
		return G_SOURCE_CONTINUE;
	g_cancellable_cancel(d[1]);
	return G_SOURCE_REMOVE;
}

/* Cancelling lc_hooks_run_async() ends the hook that is running, and none
 * after it is started: it only dropped the answer. */
static void
test_hooks_run_async_cancel(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
	g_autofree gchar *dir = g_dir_make_tmp("lc-hooks-XXXXXX", NULL);
	g_autofree gchar *pid = g_build_filename(dir, "pid", NULL);
	g_autofree gchar *second = g_build_filename(dir, "second", NULL);
	g_autofree gchar *one = g_strdup_printf(
		"echo $$ > %s/p; mv %s/p %s; exec sleep 60", dir, dir, pid);
	g_autofree gchar *two = g_strdup_printf("echo > %s", second);
	g_autofree gchar *text = NULL;
	const gchar *cmds[] = { one, two, NULL };
	gpointer d[2] = { pid, cancellable };
	gint i;

	lc_hooks_set_commands(hooks, LC_HOOK_PRE_PROMPT, (GStrv)cmds);
	lc_hooks_run_async(hooks, LC_HOOK_PRE_PROMPT, NULL, NULL, NULL, NULL,
	                   NULL, NULL, NULL, NULL, NULL, cancellable,
	                   on_hooks_cancelled, loop);
	g_timeout_add(5, cancel_when_started, d);
	g_main_loop_run(loop);

	g_assert_true(g_file_get_contents(pid, &text, NULL, NULL));
	for (i = 0; i < 300 && kill(atoi(text), 0) == 0; i++)
		g_usleep(10 * 1000);
	g_assert_cmpint(kill(atoi(text), 0), !=, 0);
	g_usleep(100 * 1000);
	g_assert_false(g_file_test(second, G_FILE_TEST_EXISTS));
	g_unlink(pid);
	g_rmdir(dir);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/hooks/new-empty", test_hooks_new_empty);
	g_test_add_func("/hooks/set-and-get", test_hooks_set_and_get);
	g_test_add_func("/hooks/set-null-clears", test_hooks_set_null_clears);
	g_test_add_func("/hooks/copy", test_hooks_copy);
	g_test_add_func("/hooks/free-null", test_hooks_free_null);
	g_test_add_func("/hooks/run-echo", test_hooks_run_echo);
	g_test_add_func("/hooks/run-env-vars", test_hooks_run_env_vars);
	g_test_add_func("/hooks/run-multiple-commands",
	                test_hooks_run_multiple_commands);
	g_test_add_func("/hooks/run-async-cancel",
	                test_hooks_run_async_cancel);
	g_test_add_func("/hooks/run-no-commands", test_hooks_run_no_commands);
	g_test_add_func("/hooks/run-failing-command",
	                test_hooks_run_failing_command);
	g_test_add_func("/hooks/all-points", test_hooks_all_points);
	g_test_add_func("/hooks/compaction-point",
	                test_hooks_compaction_point);
	g_test_add_func("/hooks/compaction-no-tokens",
	                test_hooks_compaction_no_tokens);
	g_test_add_func("/hooks/run-pre-stt", test_hooks_run_pre_stt);
	g_test_add_func("/hooks/run-pre-stt-audio-path",
	                test_hooks_run_pre_stt_audio_path);
	g_test_add_func("/hooks/run-post-stt", test_hooks_run_post_stt);
	g_test_add_func("/hooks/run-pre-tts", test_hooks_run_pre_tts);
	g_test_add_func("/hooks/run-post-tts", test_hooks_run_post_tts);
	g_test_add_func("/hooks/audio-no-commands",
	                test_hooks_audio_no_commands);
	g_test_add_func("/hooks/run-inherited-env-filtered",
	                test_hooks_run_inherited_env_filtered);

	/* Per-channel-scoped hooks (Since 0.21.0) */
	g_test_add_func("/hooks/channel/set-and-get",
	                test_hooks_channel_set_and_get);
	g_test_add_func("/hooks/channel/resolve-fallback-to-global",
	                test_hooks_channel_resolve_fallback);
	g_test_add_func("/hooks/channel/resolve-channel-overrides-global",
	                test_hooks_channel_resolve_override);
	g_test_add_func("/hooks/channel/resolve-bridge-prefix-match",
	                test_hooks_channel_resolve_bridge_prefix);
	g_test_add_func("/hooks/channel/has-commands-for-channel",
	                test_hooks_channel_has_commands_for_channel);
	g_test_add_func("/hooks/channel/copy-preserves-channel-blocks",
	                test_hooks_channel_copy);
	g_test_add_func("/hooks/channel/run-fires-channel-specific",
	                test_hooks_channel_run_fires_specific);

	return g_test_run();
}
