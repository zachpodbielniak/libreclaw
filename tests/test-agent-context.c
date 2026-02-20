/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-agent-context.c - Unit tests for LcAgentContext
 */

#include "libreclaw.h"
#include <glib/gstdio.h>

/**
 * test_agent_context_new:
 *
 * Creates an LcAgentContext and verifies the name and workspace
 * getters return the values passed at construction. The system
 * prompt should be %NULL before any identity files are loaded.
 */
static void
test_agent_context_new(void)
{
    g_autoptr(LcAgentContext) ctx = NULL;

    ctx = lc_agent_context_new("clawd", "/tmp/test-workspace");
    g_assert_nonnull(ctx);

    g_assert_cmpstr(lc_agent_context_get_name(ctx), ==, "clawd");
    g_assert_cmpstr(lc_agent_context_get_workspace(ctx), ==,
                    "/tmp/test-workspace");

    /* system prompt should be NULL before loading identity */
    g_assert_null(lc_agent_context_get_system_prompt(ctx));
}

/**
 * test_agent_context_load_identity:
 *
 * Creates a temporary directory with a test identity file, loads it
 * into the agent context, and verifies the assembled system prompt
 * contains the file's content. Cleans up temp files afterwards.
 */
static void
test_agent_context_load_identity(void)
{
    g_autoptr(LcAgentContext) ctx = NULL;
    g_autoptr(GError)  error     = NULL;
    g_autofree gchar  *tmpdir    = NULL;
    g_autofree gchar  *filepath  = NULL;
    gboolean           ret;
    const gchar       *prompt;

    /* create a temp directory to act as the workspace */
    tmpdir = g_dir_make_tmp("lc-test-agent-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(tmpdir);

    /* write a test identity file into the workspace */
    filepath = g_build_filename(tmpdir, "SOUL.md", NULL);
    ret = g_file_set_contents(filepath, "I am a test agent.\n", -1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* create the agent context pointing at our temp workspace */
    ctx = lc_agent_context_new("test-agent", tmpdir);
    g_assert_nonnull(ctx);

    /* load the identity file */
    {
        const gchar *files[] = { "SOUL.md", NULL };
        ret = lc_agent_context_load_identity(ctx, files, &error);
    }
    g_assert_no_error(error);
    g_assert_true(ret);

    /* the system prompt must contain the file's content */
    prompt = lc_agent_context_get_system_prompt(ctx);
    g_assert_nonnull(prompt);
    g_assert_nonnull(strstr(prompt, "I am a test agent."));

    /* the system prompt should also contain the section header */
    g_assert_nonnull(strstr(prompt, "# SOUL.md"));

    /* cleanup temp files */
    g_unlink(filepath);
    g_rmdir(tmpdir);
}

/**
 * test_agent_context_load_missing_files:
 *
 * Attempts to load identity from a workspace where none of the
 * listed files exist. This should return %FALSE with an error set,
 * since zero files were successfully read.
 */
static void
test_agent_context_load_missing_files(void)
{
    g_autoptr(LcAgentContext) ctx = NULL;
    g_autoptr(GError)  error     = NULL;
    g_autofree gchar  *tmpdir    = NULL;
    gboolean           ret;

    /* create an empty temp directory */
    tmpdir = g_dir_make_tmp("lc-test-agent-empty-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(tmpdir);

    ctx = lc_agent_context_new("test-agent", tmpdir);
    g_assert_nonnull(ctx);

    /* try to load files that do not exist */
    {
        const gchar *files[] = { "NONEXISTENT.md", "ALSO_MISSING.md", NULL };

        /* expect two g_warning calls for missing files */
        g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                              "*NONEXISTENT.md*");
        g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                              "*ALSO_MISSING.md*");

        ret = lc_agent_context_load_identity(ctx, files, &error);

        g_test_assert_expected_messages();
    }

    /* should fail because no files could be read */
    g_assert_false(ret);
    g_assert_error(error, LC_ERROR, LC_ERROR_AGENT_IDENTITY);

    /* system prompt should remain NULL */
    g_assert_null(lc_agent_context_get_system_prompt(ctx));

    /* cleanup temp dir */
    g_rmdir(tmpdir);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/agent-context/new", test_agent_context_new);
    g_test_add_func("/agent-context/load-identity",
                    test_agent_context_load_identity);
    g_test_add_func("/agent-context/load-missing-files",
                    test_agent_context_load_missing_files);

    return g_test_run();
}
