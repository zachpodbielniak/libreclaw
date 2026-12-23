/*
 * test-hatch.c - Unit tests for LcHatchContext workspace scaffolding
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"

#include <string.h>
#include <glib/gstdio.h>

/* ── helpers ──────────────────────────────────────────────────────── */

/*
 * Hatch a minimal workspace (one local channel, Claude provider, emacs
 * preamble enabled) into a fresh temp directory, read back the
 * generated CMACS_EMACS_CHANNEL.md, remove the temp tree, and return
 * the file contents.  The returned string is transfer-full.
 */
static gchar *
hatch_emacs_preamble(void)
{
    g_autoptr(GError)         error    = NULL;
    g_autoptr(LcHatchContext) ctx      = NULL;
    g_autofree gchar         *tmp      = NULL;
    g_autofree gchar         *ppath    = NULL;
    g_autofree gchar         *cfg      = NULL;
    g_autofree gchar         *gitig    = NULL;
    gchar                    *contents = NULL;
    gboolean                  ok;

    tmp = g_dir_make_tmp("lc-hatch-test-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(tmp);

    ctx = lc_hatch_context_new(tmp);
    g_assert_nonnull(ctx);

    ok = lc_hatch_set_workspace_name(ctx, "testbot", &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    ok = lc_hatch_set_ai_provider(ctx, LC_HATCH_AI_CLAUDE, &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    ok = lc_hatch_add_local_channel(ctx, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    ok = lc_hatch_include_emacs_preamble(ctx, &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    ok = lc_hatch_finalize(ctx, TRUE, &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    ppath = g_build_filename(tmp, "CMACS_EMACS_CHANNEL.md", NULL);
    ok = g_file_get_contents(ppath, &contents, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    g_assert_nonnull(contents);

    /* Best-effort cleanup of the temp workspace. */
    cfg   = g_build_filename(tmp, "config.yaml", NULL);
    gitig = g_build_filename(tmp, ".gitignore", NULL);
    g_unlink(ppath);
    g_unlink(cfg);
    g_unlink(gitig);
    g_rmdir(tmp);

    return contents;
}

/* ── emacs preamble: bridge guidance ──────────────────────────────── */

static void
test_emacs_preamble_has_bridge_section(void)
{
    g_autofree gchar *md = hatch_emacs_preamble();

    g_assert_nonnull(strstr(md, "## Bridge-tunnelled MCP tools"));
}

static void
test_emacs_preamble_documents_namespacing(void)
{
    g_autofree gchar *md = hatch_emacs_preamble();

    /* The convention the model needs in order to call a bridge's
     * tunnelled tools must be spelled out in the system prompt. */
    g_assert_nonnull(strstr(md, "<bridge-id>__<endpoint>__<tool>"));
}

static void
test_emacs_preamble_example_matches_runtime_header(void)
{
    /*
     * The worked example baked into the preamble must stay byte-for-byte
     * in sync with the header lc_session_build_sender_header() actually
     * emits at runtime.  If the runtime format drifts, the system-prompt
     * guidance silently becomes wrong — this test fails loudly instead.
     */
    g_autofree gchar *md     = hatch_emacs_preamble();
    g_autofree gchar *header = lc_session_build_sender_header(
        "bridge:emacs:2", "cmacs", NULL, "*scratch*");

    g_assert_nonnull(header);
    g_assert_nonnull(strstr(md, header));
}

/*
 * config.yaml holds the access tokens the wizard was given, so it is the
 * owner's alone -- a file that was readable before included -- and git
 * is told to leave it out.
 */
static void
test_config_is_private(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(LcHatchContext) ctx = NULL;
    g_autofree gchar *tmp = NULL;
    g_autofree gchar *cfg = NULL;
    g_autofree gchar *gitig = NULL;
    g_autofree gchar *ignored = NULL;
    g_auto(GStrv) lines = NULL;
    GStatBuf st;

    tmp = g_dir_make_tmp("lc-hatch-test-XXXXXX", &error);
    g_assert_no_error(error);
    cfg   = g_build_filename(tmp, "config.yaml", NULL);
    gitig = g_build_filename(tmp, ".gitignore", NULL);

    ctx = lc_hatch_context_new(tmp);
    g_assert_true(lc_hatch_set_workspace_name(ctx, "testbot", NULL));
    g_assert_true(lc_hatch_set_ai_provider(ctx, LC_HATCH_AI_CLAUDE, NULL));
    g_assert_true(lc_hatch_add_local_channel(ctx, NULL, NULL));

    g_assert_true(lc_hatch_finalize(ctx, TRUE, &error));
    g_assert_no_error(error);
    g_assert_cmpint(g_stat(cfg, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0777, ==, 0600);

    g_assert_cmpint(g_chmod(cfg, 0644), ==, 0);
    g_assert_true(lc_hatch_finalize(ctx, TRUE, &error));
    g_assert_no_error(error);
    g_assert_cmpint(g_stat(cfg, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0777, ==, 0600);

    g_assert_true(g_file_get_contents(gitig, &ignored, NULL, NULL));
    lines = g_strsplit(ignored, "\n", -1);
    g_assert_true(g_strv_contains((const gchar * const *)lines,
                                  "config.yaml") ||
                  g_strv_contains((const gchar * const *)lines,
                                  "/config.yaml"));

    g_unlink(cfg);
    g_unlink(gitig);
    g_assert_cmpint(g_rmdir(tmp), ==, 0);
}

/* ── main ─────────────────────────────────────────────────────────── */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/hatch/emacs-preamble/bridge-section",
                    test_emacs_preamble_has_bridge_section);
    g_test_add_func("/hatch/emacs-preamble/namespacing",
                    test_emacs_preamble_documents_namespacing);
    g_test_add_func("/hatch/emacs-preamble/example-matches-runtime",
                    test_emacs_preamble_example_matches_runtime_header);
    g_test_add_func("/hatch/config-is-private", test_config_is_private);

    return g_test_run();
}
