/*
 * lc-hatch.c - hatch subcommand: agent workspace scaffolding wizard
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "ai-glib.h"
#include "lc-hatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ── Spinner ──────────────────────────────────────────────── */

typedef struct {
    gint      stop;   /* atomic flag: non-zero = stop */
    GThread  *thread;
    const gchar *label;
} HatchSpinner;

static gpointer
spinner_thread_func(gpointer user_data)
{
    HatchSpinner      *sp     = (HatchSpinner *)user_data;
    static const char *frames[] = {
        "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
    };
    int i = 0;

    while (!g_atomic_int_get(&sp->stop)) {
        fprintf(stderr, "\r\033[2m[hatch]\033[0m %s  %s ",
                sp->label, frames[i % G_N_ELEMENTS(frames)]);
        fflush(stderr);
        g_usleep(80000); /* 80 ms per frame */
        i++;
    }

    /* Erase the spinner line */
    fprintf(stderr, "\r\033[K");
    fflush(stderr);
    return NULL;
}

static HatchSpinner *
spinner_start(const gchar *label)
{
    HatchSpinner *sp = g_new0(HatchSpinner, 1);
    sp->label = label;
    g_atomic_int_set(&sp->stop, 0);
    sp->thread = g_thread_new("hatch-spinner", spinner_thread_func, sp);
    return sp;
}

static void
spinner_stop(HatchSpinner *sp)
{
    if (sp == NULL)
        return;
    g_atomic_int_set(&sp->stop, 1);
    g_thread_join(sp->thread); /* waits for thread to erase its line */
    g_free(sp);
}

/* ── CLI option variables ─────────────────────────────────── */

static gchar   *hatch_config_path    = NULL;
static gboolean hatch_overwrite      = FALSE;
static gchar   *hatch_soul_path      = NULL;
static gchar   *hatch_identity_path  = NULL;
static gchar   *hatch_user_path      = NULL;
static gchar   *hatch_tools_path     = NULL;
static gchar   *hatch_heartbeat_path = NULL;

static GOptionEntry hatch_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &hatch_config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "overwrite-in-place", 0, 0, G_OPTION_ARG_NONE, &hatch_overwrite,
        "Allow modifying an existing workspace (requires two YES "
        "confirmations)", NULL
    },
    {
        "soul-md", 0, 0, G_OPTION_ARG_FILENAME, &hatch_soul_path,
        "Path to a pre-made SOUL.md to copy into the workspace", "FILE"
    },
    {
        "identity-md", 0, 0, G_OPTION_ARG_FILENAME, &hatch_identity_path,
        "Path to a pre-made IDENTITY.md to copy into the workspace", "FILE"
    },
    {
        "user-md", 0, 0, G_OPTION_ARG_FILENAME, &hatch_user_path,
        "Path to a pre-made USER.md to copy into the workspace", "FILE"
    },
    {
        "tools-md", 0, 0, G_OPTION_ARG_FILENAME, &hatch_tools_path,
        "Path to a pre-made TOOLS.md to copy into the workspace", "FILE"
    },
    {
        "heartbeat-md", 0, 0, G_OPTION_ARG_FILENAME, &hatch_heartbeat_path,
        "Path to a pre-made HEARTBEAT.md to copy into the workspace", "FILE"
    },
    { NULL }
};

/* ── Helpers ──────────────────────────────────────────────── */

/**
 * read_yes_confirmation:
 * @prompt: descriptive text printed before waiting for input
 *
 * Prints @prompt then reads one line from stdin.  Returns %TRUE only
 * if the trimmed input is exactly the string "YES" (case-sensitive).
 * EOF or any other input returns %FALSE.
 *
 * Returns: %TRUE if the user typed YES, %FALSE otherwise
 */
static gboolean
read_yes_confirmation(const gchar *prompt)
{
    gchar  buf[64];
    gchar *nl;

    g_print("\n%s\nType YES to confirm (anything else cancels): ", prompt);
    fflush(stdout);

    if (fgets(buf, (gint)sizeof(buf), stdin) == NULL)
        return FALSE;

    nl = strchr(buf, '\n');
    if (nl != NULL)
        *nl = '\0';

    return g_str_equal(buf, "YES");
}

/**
 * resolve_config_path:
 * @override: (nullable): explicit --config argument, or %NULL
 *
 * If @override is not %NULL, returns a duplicate of it.
 * Otherwise checks for the default ~/.libreclaw/config.yaml.
 *
 * Returns: (transfer full) (nullable): resolved path, or %NULL if
 *   no config was found
 */
static gchar *
resolve_config_path(const gchar *override)
{
    g_autofree gchar *default_path = NULL;

    if (override != NULL)
        return g_strdup(override);

    default_path = g_build_filename(
        g_get_home_dir(), ".libreclaw", "config.yaml", NULL
    );

    if (g_file_test(default_path, G_FILE_TEST_EXISTS))
        return g_steal_pointer(&default_path);

    return NULL;
}

/**
 * copy_file_to_workspace:
 * @src_path:  the user-supplied source file path
 * @dest_path: the destination inside the workspace directory
 *
 * Reads @src_path and writes its content to @dest_path.  If
 * @dest_path already exists, prompts once for a YES confirmation
 * before overwriting.  A "no" skips the file without error.
 * Read or write failures are reported to stderr.
 *
 * Returns: %TRUE on success or skip, %FALSE on I/O error
 */
static gboolean
copy_file_to_workspace(
    const gchar *src_path,
    const gchar *dest_path
){
    g_autofree gchar  *contents       = NULL;
    g_autoptr(GError)  error          = NULL;
    g_autofree gchar  *confirm_prompt = NULL;
    gsize              length         = 0;

    if (!g_file_get_contents(src_path, &contents, &length, &error)) {
        g_printerr("hatch: could not read '%s': %s\n",
                    src_path, error->message);
        return FALSE;
    }

    /* per-file overwrite confirmation when destination exists */
    if (g_file_test(dest_path, G_FILE_TEST_EXISTS)) {
        confirm_prompt = g_strdup_printf(
            "'%s' already exists and will be OVERWRITTEN with '%s'.",
            dest_path, src_path
        );
        if (!read_yes_confirmation(confirm_prompt)) {
            g_print("  Skipping %s\n", dest_path);
            return TRUE;
        }
    }

    if (!g_file_set_contents(dest_path, contents, (gssize)length, &error)) {
        g_printerr("hatch: could not write '%s': %s\n",
                    dest_path, error->message);
        return FALSE;
    }

    g_print("  Copied %s\n      -> %s\n", src_path, dest_path);
    return TRUE;
}

/* ── Prompt construction ──────────────────────────────────── */

/**
 * build_scaffolding_prompt:
 * @workspace:      the absolute path to the workspace directory
 * @need_soul:      %TRUE if SOUL.md was not pre-supplied
 * @need_identity:  %TRUE if IDENTITY.md was not pre-supplied
 * @need_tools:     %TRUE if TOOLS.md was not pre-supplied
 * @need_user:      %TRUE if USER.md was not pre-supplied
 * @need_heartbeat: %TRUE if HEARTBEAT.md was not pre-supplied
 *
 * Builds a rich markdown prompt explaining the purpose of each
 * LibreClaw identity file and asking the AI to guide the user
 * through creating any files that were not pre-supplied.
 *
 * Returns: (transfer full): the prompt string.  Free with g_free().
 */
static gchar *
build_scaffolding_prompt(
    const gchar *workspace,
    gboolean     need_soul,
    gboolean     need_identity,
    gboolean     need_tools,
    gboolean     need_user,
    gboolean     need_heartbeat
){
    GString *prompt;

    prompt = g_string_new(NULL);

    /* ---- Preamble ---- */
    g_string_append_printf(prompt,
        "You are helping set up a new LibreClaw agent workspace.\n"
        "\n"
        "Workspace path: %s\n"
        "\n"
        "LibreClaw is a C/GObject AI agent gateway that uses CLI-based AI\n"
        "providers (Claude Code, OpenCode, etc.) as its backend.  The agent workspace contains\n"
        "identity documents (markdown files) that are loaded at startup and\n"
        "concatenated into the system prompt that every AI session receives.\n"
        "These files define who the AI agent is, how it behaves, and what it\n"
        "knows about its operators and tools.\n"
        "\n"
        "Your task is to help the user write each file.  For each file:\n"
        "  1. Explain what it is for\n"
        "  2. Ask focused questions to gather the necessary information\n"
        "  3. Draft the content based on their answers\n"
        "  4. Let them revise and confirm\n"
        "  5. Write the approved content to disk using your file write tool\n"
        "\n"
        "Write files to the workspace directory shown above.\n"
        "Use the exact filenames listed below (e.g. SOUL.md, not soul.md).\n"
        "\n",
        workspace
    );

    /* ---- All files pre-supplied ---- */
    if (!need_soul && !need_identity && !need_tools &&
        !need_user && !need_heartbeat) {
        g_string_append(prompt,
            "All identity files were pre-supplied via command-line flags and\n"
            "have already been copied into the workspace.  Your job is to\n"
            "review them and answer any questions the user has about their\n"
            "agent configuration.\n"
            "\n"
            "Please introduce yourself and offer to review or explain any of\n"
            "the files that were just installed.\n"
        );
        return g_string_free(prompt, FALSE);
    }

    /* ---- Files that still need creation ---- */
    g_string_append(prompt,
        "The following files need to be created in this session:\n\n"
    );

    if (need_soul) {
        g_string_append(prompt,
            "---\n"
            "## SOUL.md\n"
            "\n"
            "The foundational personality and purpose document.  Think of\n"
            "this as the agent's core identity -- its values, personality,\n"
            "and reason for existing.\n"
            "\n"
            "This is the most important file.  It should answer:\n"
            "  - What is this agent's primary purpose?\n"
            "  - What is its personality?  (formal, casual, terse, verbose?)\n"
            "  - What are its core values and ethical constraints?\n"
            "  - What should it always do?  What should it never do?\n"
            "  - Any persistent behavioural traits (cite sources, ask before\n"
            "    acting, prefer certain output formats, etc.)\n"
            "\n"
            "Suggested structure:\n"
            "  # Soul\n"
            "  You are <name>, ...\n"
            "  Your personality is ...\n"
            "  You value ...\n"
            "  You always ...\n"
            "  You never ...\n"
            "\n"
        );
    }

    if (need_identity) {
        g_string_append(prompt,
            "---\n"
            "## IDENTITY.md\n"
            "\n"
            "Operational identity -- more concrete than SOUL.md.  Covers\n"
            "the agent's role in the world beyond just personality:\n"
            "  - The agent's canonical name and any aliases\n"
            "  - Which channels it operates on (Matrix rooms, local CLI, etc.)\n"
            "  - Who it is expected to talk to (colleagues, customers, public)\n"
            "  - Any role-specific context (e.g. embedded in a support team,\n"
            "    managing a server, monitoring a service)\n"
            "  - How it should introduce itself when greeted\n"
            "\n"
        );
    }

    if (need_user) {
        g_string_append(prompt,
            "---\n"
            "## USER.md\n"
            "\n"
            "Describes the human(s) who interact with this agent.  Helps the\n"
            "agent tailor its communication style and avoid unnecessary\n"
            "explanation.\n"
            "\n"
            "Should cover:\n"
            "  - Name and preferred name of the primary operator(s)\n"
            "  - Their technical background and domain expertise\n"
            "  - Communication preferences (terse vs. verbose, prefers\n"
            "    examples, bullet points vs. prose, etc.)\n"
            "  - Timezone or working hours if the agent should be time-aware\n"
            "  - Any personal context that makes the agent more useful\n"
            "    (e.g. 'Zach is a Principal Engineer who prefers CLI tools')\n"
            "\n"
        );
    }

    if (need_tools) {
        g_string_append(prompt,
            "---\n"
            "## TOOLS.md\n"
            "\n"
            "Documents the agent's tool and command capabilities.  Important\n"
            "when the agent runs with --dangerously-skip-permissions, which\n"
            "allows it to use file system and shell tools without interactive\n"
            "approval.\n"
            "\n"
            "Should cover:\n"
            "  - Shell commands the agent may run and why\n"
            "  - APIs or services it has access to (URLs, credential location)\n"
            "  - Files and directories it may read and/or write\n"
            "  - Files and directories it must NEVER modify\n"
            "  - Any rate limits or safety constraints on tool use\n"
            "\n"
            "If this agent is not given autonomous tool access, this file can\n"
            "be brief (just write: 'No autonomous tool access configured.')\n"
            "\n"
        );
    }

    if (need_heartbeat) {
        g_string_append(prompt,
            "---\n"
            "## HEARTBEAT.md\n"
            "\n"
            "Standing orders for the agent's periodic self-check.  If\n"
            "heartbeat is enabled in config.yaml, this file is read on a\n"
            "schedule (default every 30 minutes) and the agent acts on its\n"
            "instructions.\n"
            "\n"
            "Should contain:\n"
            "  - What to check and report on periodically\n"
            "  - Maintenance tasks to perform if certain conditions are met\n"
            "  - How to format the heartbeat response\n"
            "\n"
            "Example:\n"
            "  # Heartbeat\n"
            "  Review any pending tasks or messages since the last heartbeat.\n"
            "  If nothing requires attention, reply with only: HEARTBEAT_OK\n"
            "\n"
        );
    }

    /* ---- Closing instructions ---- */
    g_string_append(prompt,
        "---\n"
        "\n"
        "Let's begin.  Please introduce yourself briefly, then start with\n"
        "the first file listed above.  Ask the user focused questions to\n"
        "gather what you need, draft the content, let them revise, then\n"
        "write it to disk before moving on to the next file.  Confirm each\n"
        "write with the file path.\n"
    );

    return g_string_free(prompt, FALSE);
}

/* ── REPL ─────────────────────────────────────────────────── */

/**
 * run_hatch_repl:
 * @client:         a fully configured #AiCliClient
 * @workspace:      the workspace path (for the exit message)
 * @initial_prompt: the first message to send to the AI
 *
 * Sends @initial_prompt, prints the AI's response, then enters a
 * simple read-eval-print loop reading from stdin.  Each non-empty
 * line is sent to the AI as a follow-up message.
 *
 * The loop exits when the user types "exit" or "quit"
 * (case-insensitive) or presses Ctrl+D (EOF on stdin).
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 */
static gint
run_hatch_repl(
    AiCliClient *client,
    const gchar        *workspace,
    const gchar        *initial_prompt
){
    g_autoptr(AiMessage)  init_msg  = NULL;
    g_autoptr(AiResponse) init_resp = NULL;
    g_autoptr(GError)     init_err  = NULL;
    g_autofree gchar     *init_text = NULL;
    GList                *msg_list  = NULL;
    gchar                 buf[4096];
    gint                  ret       = EXIT_SUCCESS;
    HatchSpinner         *spinner   = NULL;

    /* ---- First turn: send the scaffolding prompt ---- */
    g_print("\n[hatch] Starting scaffolding session...\n\n");

    init_msg = ai_message_new_user(initial_prompt);
    msg_list = g_list_append(NULL, init_msg);

    spinner   = spinner_start("Thinking");
    init_resp = ai_cli_client_chat_sync(client, msg_list, NULL, &init_err);
    spinner_stop(spinner);
    spinner = NULL;

    g_list_free(msg_list);
    msg_list = NULL;

    if (init_resp == NULL) {
        g_printerr("[hatch] AI call failed: %s\n",
                    init_err != NULL ? init_err->message : "unknown error");
        return EXIT_FAILURE;
    }

    init_text = ai_response_get_text(init_resp);
    if (init_text != NULL)
        g_print("%s\n\n", init_text);

    /* ---- Subsequent turns: read from stdin ---- */
    g_print("[hatch] > ");
    fflush(stdout);

    while (fgets(buf, (gint)sizeof(buf), stdin) != NULL) {
        g_autoptr(AiMessage)  turn_msg  = NULL;
        g_autoptr(AiResponse) turn_resp = NULL;
        g_autoptr(GError)     turn_err  = NULL;
        g_autofree gchar     *turn_text = NULL;
        gchar                *nl;

        /* strip trailing newline */
        nl = strchr(buf, '\n');
        if (nl != NULL)
            *nl = '\0';

        /* exit commands */
        if (g_ascii_strcasecmp(buf, "exit") == 0 ||
            g_ascii_strcasecmp(buf, "quit") == 0) {
            break;
        }

        /* skip blank input */
        if (buf[0] == '\0') {
            g_print("[hatch] > ");
            fflush(stdout);
            continue;
        }

        turn_msg = ai_message_new_user(buf);
        msg_list = g_list_append(NULL, turn_msg);

        spinner   = spinner_start("Thinking");
        turn_resp = ai_cli_client_chat_sync(client, msg_list, NULL, &turn_err);
        spinner_stop(spinner);
        spinner = NULL;

        g_list_free(msg_list);
        msg_list = NULL;

        if (turn_resp == NULL) {
            g_printerr("[hatch] AI call failed: %s\n",
                        turn_err != NULL ? turn_err->message
                                         : "unknown error");
            ret = EXIT_FAILURE;
            break;
        }

        turn_text = ai_response_get_text(turn_resp);
        if (turn_text != NULL)
            g_print("%s\n\n", turn_text);

        g_print("[hatch] > ");
        fflush(stdout);
    }

    g_print("\n[hatch] Session complete.  Workspace: %s\n\n", workspace);
    return ret;
}

/* ── Entry point ──────────────────────────────────────────── */

gint
lc_hatch_run(
    gint    argc,
    gchar **argv
){
    g_autoptr(GOptionContext)      ctx              = NULL;
    g_autoptr(GError)              error            = NULL;
    g_autoptr(LcConfig)            config           = NULL;
    g_autoptr(AiCliClient)         client           = NULL;
    g_autofree gchar              *config_path      = NULL;
    g_autofree gchar              *soul_dest        = NULL;
    g_autofree gchar              *identity_dest    = NULL;
    g_autofree gchar              *tools_dest       = NULL;
    g_autofree gchar              *user_dest        = NULL;
    g_autofree gchar              *heartbeat_dest   = NULL;
    g_autofree gchar              *initial_prompt   = NULL;
    const gchar                   *workspace        = NULL;
    const gchar                   *model            = NULL;
    const gchar                   *provider_type    = NULL;
    gboolean                       need_soul        = TRUE;
    gboolean                       need_identity    = TRUE;
    gboolean                       need_tools       = TRUE;
    gboolean                       need_user        = TRUE;
    gboolean                       need_heartbeat   = TRUE;

    /* ---- 1. Parse hatch-specific options ---- */
    ctx = g_option_context_new("- scaffold a new LibreClaw agent workspace");
    g_option_context_add_main_entries(ctx, hatch_entries, NULL);
    g_option_context_set_summary(ctx,
        "hatch creates and populates a new agent workspace.\n"
        "\n"
        "It reads agent.workspace from config.yaml, creates the directory,\n"
        "copies any pre-made identity files you supply, then opens an\n"
        "interactive AI session to guide you through writing the rest."
    );
    g_option_context_set_description(ctx,
        "Examples:\n"
        "  libreclaw hatch\n"
        "  libreclaw hatch -c ~/.libreclaw/config.yaml\n"
        "  libreclaw hatch --soul-md ~/templates/my-soul.md\n"
        "  libreclaw hatch --overwrite-in-place\n"
        "\n"
        "Identity files written to agent.workspace:\n"
        "  SOUL.md       -- core personality and purpose\n"
        "  IDENTITY.md   -- operational role and channels\n"
        "  USER.md       -- operator profile\n"
        "  TOOLS.md      -- tool and command capabilities\n"
        "  HEARTBEAT.md  -- periodic check instructions\n"
        "\n"
        "License: AGPL-3.0-or-later\n"
    );

    if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
        g_printerr("hatch: %s\n", error->message);
        return EXIT_FAILURE;
    }

    /* ---- 2. Resolve and load config ---- */
    config_path = resolve_config_path(hatch_config_path);
    if (config_path == NULL) {
        g_autofree gchar *dflt = g_build_filename(
            g_get_home_dir(), ".libreclaw", "config.yaml", NULL
        );
        g_printerr("hatch: no config file found.\n");
        g_printerr("  Use:    libreclaw hatch -c <config.yaml>\n");
        g_printerr("  Or create: %s\n", dflt);
        g_printerr("  (Run 'libreclaw --generate-config' to generate one)\n");
        return EXIT_FAILURE;
    }

    config = lc_config_new();
    if (!lc_config_load_from_path(config, config_path, &error)) {
        g_printerr("hatch: failed to load config '%s': %s\n",
                    config_path, error->message);
        return EXIT_FAILURE;
    }

    /* ---- 3. Get workspace path ---- */
    workspace = lc_config_get_agent_workspace(config);
    if (workspace == NULL || workspace[0] == '\0') {
        g_printerr("hatch: 'agent.workspace' is not set in %s\n",
                    config_path);
        g_printerr("  Add:\n");
        g_printerr("    agent:\n");
        g_printerr("      workspace: \"~/Documents/my-agent\"\n");
        return EXIT_FAILURE;
    }

    /* ---- 4. Safety checks ---- */
    if (g_file_test(workspace, G_FILE_TEST_IS_DIR)) {
        if (!hatch_overwrite) {
            g_printerr(
                "hatch: workspace already exists: %s\n"
                "\n"
                "  Use --overwrite-in-place to modify an existing workspace.\n"
                "  WARNING: this may overwrite existing identity files.\n",
                workspace
            );
            return EXIT_FAILURE;
        }

        /* First YES confirmation */
        {
            g_autofree gchar *msg = g_strdup_printf(
                "WARNING: This will modify the existing workspace at:\n"
                "  %s\n"
                "Existing identity files may be OVERWRITTEN.",
                workspace
            );
            if (!read_yes_confirmation(msg)) {
                g_print("hatch: aborted.\n");
                return EXIT_FAILURE;
            }
        }

        /* Second YES confirmation */
        if (!read_yes_confirmation(
                "This action is irreversible.  Confirm a second time.")) {
            g_print("hatch: aborted.\n");
            return EXIT_FAILURE;
        }

        g_print("\nhatch: proceeding with workspace modification.\n");
    }

    /* ---- 5. Create workspace directory ---- */
    if (g_mkdir_with_parents(workspace, 0755) != 0) {
        g_printerr("hatch: failed to create workspace directory: %s\n",
                    workspace);
        return EXIT_FAILURE;
    }

    g_print("hatch: workspace ready: %s\n\n", workspace);

    /* ---- 6. Copy user-supplied identity files ---- */
    soul_dest      = g_build_filename(workspace, "SOUL.md", NULL);
    identity_dest  = g_build_filename(workspace, "IDENTITY.md", NULL);
    user_dest      = g_build_filename(workspace, "USER.md", NULL);
    tools_dest     = g_build_filename(workspace, "TOOLS.md", NULL);
    heartbeat_dest = g_build_filename(workspace, "HEARTBEAT.md", NULL);

    if (hatch_soul_path != NULL) {
        if (!copy_file_to_workspace(hatch_soul_path, soul_dest))
            return EXIT_FAILURE;
        need_soul = FALSE;
    }

    if (hatch_identity_path != NULL) {
        if (!copy_file_to_workspace(hatch_identity_path, identity_dest))
            return EXIT_FAILURE;
        need_identity = FALSE;
    }

    if (hatch_user_path != NULL) {
        if (!copy_file_to_workspace(hatch_user_path, user_dest))
            return EXIT_FAILURE;
        need_user = FALSE;
    }

    if (hatch_tools_path != NULL) {
        if (!copy_file_to_workspace(hatch_tools_path, tools_dest))
            return EXIT_FAILURE;
        need_tools = FALSE;
    }

    if (hatch_heartbeat_path != NULL) {
        if (!copy_file_to_workspace(hatch_heartbeat_path, heartbeat_dest))
            return EXIT_FAILURE;
        need_heartbeat = FALSE;
    }

    /*
     * ---- 7. chdir to workspace ----
     *
     * The AI CLI client spawns a subprocess which inherits the
     * process CWD.  By changing CWD to the workspace before
     * starting the REPL, the AI runs with the workspace as its
     * working directory, giving it direct access to read and
     * write identity files.  This is safe here because hatch is
     * single-threaded with no GMainLoop.
     */
    if (chdir(workspace) != 0) {
        g_printerr("hatch: failed to chdir to workspace: %s\n",
                    workspace);
        return EXIT_FAILURE;
    }

    /* ---- 8. Build scaffolding prompt ---- */
    initial_prompt = build_scaffolding_prompt(
        workspace,
        need_soul, need_identity, need_tools, need_user, need_heartbeat
    );

    /* ---- 9. Create and configure AI client ---- */
    model         = lc_config_get_ai_model(config);
    provider_type = lc_config_get_ai_provider(config);

    if (provider_type != NULL && g_strcmp0(provider_type, "opencode") == 0) {
        AiOpenCodeClient *oc = ai_opencode_client_new();
        ai_cli_client_set_model(AI_CLI_CLIENT(oc), model);
        ai_cli_client_set_session_persistence(AI_CLI_CLIENT(oc), TRUE);
        ai_opencode_client_set_skip_permissions(oc, TRUE);
        client = AI_CLI_CLIENT(oc);
    } else {
        AiClaudeCodeClient *cc = ai_claude_code_client_new();
        if (model == NULL)
            model = AI_CLAUDE_CODE_DEFAULT_MODEL;
        ai_cli_client_set_model(AI_CLI_CLIENT(cc), model);
        ai_cli_client_set_session_persistence(AI_CLI_CLIENT(cc), TRUE);
        ai_claude_code_client_set_skip_permissions(cc, TRUE);
        client = AI_CLI_CLIENT(cc);
    }

    /* ---- 10. Run the interactive REPL ---- */
    return run_hatch_repl(client, workspace, initial_prompt);
}
