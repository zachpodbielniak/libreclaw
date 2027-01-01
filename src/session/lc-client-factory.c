/*
 * lc-client-factory.c - AiCliClient construction from a cli_type
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "ai-glib.h"

#include <stdlib.h>

AiCliClient *
lc_client_factory_new(
    const gchar *cli_type,
    const gchar *model,
    const gchar *system_prompt,
    const gchar *workspace,
    gboolean     session_persistence
){
    AiCliClient *client;

    if (g_strcmp0(cli_type, "opencode") == 0) {
        AiOpenCodeClient *oc = ai_opencode_client_new();

        ai_opencode_client_set_skip_permissions(oc, TRUE);
        client = AI_CLI_CLIENT(oc);
    } else if (g_strcmp0(cli_type, "grok-build") == 0) {
        /*
         * grok-build wraps xAI's `grok` CLI in its headless mode.
         *
         * skip_permissions is set for the same reason it is on every
         * other backend here -- a detached agent has nobody to answer
         * an approval prompt -- but it costs more on this one: grok's
         * bypassPermissions ALSO lifts the sandbox, so the working
         * directory set below is the only boundary left.  That is the
         * boundary that actually matters for the others too (every
         * writable mode can write anywhere the process can reach), so
         * this is a difference in what the sandbox would have added,
         * not in what the permission mode was protecting.  A config
         * that wants the sandbox back should set `sandbox:` on a
         * profile in ~/.grok/sandbox.toml and drive the client
         * directly.
         */
        AiGrokBuildClient *gb = ai_grok_build_client_new();

        ai_grok_build_client_set_skip_permissions(gb, TRUE);
        client = AI_CLI_CLIENT(gb);
    } else if (g_strcmp0(cli_type, "antigravity") == 0) {
        /*
         * antigravity wraps Google's `agy` CLI in its print mode.
         *
         * skip_permissions for the same reason as every other backend
         * here: a detached agent has nobody to answer an approval
         * prompt.  ai-glib's client also defaults
         * --disable-slash-commands on, which matters more for an agent
         * than for a person -- a delivered message whose first line
         * happens to begin with "/" is text, not a command, and an
         * operator asking about "/etc/fstab" must not have it expanded.
         */
        AiAntigravityClient *ag = ai_antigravity_client_new();

        ai_antigravity_client_set_skip_permissions(ag, TRUE);
        client = AI_CLI_CLIENT(ag);
    } else if (g_strcmp0(cli_type, "cursor") == 0) {
        /*
         * cursor wraps Cursor's `cursor-agent` CLI in its print mode.
         *
         * skip_permissions maps to --force there rather than --yolo,
         * and the API key travels in the child's environment rather
         * than in argv, so it does not appear in `ps`.
         */
        AiCursorClient *cu = ai_cursor_client_new();

        ai_cursor_client_set_skip_permissions(cu, TRUE);
        client = AI_CLI_CLIENT(cu);
    } else if (g_strcmp0(cli_type, "codex-cli") == 0) {
        /*
         * codex-cli wraps OpenAI's `codex exec`.
         *
         * The one backend here that does NOT get skip_permissions, and
         * the reason is worth stating because the pattern above is
         * otherwise unbroken.  Every other client sets it to answer a
         * question nobody is there to answer -- but ai-glib's codex
         * client always passes `--ask-for-approval never`, so there is
         * no prompt to skip in the first place.  What skip_permissions
         * buys on this backend is only
         * `--dangerously-bypass-approvals-and-sandbox`, which removes
         * the sandbox outright.
         *
         * So the sandbox is set instead.  codex defaults to read-only,
         * which is an agent that cannot write its own workspace;
         * `workspace-write` is the boundary the other backends already
         * effectively run inside, and this is the one client that can
         * still enforce it.  The two settings conflict on purpose --
         * ai-glib refuses to build an argv that names both, before
         * spawning anything -- so this must be one or the other.
         */
        AiCodexCliClient *cx = ai_codex_cli_client_new();

        ai_codex_cli_client_set_sandbox(cx, "workspace-write");
        client = AI_CLI_CLIENT(cx);
    } else if (g_strcmp0(cli_type, "acp") == 0) {
        /*
         * A generic Agent Client Protocol agent (ai-glib v0.12.0): any
         * program that speaks ACP over stdio.  Which program is the
         * configured `command` (ai.command or ai.providers[].command),
         * applied by the session -- or $AI_ACP_COMMAND, ai-glib's own
         * fallback, for a caller that sets none.
         *
         * skip_permissions for the same reason as every other backend:
         * a detached agent has nobody to answer a permission request,
         * so ai-glib answers each by its kind (allow) instead of
         * rejecting it.
         */
        AiAcpClient *acp = ai_acp_client_new();

        ai_acp_client_set_skip_permissions(acp, TRUE);
        client = AI_CLI_CLIENT(acp);
    } else if (g_strcmp0(cli_type, "claude-tmux") == 0) {
        /*
         * claude-tmux drives the claude CLI inside an ephemeral tmux
         * session in interactive TUI mode.  Same underlying binary as
         * claude-code, but it does NOT consume the Agent SDK credit
         * pool -- usage counts against the normal subscription.
         */
        AiClaudeTmuxClient *tc = ai_claude_tmux_client_new();

        ai_claude_tmux_client_set_skip_permissions(tc, TRUE);
        client = AI_CLI_CLIENT(tc);
    } else if (cli_type != NULL && g_strcmp0(cli_type, "claude-code") != 0) {
        /*
         * Not a backend.  Building claude-code for it instead -- what
         * this did -- ran an unknown provider on a backend nobody chose.
         */
        g_warning("client factory: '%s' is not a backend libreclaw can "
                  "run (valid: %s)", cli_type, lc_provider_type_valid_list());
        return NULL;
    } else {
        AiClaudeCodeClient *cc = ai_claude_code_client_new();

        ai_claude_code_client_set_skip_permissions(cc, TRUE);
        client = AI_CLI_CLIENT(cc);
    }

    /* Long-running agents must not inherit ai-glib's 30-minute cap.
     * Config tuning can opt back into a deadline for either run path. */
    ai_cli_client_set_process_timeout_ms(client, 0);

    if (model != NULL)
        ai_cli_client_set_model(client, model);

    if (system_prompt != NULL)
        ai_cli_client_set_system_prompt(client, system_prompt);

    ai_cli_client_set_session_persistence(client, session_persistence);

    if (workspace != NULL)
        ai_cli_client_set_working_directory(client, workspace);

    return client;
}

/*
 * Whether @client is the kind @cli_type names.
 *
 * Beside the constructor on purpose.  LcSession asks this to decide
 * whether it can keep the client it already has, and it used to ask with
 * its own if/else -- one that ended in `else return AI_IS_OPENCODE`, so
 * a grok-build session compared its grok client against opencode, never
 * matched, and rebuilt the client on every single message.  Two more
 * backends would have fallen into the same else.
 *
 * A list of types kept anywhere but next to the thing that builds them
 * drifts the moment a backend is added, and the drift is invisible:
 * rebuilding a client that did not need rebuilding costs a process spawn
 * per message and nothing reports it.
 *
 * Returns: %TRUE if @client is the type @cli_type would construct
 */
gboolean
lc_client_factory_matches_type(AiCliClient *client, const gchar *cli_type)
{
    if (client == NULL)
        return FALSE;

    if (g_strcmp0(cli_type, "opencode") == 0)
        return AI_IS_OPENCODE_CLIENT(client);

    if (g_strcmp0(cli_type, "grok-build") == 0)
        return AI_IS_GROK_BUILD_CLIENT(client);

    if (g_strcmp0(cli_type, "antigravity") == 0)
        return AI_IS_ANTIGRAVITY_CLIENT(client);

    if (g_strcmp0(cli_type, "cursor") == 0)
        return AI_IS_CURSOR_CLIENT(client);

    if (g_strcmp0(cli_type, "codex-cli") == 0)
        return AI_IS_CODEX_CLI_CLIENT(client);

    if (g_strcmp0(cli_type, "claude-tmux") == 0)
        return AI_IS_CLAUDE_TMUX_CLIENT(client);

    if (g_strcmp0(cli_type, "acp") == 0)
        return AI_IS_ACP_CLIENT(client);

    /*
     * NULL constructs a claude-code client, so that is what it matches;
     * an unknown name constructs nothing and matches nothing.
     */
    if (cli_type != NULL && g_strcmp0(cli_type, "claude-code") != 0)
        return FALSE;

    return AI_IS_CLAUDE_CODE_CLIENT(client);
}

static const gchar *const lc_backend_types[] = {
    "opencode", "grok-build", "antigravity", "cursor", "codex-cli",
    "acp", "claude-tmux", "claude-code", NULL
};

const gchar *const *
lc_client_factory_backend_types(void)
{
    return lc_backend_types;
}

gboolean
lc_client_factory_is_backend(const gchar *cli_type)
{
    return cli_type == NULL ||
           g_strv_contains(lc_backend_types, cli_type);
}

/*
 * The name @client would have been built from.
 *
 * Every specific name is tried before "claude-code", because
 * lc_client_factory_matches_type() answers "claude-code" for NULL and
 * for any name it does not know.  The clients are sibling final types,
 * so no client matches two names.
 */
const gchar *
lc_client_factory_type_name(AiCliClient *client)
{
    static const gchar * const names[] = {
        "opencode",
        "grok-build",
        "antigravity",
        "cursor",
        "codex-cli",
        "acp",
        "claude-tmux",
        "claude-code",
    };
    guint i;

    if (client == NULL)
        return NULL;

    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        if (lc_client_factory_matches_type(client, names[i]))
            return names[i];
    }

    return NULL;
}

/* The variables lc_client_factory_set_environment() gave a client. */
#define GIVEN_KEY "lc-client-factory-environment"

/* Whether @name stands for the account directory of @client's CLI. */
static gboolean
is_account_variable(AiCliClient *client, const gchar *name)
{
    const gchar *const *vars =
        AI_CLI_CLIENT_GET_CLASS(client)->config_dir_env;
    gsize length = strlen(name);
    guint i;

    /* "NAME", or "NAME=a directory below it". */
    for (i = 0; vars != NULL && vars[i] != NULL; i++)
        if (strncmp(vars[i], name, length) == 0 &&
            (vars[i][length] == '\0' || vars[i][length] == '='))
            return TRUE;
    return FALSE;
}

/*
 * Not ai_cli_client_set_environment(): that replaces the whole table, and
 * with it the account directory's variables and the running turn's.
 */
void
lc_client_factory_set_environment(
    AiCliClient *client,
    GHashTable  *environment
){
    GHashTable *before;
    GHashTable *given;
    GHashTableIter iter;
    gpointer name;
    gpointer value;

    g_return_if_fail(client == NULL || AI_IS_CLI_CLIENT(client));

    if (client == NULL)
        return;

    before = g_object_get_data(G_OBJECT(client), GIVEN_KEY);
    if (before == NULL &&
        (environment == NULL || g_hash_table_size(environment) == 0))
        return;

    given = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (environment != NULL) {
        g_hash_table_iter_init(&iter, environment);
        while (g_hash_table_iter_next(&iter, &name, &value)) {
            if (is_account_variable(client, name)) {
                if (before == NULL)
                    g_message("ai.environment: %s is not used for %s: "
                              "config_dir of its ai.providers entry sets it",
                              (const gchar *)name,
                              lc_client_factory_type_name(client));
                continue;
            }
            ai_cli_client_set_env(client, name, value);
            g_hash_table_add(given, g_strdup(name));
        }
    }

    if (before != NULL) {
        g_hash_table_iter_init(&iter, before);
        while (g_hash_table_iter_next(&iter, &name, NULL))
            if (!g_hash_table_contains(given, name))
                ai_cli_client_unset_env(client, name);
    }

    g_object_set_data_full(G_OBJECT(client), GIVEN_KEY, given,
                           (GDestroyNotify)g_hash_table_unref);
}

/*
 * Apply every ai.tmux.* / ai.process_timeout_ms knob to @client.
 *
 * Separate from lc_client_factory_new() because a session's client is
 * built by LcSession, which deliberately knows nothing about LcConfig,
 * and is then tuned by LcApp afterwards.  Shared rather than left in
 * LcApp because a prompt subagent job builds its client in a different
 * process entirely and has to arrive at the same settings.
 *
 * Leaving this behind in LcApp is exactly the bug 0.25.9 fixed for
 * provider resolution and client construction and then reintroduced
 * one layer up: prompt jobs silently ran on ai-glib's defaults, so a
 * configured `max_prompt_send_attempts: 12` retried five times, an
 * explicit `prompt_send_exponential_backoff: false` backed off
 * exponentially anyway, and the job's tmux session landed on ai-glib's
 * own socket instead of ours -- invisible to `tmux -L <ai.tmux.socket>`
 * and to the orphan reaper that watches it.
 *
 * A %NULL @client or @config is a no-op, so callers need no guard.
 */
void
lc_client_factory_apply_config(AiCliClient *client,
                               LcConfig    *config)
{
    if (client == NULL || config == NULL)
        return;

    lc_client_factory_set_environment(client,
                                      lc_config_get_ai_environment(config));

    if (AI_IS_CLAUDE_TMUX_CLIENT(client))
    {
        AiClaudeTmuxClient *tc = AI_CLAUDE_TMUX_CLIENT(client);
        g_autofree gchar *tmux_socket = NULL;
        gint resend_ms;
        gint max_attempts;
        gint backoff_tri;
        gint cmd_timeout_ms;

        ai_claude_tmux_client_set_debug_preserve_tmux(
            tc, lc_config_get_ai_debug_preserve_tmux(config));

        /*
         * ai.tmux.socket: run our sessions on our OWN tmux server.
         * Unlike the knobs below this is pushed unconditionally —
         * the accessor always returns a real socket name, and
         * inheriting ai-glib's default here would just mean our
         * sessions show up under a different name, not that they
         * share the user's server.  What must never happen is
         * landing on tmux's "default" socket, where killing our
         * session can take the user's own sessions with it.
         */
        tmux_socket = lc_config_get_ai_tmux_socket(config);
        ai_claude_tmux_client_set_socket_name(tc, tmux_socket);

        /*
         * ai.tmux.{prompt_resend_interval_ms,max_prompt_send_attempts,
         *          prompt_send_exponential_backoff}:
         * only push to the client when the user actually set them
         * — otherwise leave the ai-glib defaults untouched.  Each
         * accessor returns -1 when the YAML key is absent or
         * unparseable; positive ints / 0|1 mean "explicitly set".
         * Together these widen the submit-retry budget for resumed
         * sessions whose JSONL transcript has grown large enough
         * that claude can't render the resume picker and reload
         * context inside the default 2 s × 5 window.
         */
        resend_ms = lc_config_get_ai_tmux_prompt_resend_interval_ms(
            config);
        if (resend_ms > 0)
            ai_claude_tmux_client_set_prompt_resend_interval_ms(
                tc, resend_ms);

        max_attempts = lc_config_get_ai_tmux_max_prompt_send_attempts(
            config);
        if (max_attempts > 0)
            ai_claude_tmux_client_set_max_prompt_send_attempts(
                tc, max_attempts);

        backoff_tri = lc_config_get_ai_tmux_prompt_send_exponential_backoff(
            config);
        if (backoff_tri >= 0)
            ai_claude_tmux_client_set_prompt_send_exponential_backoff(
                tc, backoff_tri != 0);

        /*
         * ai.tmux.command_timeout_ms: deadline on each tmux
         * plumbing command (0 disables).  Absent key keeps the
         * ai-glib default (30 s).
         */
        cmd_timeout_ms = lc_config_get_ai_tmux_command_timeout_ms(
            config);
        if (cmd_timeout_ms >= 0)
            ai_claude_tmux_client_set_command_timeout_ms(
                tc, cmd_timeout_ms);
    }

    /*
     * ai.claude.refused_drafts (VENTURE #930).  Always applied, so taking
     * the key out puts a reused client back on keep.  claude-tmux has no
     * such property: its turn is over at the first stop, refused or not,
     * so "drop" cannot be honoured there and is said rather than ignored.
     */
    {
        gboolean drop = g_strcmp0(
            lc_config_get_ai_claude_refused_drafts(config), "drop") == 0;

        if (AI_IS_CLAUDE_CODE_CLIENT(client))
            g_object_set(client, "drop-refused-drafts", drop, NULL);
        else if (drop && AI_IS_CLAUDE_TMUX_CLIENT(client))
            g_message("ai.claude.refused_drafts is \"drop\", and "
                      "claude-code-tmux cannot honour it: it answers with "
                      "the first draft, even one a Stop hook refused");
    }

    /*
     * ai.codex.transport (Since 0.30.0): exec unless app-server is asked
     * for.  Always applied, so taking the key out puts a reused client
     * back on exec.  Only app-server can steer.
     */
    if (AI_IS_CODEX_CLI_CLIENT(client))
        ai_codex_cli_client_set_transport(
            AI_CODEX_CLI_CLIENT(client),
            g_strcmp0(lc_config_get_ai_codex_transport(config),
                      "app-server") == 0
                ? AI_CODEX_CLI_TRANSPORT_APP_SERVER
                : AI_CODEX_CLI_TRANSPORT_EXEC);

    /*
     * codex exec reports a thread's running total, not the turn's, so the
     * first turn after a restart counts against no budget unless the last
     * total was kept.  Beside the sessions whose threads they are, and for
     * as long: with persistence off a restart resumes no thread either.
     * Not with ai.confine_tools: ai-glib would open it by name in a
     * directory the agent writes, and codex refuses to run confined.
     */
    if (AI_IS_CODEX_CLI_CLIENT(client)) {
        const gchar *dir = lc_config_get_session_persist_dir(config);
        g_autofree gchar *path = NULL;

        if (dir != NULL && !lc_config_get_ai_confine_tools(config))
            path = g_build_filename(dir, "codex-usage.json", NULL);
        g_object_set(client, "usage-file", path, NULL);
    }

    /*
     * ai.mcp_config (Since 0.48.0, VENTURE #1030): the one file the CLI
     * may take MCP servers from.  Always applied, so taking the key out
     * gives a reused client its own sources back.
     */
    {
        const gchar *path = lc_config_get_mcp_config(config);

        if (path != NULL &&
            g_strcmp0(path, ai_cli_client_get_exclusive_mcp_config(client)) != 0)
        {
            g_info("ai.mcp_config: %s", path);
            if (!g_path_is_absolute(path))
                g_warning("ai.mcp_config: '%s' is not an absolute path. "
                          "Every turn will be refused.", path);
            else if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
                g_warning("ai.mcp_config: %s is not there, so the agent has "
                          "none of the MCP servers it should name.", path);
        }
        ai_cli_client_set_exclusive_mcp_config(client, path);
    }

    /*
     * ai.confine_tools (Since 0.40.0, VENTURE #431): the CLI's own host
     * tools taken away, so the agent works through tools its host runs
     * in the agent's computer.  Always applied, so taking the key out
     * gives a reused client its tools back.  Nothing here forces a
     * permission bypass that would undo it: claude, grok and opencode
     * keep theirs because their deny rules hold under it, and codex --
     * the one backend whose bypass flag lifts its sandbox -- is never
     * given that flag (see lc_client_factory_new()) and cannot confine
     * anyway.  A backend that cannot is refused by ai-glib at every
     * launch; saying so here as well names the agent's config as the
     * cause before the first turn fails.
     */
    {
        gboolean confine = lc_config_get_ai_confine_tools(config);

        ai_cli_client_set_confine_tools(client, confine);
        if (confine && !ai_cli_client_can_confine_tools(client))
            g_warning("ai.confine_tools is set, and %s cannot confine its "
                      "tools: %s. Every turn on it will be refused.",
                      lc_client_factory_type_name(client) != NULL
                          ? lc_client_factory_type_name(client)
                          : G_OBJECT_TYPE_NAME(client),
                      ai_cli_client_get_confine_tools_refusal(client));
    }

    /*
     * This covers synchronous and streaming subprocesses. Always apply
     * the resolved default too: removing an explicit limit must clear
     * it on a reused client. The tmux client has its own inactivity and
     * command bounds and does not consult this subprocess deadline.
     */
    {
        gint process_timeout_ms;

        process_timeout_ms = lc_config_get_ai_process_timeout_ms(
            config);
        if (client != NULL && process_timeout_ms >= 0)
            ai_cli_client_set_process_timeout_ms(client,
                                                 process_timeout_ms);
    }

    /*
     * The background-work wait (VENTURE #58), on the same rule: absent
     * resolves to ai-glib's default rather than leaving whatever a
     * reused client last had.
     */
    {
        gint background_wait_ms;

        background_wait_ms = lc_config_get_ai_background_wait_ms(config);
        ai_cli_client_set_background_wait_ms(
            client, background_wait_ms >= 0
                ? background_wait_ms
                : AI_CLI_CLIENT_DEFAULT_BACKGROUND_WAIT_MS);
    }
}

/* @path with every link of what there is of it resolved. */
static gchar *
factory_resolve_path(const gchar *path)
{
    g_autofree gchar *head = g_canonicalize_filename(path, "/");
    g_autofree gchar *rest = g_strdup("");

    while (TRUE) {
        gchar *real = realpath(head, NULL);
        g_autofree gchar *up = NULL;
        g_autofree gchar *name = NULL;
        gchar *longer;

        if (real != NULL) {
            gchar *whole = g_canonicalize_filename(
                *rest != '\0' ? rest : ".", real);

            free(real);
            return whole;
        }
        if (g_str_equal(head, "/"))
            return g_canonicalize_filename(path, "/");

        up = g_path_get_dirname(head);
        name = g_path_get_basename(head);
        longer = *rest != '\0' ? g_build_filename(name, rest, NULL)
                               : g_strdup(name);
        g_free(rest);
        rest = longer;
        g_free(head);
        head = g_steal_pointer(&up);
    }
}

static gboolean
factory_path_is_below(const gchar *path, const gchar *root)
{
    gsize n;

    if (path == NULL || root == NULL)
        return FALSE;

    n = strlen(root);
    return strncmp(path, root, n) == 0 &&
           (path[n] == '\0' || path[n] == '/' || g_str_equal(root, "/"));
}

/* As it is written, or once its links are followed. */
static gboolean
factory_path_is_in_workspace(const gchar *path, const gchar *workspace)
{
    g_autofree gchar *spelled = NULL;
    g_autofree gchar *root = NULL;
    g_autofree gchar *real = NULL;
    g_autofree gchar *real_root = NULL;

    if (workspace == NULL)
        return FALSE;

    spelled = g_canonicalize_filename(path, "/");
    root = g_canonicalize_filename(workspace, NULL);
    real = factory_resolve_path(path);
    real_root = factory_resolve_path(root);
    return factory_path_is_below(spelled, root) ||
           factory_path_is_below(real, real_root);
}

gboolean
lc_client_factory_check_config_dir(
    const gchar *dir,
    const gchar *cli_type,
    const gchar *workspace,
    gboolean     confined,
    GError     **error
){
    const gchar *type = cli_type != NULL ? cli_type : "(none)";

    if (dir == NULL)
        return TRUE;

    if (!g_path_is_absolute(dir)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "config_dir '%s' is not an absolute path, so the %s CLI "
                    "would look for it in the workspace. Write the whole path "
                    "(or ~/...) in ai.config_dir, ai.providers or "
                    "ai.fallbacks", dir, type);
        return FALSE;
    }
    if (confined && factory_path_is_in_workspace(dir, workspace)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "config_dir '%s' is in the workspace, where a confined "
                    "agent can change what the %s CLI runs. Move the login "
                    "directory out of %s and change config_dir, or turn "
                    "ai.confine_tools off", dir, type, workspace);
        return FALSE;
    }
    return TRUE;
}

void
lc_client_factory_account_for(
    LcConfig     *config,
    const gchar  *cli_type,
    const gchar **config_dir,
    const gchar **command
){
    GPtrArray *providers;
    guint i;
    const gchar *dir = NULL;

    if (config_dir != NULL)
        *config_dir = NULL;
    if (command != NULL)
        *command = NULL;
    if (config == NULL || cli_type == NULL)
        return;

    /*
     * The command is already the first one of this type.  The directory
     * follows that rule here: a later entry does not replace it.
     */
    if (command != NULL)
        *command = lc_config_get_ai_command_for(config, cli_type);

    providers = lc_config_get_ai_providers(config);
    for (i = 0; providers != NULL && i < providers->len; i++) {
        LcProviderConfig *pc = g_ptr_array_index(providers, i);
        const gchar *type = lc_provider_type_normalize(
            lc_provider_config_get_provider_type(pc),
            lc_provider_config_get_name(pc));
        const gchar *one;

        if (g_strcmp0(type, cli_type) != 0)
            continue;
        one = lc_provider_config_get_config_dir(pc);
        if (one == NULL)
            continue;
        dir = one;
        break;
    }
    if (config_dir != NULL)
        *config_dir = dir;
}

gboolean
lc_client_factory_apply_accounts(
    AiCliClient *client,
    LcConfig    *config,
    const gchar *workspace,
    GError     **error
){
    const gchar *type;
    const gchar *dir = NULL;
    const gchar *command = NULL;
    const gchar *settings;

    if (client == NULL || config == NULL)
        return TRUE;

    type = lc_client_factory_type_name(client);
    lc_client_factory_account_for(config, type, &dir, &command);
    settings = lc_config_get_ai_claude_settings(config);

    /*
     * claude-code passes the file as --settings.  claude-tmux merges it
     * into the --settings it already writes.  Every other CLI has no
     * such file; leaving it off there is what a session does.
     */
    if (AI_IS_CLAUDE_CODE_CLIENT(client) ||
        AI_IS_CLAUDE_TMUX_CLIENT(client))
        g_object_set(client, "settings", settings, NULL);

    if (AI_IS_ACP_CLIENT(client))
        ai_acp_client_set_command(AI_ACP_CLIENT(client), command);

    if (!lc_client_factory_check_config_dir(
            dir, type, workspace,
            lc_config_get_ai_confine_tools(config), error))
        return FALSE;

    /*
     * NULL is the default account.  A directory the CLI cannot take
     * (cursor, antigravity) fails here, and the caller must not run it.
     */
    return ai_cli_client_set_config_dir(client, dir, error);
}
