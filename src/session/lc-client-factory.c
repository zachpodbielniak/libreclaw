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
    } else {
        AiClaudeCodeClient *cc = ai_claude_code_client_new();

        ai_claude_code_client_set_skip_permissions(cc, TRUE);
        client = AI_CLI_CLIENT(cc);
    }

    if (model != NULL)
        ai_cli_client_set_model(client, model);

    if (system_prompt != NULL)
        ai_cli_client_set_system_prompt(client, system_prompt);

    ai_cli_client_set_session_persistence(client, session_persistence);

    if (workspace != NULL)
        ai_cli_client_set_working_directory(client, workspace);

    return client;
}
