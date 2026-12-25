/*
 * lc-client-factory.h - AiCliClient construction from a cli_type
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Building the right AiCliClient subclass for a backend used to be
 * inlined in lc_session_swap_cli_client(), so a session was the only
 * thing that could make one.  Prompt subagent jobs need an identically
 * configured client in a separate process; sharing the construction is
 * what keeps the two from drifting.
 *
 * Since: 0.25.9
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <ai-glib.h>

G_BEGIN_DECLS

/**
 * lc_client_factory_new:
 * @cli_type: (nullable): "claude-code", "claude-tmux", "opencode",
 *   "grok-build", "antigravity", "cursor", "codex-cli" or "acp".  %NULL
 *   means "claude-code"; anything else is refused (since 0.30.0)
 * @model: (nullable): the model identifier
 * @system_prompt: (nullable): system prompt, or %NULL for none
 * @workspace: (nullable): working directory, or %NULL to inherit the
 *   caller's
 * @session_persistence: whether the client should resume a prior
 *   conversation.  Sessions want this; a one-shot job does not
 *
 * Creates and configures an #AiCliClient with no overall subprocess
 * deadline. Use lc_client_factory_apply_config() to opt into a limit.
 * Permission prompts are
 * skipped on every backend -- a detached or gateway-driven agent has
 * nobody to answer them, and being able to edit files is the point.
 * On "grok-build" that bypass also lifts grok's sandbox, so @workspace
 * is the only remaining boundary on what the agent can touch.
 *
 * The caller is responsible for anything backend-specific beyond this:
 * lc-session connects the claude-code compaction signal itself, and
 * lc-app pushes the tmux tuning knobs from config.
 *
 * An "acp" client gets no command here: the session applies the
 * configured one (lc_session_set_cli_command()), and ai-glib falls back
 * to $AI_ACP_COMMAND.
 *
 * Returns: (transfer full) (nullable): a new #AiCliClient, or %NULL for
 *   a @cli_type that is not a backend (with a warning)
 *
 * Since: 0.25.9
 */
/**
 * lc_client_factory_is_backend:
 * @cli_type: (nullable): a canonical CLI type
 *
 * Whether lc_client_factory_new() builds a client for @cli_type -- %NULL
 * (claude-code) included.
 *
 * Returns: %TRUE for a backend libreclaw runs
 *
 * Since: 0.30.0
 */
gboolean
lc_client_factory_is_backend(const gchar *cli_type);

AiCliClient *
lc_client_factory_new(
    const gchar *cli_type,
    const gchar *model,
    const gchar *system_prompt,
    const gchar *workspace,
    gboolean     session_persistence
);

/**
 * lc_client_factory_matches_type:
 * @client: (nullable): a client that already exists
 * @cli_type: (nullable): the type it would need to be
 *
 * Whether @client is the kind lc_client_factory_new() would build for
 * @cli_type.
 *
 * Beside the constructor so the two cannot disagree about what a name
 * builds.  #LcSession asks this before rebuilding a client on a model or
 * provider change, and it used to ask with its own if/else ending in
 * `else return AI_IS_OPENCODE_CLIENT()` -- so a grok-build session
 * compared its grok client against opencode, never matched, and spawned
 * a fresh client for every message it answered.
 *
 * Returns: %TRUE if @client is already the right type
 *
 * Since: 0.26.0
 */
gboolean
lc_client_factory_matches_type(
    AiCliClient *client,
    const gchar *cli_type
);

/**
 * lc_client_factory_type_name:
 * @client: (nullable): a client
 *
 * The cli_type name lc_client_factory_new() would have been given to
 * build @client -- "claude-code", "claude-tmux", "opencode",
 * "grok-build", "antigravity", "cursor" or "codex-cli".
 *
 * This is the *provider* a turn ran on, which is what
 * `token_usage.provider` records.  It is read off the client that
 * actually answered rather than off a session's notion of its backend,
 * because a session can swap its client while a turn is still running
 * on the old one.
 *
 * Answered with lc_client_factory_matches_type(), so the names live in
 * one place.
 *
 * Returns: (transfer none) (nullable): the name, or %NULL for %NULL or a
 *   client the factory does not build
 *
 * Since: 0.30.0
 */
const gchar *
lc_client_factory_type_name(
    AiCliClient *client
);

/**
 * lc_client_factory_set_environment:
 * @client: (nullable): the client to give the variables to
 * @environment: (nullable) (element-type utf8 utf8): the variables, copied;
 *   see lc_config_get_ai_environment()
 *
 * Has the CLI of @client started with @environment, over what it inherits
 * from this process.  Called again, what it gave before and is not in
 * @environment any more is taken back.
 *
 * Every other variable of @client stays, and wins: its account directory
 * (`config_dir`), what a session sets for each turn, and a tool endpoint's.
 * A variable that stands for the account directory of @client's CLI is
 * left out, with a message: `config_dir` is what sets it, since a session
 * keeps its conversations by login.
 *
 * Since: 0.48.0
 */
void
lc_client_factory_set_environment(
    AiCliClient *client,
    GHashTable  *environment
);

/**
 * lc_client_factory_apply_config:
 * @client: (nullable): the #AiCliClient to tune
 * @config: (nullable): the #LcConfig to read
 *
 * Applies every `ai.tmux.*` and `ai.process_timeout_ms` knob and
 * `ai.environment` to @client.
 * An absent process timeout clears any previous deadline (default 0).
 *
 * Separate from lc_client_factory_new() because a session's client is
 * built by #LcSession, which deliberately knows nothing about #LcConfig,
 * and tuned by #LcApp afterwards.  Shared rather than left in #LcApp
 * because a prompt subagent job builds its client in a different process
 * and has to arrive at the same settings -- otherwise a configured retry
 * budget, backoff policy or tmux socket applies to chat turns and
 * silently not to background jobs.
 *
 * %NULL for either argument is a no-op.
 *
 * Since: 0.25.13
 */
void
lc_client_factory_apply_config(
    AiCliClient *client,
    LcConfig    *config
);

G_END_DECLS
