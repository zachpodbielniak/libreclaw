/*
 * lc-subagent-run.c - subagent-run subcommand: the prompt-job worker
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Prompt subagent jobs used to be a `claude -p ...` string built by
 * lc-subagent.c.  That made them the one execution path in libreclaw
 * that did not go through ai.providers: no alias resolution, no tmux or
 * opencode backend, and no token accounting, because a bare CLI
 * invocation reports nothing back.
 *
 * This worker closes all of that by being an ordinary ai-glib caller.
 * It stays a separate *process* on purpose -- the job registry is
 * fork/exec plus a file sentinel so jobs survive a daemon restart, and
 * an in-process client would give that up.
 */

#include "libreclaw.h"
#include "lc-subagent-run.h"

#include "ai-glib.h"

#include <json-glib/json-glib.h>
#include <stdlib.h>

static gchar   *opt_provider   = NULL;
static gchar   *opt_prompt     = NULL;
static gchar   *opt_usage_file = NULL;
static gchar   *opt_config     = NULL;
static gboolean opt_ephemeral  = FALSE;

static GOptionEntry entries[] = {
    {
        "provider", 0, 0, G_OPTION_ARG_STRING, &opt_provider,
        "ai.providers alias or a literal model id", "NAME"
    },
    {
        "prompt", 0, 0, G_OPTION_ARG_STRING, &opt_prompt,
        "What the agent should do", "TEXT"
    },
    {
        "usage-file", 0, 0, G_OPTION_ARG_FILENAME, &opt_usage_file,
        "Write token usage here as JSON", "FILE"
    },
    {
        "config", 0, 0, G_OPTION_ARG_FILENAME, &opt_config,
        "Path to config.yaml", "FILE"
    },
    {
        "ephemeral", 0, 0, G_OPTION_ARG_NONE, &opt_ephemeral,
        "Run with no workspace and no agent identity", NULL
    },
    { NULL, 0, 0, 0, NULL, NULL, NULL }
};

/*
 * The agent's system prompt, assembled exactly as LcApp assembles it, so
 * a subagent sees the same identity the main agent does.
 *
 * Ephemeral jobs get none of it -- that is what --ephemeral means, and
 * it is the whole reason the flag exists.
 */
static gchar *
build_system_prompt(LcConfig *config)
{
    g_autoptr(LcAgentContext) ctx = NULL;
    g_autoptr(GError) error = NULL;
    const gchar  *agent_name;
    const gchar  *workspace;
    gchar       **identity_files;
    const gchar  *prompt;

    agent_name     = lc_config_get_agent_name(config);
    workspace      = lc_config_get_agent_workspace(config);
    identity_files = lc_config_get_identity_files(config);

    if (agent_name == NULL || workspace == NULL)
        return NULL;

    ctx = lc_agent_context_new(agent_name, workspace);

    if (identity_files != NULL &&
        !lc_agent_context_load_identity(
            ctx, (const gchar *const *)identity_files, &error))
    {
        /* Same call as LcApp's, same verdict: an agent without its full
         * identity is degraded, not broken. */
        g_printerr("subagent-run: identity files: %s\n",
                   error->message);
    }

    prompt = lc_agent_context_get_system_prompt(ctx);
    return prompt != NULL ? g_strdup(prompt) : NULL;
}

/*
 * Hand the parent the token counts so it can bill the job.
 *
 * Best-effort by design: a job that did real work must not be reported
 * as failed because accounting could not be written.  The parent copes
 * with the file being absent.
 */
static void
write_usage_file(const gchar *path,
                 AiUsage     *usage,
                 const gchar *provider,
                 const gchar *model,
                 const gchar *asked_model)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autoptr(JsonGenerator) gen = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    g_autofree gchar *data = NULL;
    g_autoptr(GError) error = NULL;
    gsize len = 0;

    if (path == NULL || path[0] == '\0' || usage == NULL)
        return;

    json_builder_begin_object(b);
    /* Since 0.30.0: the backend, so token_usage.provider is not the
     * model a second time. */
    json_builder_set_member_name(b, "provider");
    json_builder_add_string_value(b, provider != NULL ? provider : "");
    json_builder_set_member_name(b, "model");
    json_builder_add_string_value(b, model != NULL ? model : "");
    /* The name it was run with, which is the one a price is set for. */
    json_builder_set_member_name(b, "asked_model");
    json_builder_add_string_value(b, asked_model != NULL ? asked_model : "");
    json_builder_set_member_name(b, "input_tokens");
    json_builder_add_int_value(b, ai_usage_get_input_tokens(usage));
    json_builder_set_member_name(b, "output_tokens");
    json_builder_add_int_value(b, ai_usage_get_output_tokens(usage));
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    json_generator_set_pretty(gen, FALSE);
    data = json_generator_to_data(gen, &len);

    if (!g_file_set_contents(path, data, (gssize)len, &error)) {
        g_printerr("subagent-run: cannot write usage to %s: %s\n",
                   path, error->message);
    }
}

/*
 * Resolve the config path the same way the daemon does when it is not
 * told one.  The daemon passes --config explicitly; this is only for a
 * worker run by hand.
 */
static gchar *
resolve_config_path(void)
{
    if (opt_config != NULL && opt_config[0] != '\0')
        return g_strdup(opt_config);

    return g_build_filename(g_get_home_dir(), ".libreclaw",
                            "config.yaml", NULL);
}

gint
lc_subagent_run_run(gint    argc,
                    gchar **argv)
{
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(GError)   error = NULL;
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;
    g_autoptr(AiMessage) user_msg = NULL;
    g_autoptr(AiResponse) response = NULL;
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *cli_type = NULL;
    g_autofree gchar *model = NULL;
    g_autofree gchar *system_prompt = NULL;
    g_autofree gchar *content = NULL;   /* get_text() is transfer-full */
    const gchar *answered;
    const gchar *workspace = NULL;
    GList *messages = NULL;

    context = g_option_context_new(
        "- run one prompt as a background subagent (internal)");
    g_option_context_add_main_entries(context, entries, NULL);

    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("subagent-run: %s\n", error->message);
        return EXIT_FAILURE;
    }

    if (opt_prompt == NULL || opt_prompt[0] == '\0') {
        g_printerr("subagent-run: --prompt is required\n");
        return EXIT_FAILURE;
    }

    config_path = resolve_config_path();
    config = lc_config_new();

    if (!lc_config_load_from_path(config, config_path, &error)) {
        g_printerr("subagent-run: cannot load %s: %s\n",
                   config_path, error->message);
        return EXIT_FAILURE;
    }

    if (!lc_provider_resolve(config, opt_provider, &cli_type, &model)) {
        g_printerr("subagent-run: no provider to run: '%s' is not in "
                   "ai.providers, there is no usable ai.default, or its "
                   "provider_type is not one libreclaw runs (%s)\n",
                   opt_provider != NULL ? opt_provider : "(none)",
                   lc_provider_type_valid_list());
        return EXIT_FAILURE;
    }

    /*
     * A non-ephemeral job runs in the agent's workspace with the agent's
     * identity, matching what the wrapper already did with `cd`.  An
     * ephemeral one gets neither: the wrapper put it in a temp dir, and
     * handing it SOUL.md there would defeat the point.
     */
    if (!opt_ephemeral) {
        workspace     = lc_config_get_agent_workspace(config);
        system_prompt = build_system_prompt(config);
    }

    /*
     * session_persistence = FALSE: a one-shot job must not resume
     * somebody else's conversation, and there is nothing to resume into
     * afterwards.
     */
    client = lc_client_factory_new(cli_type, model, system_prompt,
                                   workspace, FALSE);
    if (client == NULL) {
        g_printerr("subagent-run: '%s' is not a backend libreclaw runs\n",
                   cli_type);
        return EXIT_FAILURE;
    }

    /*
     * Claude settings, the account directory and the command, the same
     * three a session is given.  A directory this CLI cannot take fails
     * the job.
     */
    if (!lc_client_factory_apply_accounts(
            client, config, lc_config_get_agent_workspace(config), &error)) {
        g_printerr("subagent-run: %s\n", error->message);
        return EXIT_FAILURE;
    }

    /*
     * The ai.tmux.* and ai.process_timeout_ms tuning, same as a session
     * gets.  Without this a job silently ran on ai-glib's defaults: a
     * configured retry budget, backoff policy and tmux socket applied to
     * chat turns and not to background work, so the two behaved
     * differently for reasons nothing in the config could explain.
     */
    lc_client_factory_apply_config(client, config);

    user_msg = ai_message_new_user(opt_prompt);
    messages = g_list_append(NULL, user_msg);

    response = ai_cli_client_chat_sync(client, messages, NULL, &error);
    g_list_free(messages);

    if (response == NULL) {
        g_printerr("subagent-run: %s\n",
                   error != NULL ? error->message : "no response");
        return EXIT_FAILURE;
    }

    /*
     * stdout is the job's captured output and nothing else may go here.
     * g_print() rather than g_printerr() is the entire contract.
     */
    content = ai_response_get_text(response);
    if (content != NULL)
        g_print("%s\n", content);

    /* The model that answered, where the backend says (VENTURE #1082). */
    answered = ai_response_get_model(response);
    write_usage_file(opt_usage_file,
                     ai_response_get_usage(response),
                     lc_client_factory_type_name(client),
                     answered != NULL && answered[0] != '\0' ? answered
                                                             : model,
                     model);

    return EXIT_SUCCESS;
}
