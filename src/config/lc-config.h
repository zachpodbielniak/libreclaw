/*
 * lc-config.h - YAML configuration loader
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_CONFIG (lc_config_get_type())

G_DECLARE_FINAL_TYPE(LcConfig, lc_config, LC, CONFIG, GObject)

/**
 * lc_config_new:
 *
 * Creates a new empty configuration object. Call
 * lc_config_load_from_path() to populate it from a YAML file.
 *
 * Returns: (transfer full): a new #LcConfig
 */
LcConfig *
lc_config_new(void);

/**
 * lc_config_get_path:
 * @self: an #LcConfig
 *
 * Returns the filesystem path that was last loaded via
 * lc_config_load_from_path().
 *
 * Returns: (transfer none) (nullable): the config file path
 */
const gchar *
lc_config_get_path(LcConfig *self);

/**
 * lc_config_reload:
 * @self: an #LcConfig
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Re-reads and re-parses the configuration file from the path that
 * was used in the most recent lc_config_load_from_path() call. On
 * success, emits the "config-reloaded" signal.  On failure nothing is
 * emitted and the configuration stays exactly as it was (Since 0.47.0).
 *
 * Returns: %TRUE on success, %FALSE if an error occurred
 */
gboolean
lc_config_reload(
    LcConfig *self,
    GError  **error
);

/**
 * lc_config_load_from_path:
 * @self: an #LcConfig
 * @path: filesystem path to a YAML configuration file
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Parses the YAML configuration file at @path and populates all
 * sections of @self. Any previously loaded configuration is replaced
 * when the file can be read and parsed, every cached section with it,
 * and kept whole when it cannot (Since 0.47.0).  Pointers returned by
 * the (transfer none) getters are valid until the next successful load.
 *
 * Returns: %TRUE on success, %FALSE if an error occurred
 */
gboolean
lc_config_load_from_path(
    LcConfig    *self,
    const gchar *path,
    GError     **error
);

/* ---- Agent section ---- */

/**
 * lc_config_get_agent_name:
 * @self: an #LcConfig
 *
 * Returns the configured agent display name.
 *
 * Returns: (transfer none) (nullable): the agent name string
 */
const gchar *
lc_config_get_agent_name(LcConfig *self);

/**
 * lc_config_get_agent_prompt_suffix:
 * @self: an #LcConfig
 *
 * Reads agent.prompt_suffix -- text appended to every turn.
 *
 * Returns: (transfer none) (nullable): the suffix, or %NULL
 *
 * Since: 0.26.0
 */
const gchar *
lc_config_get_agent_prompt_suffix(LcConfig *self);

/**
 * lc_config_get_agent_workspace:
 * @self: an #LcConfig
 *
 * Returns the filesystem path to the agent's workspace directory.
 *
 * Returns: (transfer none) (nullable): the workspace path
 */
const gchar *
lc_config_get_agent_workspace(LcConfig *self);

/**
 * lc_config_get_identity_files:
 * @self: an #LcConfig
 *
 * Returns the list of identity file paths (e.g. SOUL.md, USER.md)
 * that form the agent's system prompt.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_identity_files(LcConfig *self);

/**
 * lc_config_get_agent_skills_dir:
 * @self: an #LcConfig
 *
 * Returns the path to the skills directory. Tilde is expanded.
 *
 * Returns: (transfer none) (nullable): the skills directory path
 */
const gchar *
lc_config_get_agent_skills_dir(LcConfig *self);

/* ---- AI section ---- */

/**
 * lc_config_get_ai_providers:
 * @self: an #LcConfig
 *
 * Returns the array of AI provider definitions parsed from the
 * "ai.providers" YAML sequence. Each entry is an #LcProviderConfig
 * with a user-defined name (alias), provider type, model, optional
 * api_key_env, and optional base_url.
 *
 * If "ai.providers" is absent, a single synthetic entry is built from
 * the legacy flat keys ("ai.model", "ai.provider", "ai.api_key",
 * "ai.base_url") with name "default".
 *
 * The returned array is owned by the config and invalidated on reload.
 *
 * Returns: (transfer none) (element-type LcProviderConfig) (nullable):
 *   a #GPtrArray of #LcProviderConfig, or %NULL if nothing configured
 */
GPtrArray *
lc_config_get_ai_providers(LcConfig *self);

/**
 * lc_config_get_ai_default_provider_name:
 * @self: an #LcConfig
 *
 * Returns the name of the default AI provider. When the "ai.default"
 * key is set, that value is returned. Otherwise the name of the first
 * entry in "ai.providers" is returned. Falls back to %NULL if no
 * providers are configured.
 *
 * Returns: (transfer none) (nullable): the default provider name
 */
const gchar *
lc_config_get_ai_default_provider_name(LcConfig *self);

/**
 * lc_config_get_ai_provider:
 * @self: an #LcConfig
 *
 * Returns the backend type of the default AI provider (e.g.
 * "claude-code", "claude", "openai"). When "ai.providers" is
 * configured, this reflects the default provider's type. Falls back
 * to "claude-code" if nothing is set.
 *
 * Returns: (transfer none): the provider type string
 */
const gchar *
lc_config_get_ai_provider(LcConfig *self);

/**
 * lc_config_get_ai_api_key:
 * @self: an #LcConfig
 *
 * Returns the literal API key from "ai.api_key" (legacy flat format),
 * or %NULL if not set. When using "ai.providers", use
 * lc_provider_config_get_resolved_api_key() on the relevant
 * #LcProviderConfig instead.
 *
 * Returns: (transfer none) (nullable): the API key string
 */
const gchar *
lc_config_get_ai_api_key(LcConfig *self);

/**
 * lc_config_get_ai_base_url:
 * @self: an #LcConfig
 *
 * Returns the legacy "ai.base_url" value, or %NULL. When using
 * "ai.providers", use lc_provider_config_get_base_url() instead.
 *
 * Returns: (transfer none) (nullable): the base URL string
 */
const gchar *
lc_config_get_ai_base_url(LcConfig *self);

/**
 * lc_config_get_ai_debug_preserve_tmux:
 * @self: an #LcConfig
 *
 * Returns the value of "ai.debug.debug_preserve_tmux".  When %TRUE,
 * the claude-tmux client leaves its tmux session and per-turn
 * artifacts in place after each turn for post-mortem inspection.
 *
 * Returns: the configured value, or %FALSE if absent.
 */
gboolean
lc_config_get_ai_debug_preserve_tmux(LcConfig *self);

/**
 * LC_DEFAULT_AI_TMUX_SOCKET:
 *
 * Default value for "ai.tmux.socket": the tmux server socket LibreClaw's
 * claude-tmux sessions live on (`tmux -L libreclaw`).
 *
 * Never tmux's "default" socket.  A bare `tmux` uses "default", and a tmux
 * server is all-or-nothing — anything that kills it kills every session on
 * it.  Sharing that server means a LibreClaw session teardown can destroy
 * the user's own hand-started sessions, which is exactly what happened
 * before this was pinned.
 *
 * Since: 0.23.7
 */
#define LC_DEFAULT_AI_TMUX_SOCKET "libreclaw"

/**
 * lc_config_get_ai_tmux_socket:
 * @self: an #LcConfig
 *
 * Returns "ai.tmux.socket" — the tmux server socket the claude-tmux
 * client runs sessions on.  Attach to a live session with
 * `tmux -L <socket> attach -t claudetmux-<uuid>`.
 *
 * Returns: (transfer full): the configured socket, or
 *   %LC_DEFAULT_AI_TMUX_SOCKET if absent or empty.  Never %NULL.
 *
 * Since: 0.23.7
 */
gchar *
lc_config_get_ai_tmux_socket(LcConfig *self);

/**
 * lc_config_get_ai_tmux_prompt_resend_interval_ms:
 * @self: an #LcConfig
 *
 * Returns "ai.tmux.prompt_resend_interval_ms" — how long the
 * claude-tmux client waits between submit-Enter retries before
 * declaring the keystroke swallowed.  Also doubles as the post
 * resume-picker dismiss wait.
 *
 * Returns: the configured value, or -1 if absent (caller should
 *   leave the underlying property at its ai-glib default).
 *
 * Since: 0.20.4
 */
gint
lc_config_get_ai_tmux_prompt_resend_interval_ms(LcConfig *self);

/**
 * lc_config_get_ai_tmux_max_prompt_send_attempts:
 * @self: an #LcConfig
 *
 * Returns "ai.tmux.max_prompt_send_attempts" — the maximum number of
 * submit-Enter keystrokes the claude-tmux client will deliver before
 * giving up on a pasted prompt.
 *
 * Returns: the configured value, or -1 if absent (caller should
 *   leave the underlying property at its ai-glib default).
 *
 * Since: 0.20.4
 */
gint
lc_config_get_ai_tmux_max_prompt_send_attempts(LcConfig *self);

/**
 * lc_config_get_ai_tmux_prompt_send_exponential_backoff:
 * @self: an #LcConfig
 *
 * Returns "ai.tmux.prompt_send_exponential_backoff" — whether the
 * claude-tmux client should double its per-attempt wait between
 * submit-Enter retries (TRUE, the default) or wait a flat
 * prompt_resend_interval_ms every attempt (FALSE).
 *
 * Returns: 1 when the YAML explicitly enables backoff (true/yes/1),
 *   0 when it explicitly disables it (false/no/0), or -1 when the
 *   key is absent or unparseable (caller should leave the underlying
 *   property at its ai-glib default, which is TRUE).
 *
 * Since: 0.20.4
 */
gint
lc_config_get_ai_tmux_prompt_send_exponential_backoff(LcConfig *self);

/**
 * lc_config_get_ai_tmux_command_timeout_ms:
 * @self: an #LcConfig
 *
 * Returns "ai.tmux.command_timeout_ms" — the deadline applied to each
 * tmux plumbing command the claude-tmux client runs.  0 disables the
 * deadline (not recommended: a wedged tmux server then blocks the
 * session worker forever).
 *
 * Returns: the timeout in milliseconds (0 = disabled), or -1 when the
 *   key is absent/unparseable (keep the ai-glib default of 30000)
 *
 * Since: 0.23.3
 */
gint
lc_config_get_ai_tmux_command_timeout_ms(LcConfig *self);

const gchar *
lc_config_get_ai_claude_settings(LcConfig *self);

/**
 * lc_config_get_ai_fallbacks:
 * @self: an #LcConfig
 *
 * Parses "ai.fallbacks", the ordered backends a conversation continues
 * on when the agent's own refuses a turn on a usage limit, a rate limit,
 * a sign-out or an outage.  Each entry is a mapping:
 *
 * |[
 * ai:
 *   fallbacks:
 *     - provider: codex-cli          # required: the CLI
 *       model: gpt-5.5               # required
 *       config_dir: ~/.codex-backup  # optional: its login
 *       pay_per_use: false           # optional: the login bills each use
 * ]|
 *
 * Entries missing a provider or a model are skipped with a warning.
 * Whether an entry is allowed at all -- not a duplicate, not another
 * sign-in to the same subscription -- is decided by
 * lc_failover_add_fallback(), not here.
 *
 * Returns: (transfer full) (element-type LcFailoverEntry): the entries,
 *   empty when none are configured
 *
 * Since: 0.29.0
 */
GPtrArray *
lc_config_get_ai_fallbacks(LcConfig *self);

/**
 * lc_config_get_ai_process_timeout_ms:
 * @self: an #LcConfig
 *
 * Returns "ai.process_timeout_ms" — the wall-clock deadline for one
 * synchronous or streaming CLI subprocess run. 0 disables the
 * deadline and is the default, allowing turns lasting several hours.
 *
 * Returns: the timeout in milliseconds, or 0 (disabled) when the key
 *   is absent/unparseable
 *
 * Since: 0.23.3
 */
gint
lc_config_get_ai_process_timeout_ms(LcConfig *self);

/**
 * lc_config_get_ai_background_wait_ms:
 * @self: an #LcConfig
 *
 * Returns "ai.background_wait_ms" -- how long a streamed CLI turn keeps
 * reading after the CLI ended it with background work of its own still
 * running (a Claude Code sub-agent or background shell), waiting for the
 * turn the CLI runs by itself when that work finishes.  On expiry the CLI
 * is stopped and the reply says what was left running.  0 waits for as
 * long as the CLI runs.  See ai-glib's AiCliClient:background-wait-ms.
 *
 * Returns: the bound in milliseconds, or -1 when the key is absent or
 *   unparseable, which keeps ai-glib's default (30 minutes)
 *
 * Since: 0.30.15
 */
gint
lc_config_get_ai_background_wait_ms(LcConfig *self);

/**
 * lc_config_get_ai_command_for:
 * @self: an #LcConfig
 * @cli_type: (nullable): a canonical CLI type ("acp")
 *
 * The command line a client of @cli_type is started from: `command` on
 * the first ai.providers entry of that type that has one, or the flat
 * `ai.command` when the legacy flat keys are used.  Only "acp" reads it:
 * an Agent Client Protocol agent is whatever program the operator names.
 *
 * Returns: (transfer none) (nullable): the command, or %NULL
 *
 * Since: 0.30.0
 */
const gchar *
lc_config_get_ai_command_for(LcConfig    *self,
                             const gchar *cli_type);

/**
 * lc_config_get_ai_confine_tools:
 * @self: an #LcConfig
 *
 * Returns "ai.confine_tools": whether every CLI client this agent builds
 * runs with ai-glib's #AiCliClient:confine-tools -- its own shell, file
 * and web-fetch tools taken away, its host's MCP servers kept
 * (lc_config_get_mcp_config()), and nothing read from the workspace: not
 * its `.mcp.json`, nor the settings and hooks a CLI looks for there.  A host that serves shell and file tools running in the agent's
 * own computer sets it.  A backend that cannot honour it (codex, cursor,
 * antigravity, acp) is refused at every turn by ai-glib, with the reason,
 * rather than run with its tools; lc_client_factory_apply_config() also
 * logs that once per client it applies it to.
 *
 * Returns: %TRUE only for an explicit yes; %FALSE when absent
 *
 * Since: 0.40.0
 */
gboolean
lc_config_get_ai_confine_tools(LcConfig *self);

/**
 * lc_config_get_ai_environment:
 * @self: an #LcConfig
 *
 * Returns "ai.environment": the variables every CLI client this agent
 * builds is started with, over what it inherits from this process.  See
 * lc_client_factory_set_environment().  An entry whose name is empty or
 * has a '=' in it, whose value is not a string, or which libreclaw sets
 * for each turn itself, is left out with a warning.
 *
 * The values may be credentials: do not log or show them.  The table is
 * not changed afterwards, also not by a reload, which makes a new one:
 * another thread may read it while it holds a reference.
 *
 * Returns: (transfer none) (element-type utf8 utf8): the variables, empty
 *   when there are none
 *
 * Since: 0.48.0
 */
GHashTable *
lc_config_get_ai_environment(LcConfig *self);

/**
 * lc_config_get_mcp_config:
 * @self: an #LcConfig
 *
 * Returns "ai.mcp_config": the absolute path of the one MCP configuration
 * file (`{"mcpServers": {...}}`) every CLI client this agent builds uses.
 * The workspace's `.mcp.json` and the CLI's own configuration are then not
 * read; the session's own provisioned servers are still added.  It is for
 * a host whose agent can write its workspace: the file belongs where the
 * agent cannot.
 *
 * A leading `~/` is the home directory.  A path that is not absolute is refused by
 * ai-glib at every turn.
 *
 * Returns: (transfer none) (nullable) (type filename): the path, or %NULL
 *
 * Since: 0.48.0
 */
const gchar *
lc_config_get_mcp_config(LcConfig *self);

/**
 * lc_config_get_ai_steer:
 * @self: an #LcConfig
 *
 * Returns "ai.steer": whether a message that asks to steer may be
 * handed to the turn its session is running (lc_session_set_steer_enabled()),
 * on a channel that can ask (%LC_CHANNEL_CAPABILITY_STEER).  A channel's
 * own "steer_enabled" overrides it for that channel.
 *
 * Returns: the configured value, %TRUE when absent
 *
 * Since: 0.30.0
 */
gboolean
lc_config_get_ai_steer(LcConfig *self);

/**
 * lc_config_get_ai_codex_transport:
 * @self: an #LcConfig
 *
 * Returns "ai.codex.transport": how a codex-cli client talks to codex.
 * "exec" (the default) runs `codex exec --json`, which cannot be
 * steered.  "app-server" runs `codex app-server` over JSON-RPC, which
 * can (`turn/steer`) -- but has only been tested against a scripted
 * stand-in, never a real codex, so it is opt-in.  Anything else is
 * reported and read as "exec".
 *
 * Returns: (transfer none): "exec" or "app-server"
 *
 * Since: 0.30.0
 */
const gchar *
lc_config_get_ai_codex_transport(LcConfig *self);

/**
 * lc_config_get_ai_claude_refused_drafts:
 * @self: an #LcConfig
 *
 * Returns "ai.claude.refused_drafts": what a claude-code session does with
 * a draft a blocking Stop hook refused.  "keep" (the default) keeps it in
 * the reply, and what the model writes next joins it.  "drop" leaves it
 * out, so the reply is only what the model writes after the last
 * refusal.  Anything else is reported and read as "keep".
 *
 * Returns: (transfer none): "keep" or "drop"
 *
 * Since: 0.46.1
 */
const gchar *
lc_config_get_ai_claude_refused_drafts(LcConfig *self);

/**
 * lc_config_get_session_watchdog_timeout_seconds:
 * @self: an #LcConfig
 *
 * Returns "session.watchdog_timeout_seconds" — how long an in-flight
 * AI turn may run before the session watchdog cancels it.  0 disables
 * the watchdog.
 *
 * Returns: the budget in seconds, or 0 (disabled) when the key
 *   is absent/unparseable
 *
 * Since: 0.23.3
 */
gint
lc_config_get_session_watchdog_timeout_seconds(LcConfig *self);

/**
 * lc_config_get_matrix_http_timeout_seconds:
 * @self: an #LcConfig
 *
 * Returns "channels.matrix.http_timeout_seconds" — the io-inactivity
 * timeout on the Matrix HTTP session.  Must exceed the 30 s /sync
 * long-poll hold.  0 disables the timeout.
 *
 * Returns: the timeout in seconds (0 = disabled), or -1 when the key
 *   is absent/unparseable (keep the channel default of 60)
 *
 * Since: 0.23.3
 */
gint
lc_config_get_matrix_http_timeout_seconds(LcConfig *self);

/**
 * lc_config_get_matrix_upload_deadline_seconds:
 * @self: an #LcConfig
 *
 * Returns "channels.matrix.upload_deadline_seconds" — the wall-clock
 * bound on one outbound media upload.  Distinct from the io-inactivity
 * timeout above: a peer that dribbles a byte every few seconds resets
 * an inactivity timer for ever but cannot outrun this.  0 disables it.
 *
 * Returns: the configured value, or -1 when the key is absent so the
 *   caller keeps the 120 s built-in default.
 */
gint
lc_config_get_matrix_upload_deadline_seconds(LcConfig *self);

/**
 * lc_config_get_ai_subagent_enabled:
 * @self: an #LcConfig
 *
 * Reads ai.subagent.enabled.  Returns FALSE when absent — the opt-in gate.
 */
gboolean lc_config_get_ai_subagent_enabled(LcConfig *self);

/**
 * lc_config_get_ai_subagent_state_dir:
 * @self: an #LcConfig
 *
 * Reads ai.subagent.state_dir.  Returns NULL when absent (caller picks default).
 */
gchar *lc_config_get_ai_subagent_state_dir(LcConfig *self);

/**
 * lc_config_get_ai_subagent_max_concurrent_jobs:
 * @self: an #LcConfig
 *
 * Reads ai.subagent.max_concurrent_jobs.  Returns -1 when absent.
 */
gint lc_config_get_ai_subagent_max_concurrent_jobs(LcConfig *self);

/**
 * lc_config_get_ai_subagent_job_ttl_seconds:
 * @self: an #LcConfig
 *
 * Reads ai.subagent.job_ttl_seconds.  Returns -1 when absent.
 */
gint lc_config_get_ai_subagent_job_ttl_seconds(LcConfig *self);

/**
 * lc_config_get_ai_model:
 * @self: an #LcConfig
 *
 * Returns the model identifier for the default AI provider. When
 * "ai.providers" is configured, this is the model of the default
 * provider entry. Otherwise it reads "ai.model" directly.
 *
 * Returns: (transfer none) (nullable): the model string
 */
const gchar *
lc_config_get_ai_model(LcConfig *self);

/**
 * lc_config_get_ai_models:
 * @self: an #LcConfig
 *
 * Returns the AI model chain as a %NULL-terminated string array for
 * use as a CLI fallback chain. When "ai.providers" is configured and
 * all providers use the "claude-code" backend, the model strings from
 * the providers list are returned in order. Otherwise falls back to
 * parsing the legacy "ai.model" scalar or sequence.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_ai_models(LcConfig *self);

/**
 * lc_config_get_ai_default_effort:
 * @self: an #LcConfig
 *
 * Returns the global default reasoning effort level from the
 * "ai.default_effort" key, or %NULL if not configured.
 * Valid values: "low", "medium", "high", "max".
 *
 * Returns: (transfer none) (nullable): the effort level string
 */
const gchar *
lc_config_get_ai_default_effort(LcConfig *self);

/* ---- Search section ---- */

/**
 * lc_config_get_search_provider:
 * @self: an #LcConfig
 *
 * Returns the configured web search provider type, or %NULL if web
 * search is disabled. Recognized values are "bing" and "brave".
 * The web_search tool is only available to sessions when this is set.
 *
 * Returns: (transfer none) (nullable): the search provider string
 */
const gchar *
lc_config_get_search_provider(LcConfig *self);

/**
 * lc_config_get_search_api_key:
 * @self: an #LcConfig
 *
 * Returns the API key for the configured web search provider,
 * or %NULL if not set.
 *
 * Returns: (transfer none) (nullable): the search API key string
 */
const gchar *
lc_config_get_search_api_key(LcConfig *self);

/* ---- Database section ---- */

/**
 * lc_config_get_database_provider:
 * @self: an #LcConfig
 *
 * Returns the database provider type from the "database" config
 * section. Recognized values are "sqlite" (default) and "postgres".
 *
 * Returns: (transfer none): the provider string (never %NULL)
 */
const gchar *
lc_config_get_database_provider(LcConfig *self);

/**
 * lc_config_get_database_credentials_file:
 * @self: an #LcConfig
 *
 * Returns the path to the database credentials file from the
 * "database" config section, with tilde expansion applied.
 *
 * Returns: (transfer none) (nullable): the credentials file path
 */
const gchar *
lc_config_get_database_credentials_file(LcConfig *self);

/* ---- Session section ---- */

/**
 * lc_config_get_max_sessions:
 * @self: an #LcConfig
 *
 * Returns the maximum number of concurrent sessions allowed.
 *
 * Returns: the maximum session count, or -1 if unlimited
 */
gint
lc_config_get_max_sessions(LcConfig *self);

/**
 * lc_config_get_session_timeout_minutes:
 * @self: an #LcConfig
 *
 * Returns the session inactivity timeout in minutes. A value of -1
 * means sessions never expire.
 *
 * Returns: the timeout in minutes, or -1 for no expiration
 */
gint
lc_config_get_session_timeout_minutes(LcConfig *self);

/**
 * lc_config_get_session_persist_dir:
 * @self: an #LcConfig
 *
 * Returns the directory path where session state is persisted to disk.
 *
 * Returns: (transfer none) (nullable): the persistence directory path
 */
const gchar *
lc_config_get_session_persist_dir(LcConfig *self);

/**
 * lc_config_set_session_persist_dir:
 * @self: an #LcConfig
 * @dir: (nullable): directory for session persistence, or %NULL to unset
 *
 * Overrides the persistence directory the config file supplies, for an
 * embedder with its own idea of where state belongs.
 */
void
lc_config_set_session_persist_dir(LcConfig *self, const gchar *dir);

/**
 * lc_config_get_routing_mode:
 * @self: an #LcConfig
 *
 * Returns the session routing mode. Controls whether sessions are
 * keyed per-sender-per-room (default) or per-room (shared).
 *
 * Returns: the #LcRoutingMode value
 */
LcRoutingMode
lc_config_get_routing_mode(LcConfig *self);

/* ---- Channel section ---- */

/**
 * lc_config_get_channel_enabled:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel (e.g. "matrix", "local")
 *
 * Checks whether the specified channel is enabled in the configuration.
 *
 * Returns: %TRUE if the channel is enabled, %FALSE otherwise
 */
gboolean
lc_config_get_channel_enabled(
    LcConfig    *self,
    const gchar *channel_id
);

/**
 * lc_config_get_channel_string:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 *
 * Retrieves a string value from a channel's configuration section.
 *
 * Returns: (transfer none) (nullable): the string value, or %NULL
 *   if the key is not set
 */
const gchar *
lc_config_get_channel_string(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key
);

/**
 * lc_config_get_reply_parts:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @room_id: (nullable): a Matrix room, or %NULL for the channel's own value
 *
 * How that channel sends the parts of one reply.  A Matrix room's
 * `reply_parts` replaces the channel's.  An unknown value is a warning,
 * once per load, and means %LC_REPLY_PARTS_END.  The clawtilla channel
 * ignores the key, with a warning when it is set: each part would wake
 * the agent that asked.
 *
 * Returns: the #LcReplyParts value
 *
 * Since: 0.53.0
 */
LcReplyParts
lc_config_get_reply_parts(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *room_id
);

/**
 * lc_config_reply_parts_wants_early:
 * @self: an #LcConfig
 *
 * Whether any channel, or any Matrix room, asks for %LC_REPLY_PARTS_LIVE
 * or %LC_REPLY_PARTS_LAST.  A reply filter then has to be said once: those
 * values are sent at the end instead, so nothing goes round the filter.
 *
 * Returns: %TRUE when one of them is set
 *
 * Since: 0.53.0
 */
gboolean
lc_config_reply_parts_wants_early(LcConfig *self);

/**
 * lc_config_get_channel_string_list:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 *
 * Retrieves a string list value from a channel's configuration section.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array,
 *   or %NULL if the key is not set
 */
GStrv
lc_config_get_channel_string_list(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key
);

/**
 * lc_config_get_channel_boolean:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 * @default_val: value to return if the key is not set
 *
 * Retrieves a boolean value from a channel's configuration section.
 * If the key is not present, @default_val is returned.
 *
 * Returns: the boolean value, or @default_val if not set
 */
gboolean
lc_config_get_channel_boolean(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key,
    gboolean     default_val
);

/**
 * lc_config_get_channel_int:
 * @self: an #LcConfig
 * @channel_id: identifier of the channel
 * @key: the configuration key to look up
 * @default_val: value to return if the key is not set
 *
 * Retrieves an integer value from a channel's configuration section.
 * If the key is not present, @default_val is returned; if it is present
 * but not a whole decimal integer that fits a #gint ("2MB",
 * "1048576.0", 3000000000), a warning names it and @default_val is
 * returned too, never 0.
 *
 * Returns: the integer value, or @default_val if not set or invalid
 */
gint
lc_config_get_channel_int(
    LcConfig    *self,
    const gchar *channel_id,
    const gchar *key,
    gint         default_val
);

/* ---- Plugin section ---- */

/**
 * lc_config_get_plugins_enabled:
 * @self: an #LcConfig
 *
 * Checks whether the plugin system is enabled in the configuration.
 * Defaults to %TRUE if the "plugins" section exists but has no
 * "enabled" key.
 *
 * Returns: %TRUE if plugins are enabled
 */
gboolean
lc_config_get_plugins_enabled(LcConfig *self);

/**
 * lc_config_get_plugins_dirs:
 * @self: an #LcConfig
 *
 * Returns the list of plugin search directory paths from config.
 * These are in addition to the default search paths used by the
 * plugin manager ($LC_PLUGIN_PATH, XDG, exe-relative).
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string
 *   array, or %NULL if not configured
 */
GStrv
lc_config_get_plugins_dirs(LcConfig *self);

/**
 * lc_config_get_plugin_string:
 * @self: an #LcConfig
 * @plugin_id: identifier of the plugin
 * @key: the configuration key to look up
 *
 * Retrieves a string value from a plugin's configuration section
 * (plugins.<plugin_id>.<key>).
 *
 * Returns: (transfer none) (nullable): the string value
 */
const gchar *
lc_config_get_plugin_string(
    LcConfig    *self,
    const gchar *plugin_id,
    const gchar *key
);

/**
 * lc_config_get_plugin_boolean:
 * @self: an #LcConfig
 * @plugin_id: identifier of the plugin
 * @key: the configuration key to look up
 * @default_val: value to return if the key is not set
 *
 * Retrieves a boolean value from a plugin's configuration section.
 *
 * Returns: the boolean value, or @default_val if not set
 */
gboolean
lc_config_get_plugin_boolean(
    LcConfig    *self,
    const gchar *plugin_id,
    const gchar *key,
    gboolean     default_val
);

/* ---- Hooks section ---- */

/**
 * lc_config_get_hooks:
 * @self: an #LcConfig
 *
 * Parses the top-level "hooks" section from the configuration.
 * Returns %NULL if the section is missing or has "enabled: false".
 *
 * Returns: (transfer none) (nullable): the parsed #LcHooks, or %NULL
 */
LcHooks *
lc_config_get_hooks(LcConfig *self);

/* ---- Cron section ---- */

/**
 * lc_config_get_cron_jobs:
 * @self: an #LcConfig
 *
 * Returns the list of cron job definitions parsed from the
 * configuration file.
 *
 * Returns: (transfer none) (element-type LcCronJob) (nullable): a
 *   #GPtrArray of #LcCronJob, or %NULL if no cron jobs are configured
 */
GPtrArray *
lc_config_get_cron_jobs(LcConfig *self);

/* ---- Commands section ---- */

/**
 * lc_config_get_commands:
 * @self: an #LcConfig
 *
 * Returns the list of config-defined command definitions parsed from
 * the "commands" section of the configuration file. Commands are
 * dispatched when an inbound message starts with "!<name>".
 *
 * Returns: (transfer none) (element-type LcCommand) (nullable): a
 *   #GPtrArray of #LcCommand, or %NULL if no commands are configured
 */
GPtrArray *
lc_config_get_commands(LcConfig *self);

/* ---- Bang passthrough rooms ---- */

/**
 * lc_config_get_bang_passthrough_rooms:
 * @self: an #LcConfig
 *
 * Returns the list of room IDs for which unrecognized !-prefixed
 * messages are forwarded to the AI instead of being dropped.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string
 *   array of room IDs, or %NULL if not configured
 */
GStrv
lc_config_get_bang_passthrough_rooms(LcConfig *self);

/* ---- Permission section ---- */

/**
 * lc_config_get_session_command_allowed_users:
 * @self: an #LcConfig
 *
 * Returns the list of user IDs allowed to run session management
 * commands (!list_sessions, !close_session, !switch_session, !rm_session).
 * If not configured, returns %NULL (nobody can run them).
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_session_command_allowed_users(LcConfig *self);

/**
 * lc_config_get_message_command_allowed_users:
 * @self: an #LcConfig
 *
 * Returns the list of user IDs allowed to run message tracking
 * commands (!messages, !rm_message).
 * If not configured, returns %NULL (nobody can run them).
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_config_get_message_command_allowed_users(LcConfig *self);

/**
 * lc_config_get_subagent_command_allowed_users:
 * @self: an #LcConfig
 *
 * Returns the list of user IDs allowed to run subagent commands
 * (!subagent dispatch/status/result/list/reap).  Read from
 * "ai.subagent.command_allowed_users".  If not configured, returns
 * %NULL (nobody can run them).
 *
 * This is deliberately a separate list from the session and message
 * permission groups: dispatching a subagent runs an arbitrary shell
 * command, so granting !sessions must not imply granting that.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 *
 * Since: 0.24.0
 */
GStrv
lc_config_get_subagent_command_allowed_users(LcConfig *self);

/* ---- Skills execution (Since 0.24.0) ---- */

/**
 * lc_config_get_skills_execution_enabled:
 * @self: an #LcConfig
 *
 * Returns "skills.execution.enabled".  Defaults to %FALSE.
 *
 * Skill files are auto-loaded from a watched directory, so anything
 * dropped in there would otherwise become instantly runnable.  Running
 * a skill payload therefore requires this to be explicitly enabled AND
 * the individual skill to declare a payload_kind.
 *
 * Returns: whether skill payloads may be executed
 *
 * Since: 0.24.0
 */
gboolean
lc_config_get_skills_execution_enabled(LcConfig *self);

/**
 * lc_config_get_skills_command_allowed_users:
 * @self: an #LcConfig
 *
 * Returns the user IDs allowed to run skill payloads, from
 * "skills.command_allowed_users".  %NULL means nobody.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 *
 * Since: 0.24.0
 */
GStrv
lc_config_get_skills_command_allowed_users(LcConfig *self);

/* ---- Model pricing (Since 0.24.0) ---- */

/**
 * LcConfigModelPrice:
 * @model: model name or config alias (owned)
 * @input_per_mtok: USD per million input tokens
 * @output_per_mtok: USD per million output tokens
 * @is_free: %TRUE when the model is explicitly free
 *
 * One entry from the `pricing:` config section.
 *
 * Since: 0.24.0
 */
typedef struct {
    gchar   *model;
    gdouble  input_per_mtok;
    gdouble  output_per_mtok;
    gboolean is_free;
} LcConfigModelPrice;

/**
 * lc_config_get_model_prices:
 * @self: an #LcConfig
 *
 * Returns the `pricing.models` entries, which override or extend the
 * built-in price table.  Read lazily and cached.
 *
 * Returns: (transfer none) (element-type LcConfigModelPrice) (nullable):
 *   the configured prices, or %NULL when the section is absent
 *
 * Since: 0.24.0
 */
GPtrArray *
lc_config_get_model_prices(LcConfig *self);

/**
 * LcConfigBudgetLimit:
 * @channel: channel id the limit applies to (owned)
 * @room: (nullable): room id, or %NULL for every room on @channel
 * @daily_token_limit: tokens permitted per local day
 *
 * One entry from the `cost_budget.limits` config section.
 *
 * Since: 0.24.0
 */
typedef struct {
    gchar  *channel;
    gchar  *room;
    gint64  daily_token_limit;
} LcConfigBudgetLimit;

/**
 * lc_config_get_budget_limits:
 * @self: an #LcConfig
 *
 * Returns the `cost_budget.limits` entries.  Read lazily and cached.
 *
 * Returns: (transfer none) (element-type LcConfigBudgetLimit) (nullable):
 *   the configured limits, or %NULL when the section is absent
 *
 * Since: 0.24.0
 */
GPtrArray *
lc_config_get_budget_limits(LcConfig *self);

/* ---- Dashboard section ---- */

/**
 * lc_config_get_dashboard_enabled:
 * @self: an #LcConfig
 *
 * Checks whether the web dashboard is enabled. The "dashboard"
 * section must exist and have "enabled: true".
 *
 * Returns: %TRUE if the dashboard is enabled
 */
gboolean
lc_config_get_dashboard_enabled(LcConfig *self);

/**
 * lc_config_get_dashboard_port:
 * @self: an #LcConfig
 *
 * Returns the dashboard HTTP port. Defaults to 8484.
 *
 * Returns: the port number
 */
guint
lc_config_get_dashboard_port(LcConfig *self);

/**
 * lc_config_get_dashboard_bind_address:
 * @self: an #LcConfig
 *
 * Returns the dashboard bind address. Defaults to "127.0.0.1".
 *
 * Returns: (transfer none): the bind address string
 */
const gchar *
lc_config_get_dashboard_bind_address(LcConfig *self);

/**
 * lc_config_get_dashboard_allowed_hosts:
 * @self: an #LcConfig
 *
 * dashboard.allowed_hosts: host names, besides IP addresses and
 * "localhost", that a dashboard request's Host header may carry.
 *
 * Returns: (transfer full) (nullable): the names, or %NULL when unset
 *
 * Since: 0.45.0
 */
GStrv
lc_config_get_dashboard_allowed_hosts(LcConfig *self);

/**
 * lc_config_get_dashboard_visualizer_path:
 * @self: an #LcConfig
 *
 * Returns the configured filesystem path to the visualizer directory,
 * or %NULL if not set in config (the dashboard will use its binary-
 * relative default in that case).
 *
 * Returns: (transfer none) (nullable): the visualizer path or %NULL
 */
const gchar *
lc_config_get_dashboard_visualizer_path(LcConfig *self);

/* ---- API section ---- */

/**
 * lc_config_get_api_enabled:
 * @self: an #LcConfig
 *
 * Checks whether the REST API server is enabled.
 *
 * Returns: %TRUE if the API is enabled
 */
gboolean
lc_config_get_api_enabled(LcConfig *self);

/**
 * lc_config_get_api_port:
 * @self: an #LcConfig
 *
 * Returns the API server port. Defaults to 8081.
 *
 * Returns: the port number
 */
guint
lc_config_get_api_port(LcConfig *self);

/**
 * lc_config_get_api_bind_address:
 * @self: an #LcConfig
 *
 * Returns the API bind address. Defaults to "127.0.0.1".
 *
 * Returns: (transfer none): the bind address string
 */
const gchar *
lc_config_get_api_bind_address(LcConfig *self);

/**
 * lc_config_get_api_credentials_file:
 * @self: an #LcConfig
 *
 * Returns the path to the API credentials YAML file, with ~ expanded.
 *
 * Returns: (transfer none) (nullable): the credentials file path
 */
const gchar *
lc_config_get_api_credentials_file(LcConfig *self);

/**
 * lc_config_get_api_aliases:
 * @self: an #LcConfig
 *
 * Returns: (transfer none) (element-type LcApiAlias) (nullable):
 *   a #GPtrArray of #LcApiAlias, or %NULL if not configured
 */
GPtrArray *
lc_config_get_api_aliases(LcConfig *self);

/* ---- Bridge subsystem section (Since 0.21.0) ---- */

/**
 * lc_config_get_bridge_enabled:
 * @self: an #LcConfig
 *
 * Checks whether the agent-bridge listener is enabled.  When on,
 * #LcApp starts an #LcBridgeServer at the configured bind address
 * and port.  Off by default.
 *
 * Since: 0.21.0
 * Returns: %TRUE if enabled
 */
gboolean
lc_config_get_bridge_enabled(LcConfig *self);

/**
 * lc_config_get_bridge_port:
 * @self: an #LcConfig
 *
 * Returns the bridge listener port.  Defaults to 7077.
 *
 * Since: 0.21.0
 */
guint
lc_config_get_bridge_port(LcConfig *self);

/**
 * lc_config_get_bridge_bind_address:
 * @self: an #LcConfig
 *
 * Returns the bridge bind address.  Defaults to "127.0.0.1" — opt
 * in to "0.0.0.0" explicitly for remote access.
 *
 * Since: 0.21.0
 * Returns: (transfer none): the bind address
 */
const gchar *
lc_config_get_bridge_bind_address(LcConfig *self);

/**
 * lc_config_get_bridge_path:
 * @self: an #LcConfig
 *
 * Returns the WSS upgrade path.  Defaults to "/api/v1/bridge".
 *
 * Since: 0.21.0
 * Returns: (transfer none): the path
 */
const gchar *
lc_config_get_bridge_path(LcConfig *self);

/**
 * lc_config_get_bridge_max_connections:
 * @self: an #LcConfig
 *
 * Returns the hard cap on concurrent bridge connections, or 0 for
 * unlimited (the default).
 *
 * Since: 0.21.0
 */
guint
lc_config_get_bridge_max_connections(LcConfig *self);

/**
 * lc_config_get_bridge_credentials_file:
 * @self: an #LcConfig
 *
 * Returns the path to the bridge credentials YAML file (same shape
 * as the api server's credentials file), with ~ expanded.  Keys in
 * this file must have @code{"bridge"} in their scope set to
 * authenticate a bridge connection.
 *
 * Since: 0.21.0
 * Returns: (transfer none) (nullable): the credentials file path
 */
const gchar *
lc_config_get_bridge_credentials_file(LcConfig *self);

/* ---- Heartbeat section ---- */

/**
 * lc_config_get_heartbeat_enabled:
 * @self: an #LcConfig
 *
 * Checks whether the heartbeat feature is enabled. The "heartbeat"
 * section must exist and have "enabled: true".
 *
 * Returns: %TRUE if the heartbeat is enabled
 */
gboolean
lc_config_get_heartbeat_enabled(LcConfig *self);

/**
 * lc_config_get_heartbeat_interval_seconds:
 * @self: an #LcConfig
 *
 * Returns the heartbeat interval in seconds. Defaults to 1800 (30
 * minutes) if not specified.
 *
 * Returns: the interval in seconds
 */
guint
lc_config_get_heartbeat_interval_seconds(LcConfig *self);

/**
 * lc_config_get_heartbeat_file:
 * @self: an #LcConfig
 *
 * Returns the heartbeat filename relative to the agent workspace.
 * Defaults to "HEARTBEAT.md".
 *
 * Returns: (transfer none): the filename string
 */
const gchar *
lc_config_get_heartbeat_file(LcConfig *self);

/**
 * lc_config_get_heartbeat_prompt:
 * @self: an #LcConfig
 *
 * Returns the heartbeat prompt template. The file contents are
 * appended to this prompt when the heartbeat fires.
 *
 * Returns: (transfer none): the prompt string
 */
const gchar *
lc_config_get_heartbeat_prompt(LcConfig *self);

/**
 * lc_config_get_heartbeat_suppress_ok:
 * @self: an #LcConfig
 *
 * Checks whether heartbeat responses starting with "HEARTBEAT_OK"
 * should be suppressed (logged but not forwarded to the output
 * channel). Defaults to %TRUE if not specified.
 *
 * Returns: %TRUE if HEARTBEAT_OK suppression is enabled
 */
gboolean
lc_config_get_heartbeat_suppress_ok(LcConfig *self);

/**
 * lc_config_get_heartbeat_output_channel:
 * @self: an #LcConfig
 *
 * Returns the output channel ID for heartbeat responses, or %NULL
 * if results should only be logged.
 *
 * Returns: (transfer none) (nullable): the channel ID
 */
const gchar *
lc_config_get_heartbeat_output_channel(LcConfig *self);

/**
 * lc_config_get_heartbeat_output_room:
 * @self: an #LcConfig
 *
 * Returns the output room for heartbeat responses, or %NULL.
 *
 * Returns: (transfer none) (nullable): the room ID
 */
const gchar *
lc_config_get_heartbeat_output_room(LcConfig *self);

/**
 * lc_config_get_heartbeat_output_thread:
 * @self: an #LcConfig
 *
 * Returns the output thread for heartbeat responses, or %NULL.
 *
 * Returns: (transfer none) (nullable): the thread ID
 */
const gchar *
lc_config_get_heartbeat_output_thread(LcConfig *self);

/**
 * lc_config_get_heartbeat_schedule:
 * @self: an #LcConfig
 *
 * Returns the per-heartbeat cron schedule, or %NULL if the heartbeat
 * uses a fixed interval instead.
 *
 * Returns: (transfer none) (nullable): the 5-field cron expression
 */
const gchar *
lc_config_get_heartbeat_schedule(LcConfig *self);

/**
 * lc_config_get_heartbeat_model:
 * @self: an #LcConfig
 *
 * Returns the per-heartbeat model override, or %NULL if the heartbeat
 * should use the global model configured in the AI section.
 *
 * Returns: (transfer none) (nullable): the model identifier
 */
const gchar *
lc_config_get_heartbeat_model(LcConfig *self);

/* ---- Smart routing configuration ---- */

/**
 * lc_config_get_routing_config:
 * @self: an #LcConfig
 *
 * Parses the "routing:" YAML section and returns the routing
 * configuration.  Returns %NULL if the routing section is absent.
 *
 * The result is cached after first parse and returned on subsequent
 * calls until the config is reloaded.
 *
 * Returns: (transfer none) (nullable): the routing config
 */
const LcRoutingConfig *
lc_config_get_routing_config(LcConfig *self);

/* ---- Guardian configuration ---- */

/**
 * lc_config_get_guardian_config:
 * @self: an #LcConfig
 *
 * Parses the "guardian:" YAML section and returns the guardian
 * configuration. Returns %NULL if the guardian section is absent.
 *
 * The result is cached after first parse and returned on subsequent
 * calls until the config is reloaded.
 *
 * Returns: (transfer none) (nullable): the guardian config
 */
const LcGuardianConfig *
lc_config_get_guardian_config(LcConfig *self);

/* ---- Per-room configuration ---- */

/**
 * lc_config_get_matrix_room_configs:
 * @self: an #LcConfig
 *
 * Parses the channels.matrix.rooms YAML sequence as an array of
 * room config objects. Each element must be a mapping with "room_id"
 * (required) and "model" (optional).
 *
 * Returns: (transfer none) (element-type LcRoomConfig) (nullable): a
 *   #GPtrArray of #LcRoomConfig, or %NULL if not configured
 */
GPtrArray *
lc_config_get_matrix_room_configs(LcConfig *self);

/* ---- Webhook endpoint configuration ---- */

/**
 * lc_config_get_webhook_endpoints:
 * @self: an #LcConfig
 *
 * Parses the channels.webhook.endpoints YAML sequence as an array of
 * webhook endpoint objects. Each element must be a mapping with "name",
 * "path", "target_channel", and "mode" (required), plus optional
 * "target_room", "shell_command", "prompt", and "credentials_file".
 *
 * Returns: (transfer none) (element-type LcWebhookEndpoint) (nullable):
 *   a #GPtrArray of #LcWebhookEndpoint, or %NULL if not configured
 */
GPtrArray *
lc_config_get_webhook_endpoints(LcConfig *self);

/* ---- Attachments configuration ---- */

/**
 * lc_config_get_attachments_config:
 * @self: an #LcConfig
 *
 * Retrieves the global attachments configuration parsed from the
 * top-level `attachments:` YAML mapping.  The returned object is
 * owned by the #LcConfig and must not be freed by the caller.
 *
 * Returns: (transfer none) (nullable): the configuration, or %NULL
 *   when no `attachments:` section is present
 */
const LcAttachmentsConfig *
lc_config_get_attachments_config(LcConfig *self);

/* ---- Audio configuration ---- */

const LcAudioConfig *
lc_config_get_audio_config(LcConfig *self);

const LcAudioConfig *
lc_config_get_channel_audio_config(LcConfig    *self,
                                   const gchar *channel_id);

LcAudioConfig *
lc_config_resolve_audio_config(LcConfig    *self,
                               const gchar *channel_id,
                               const gchar *room_id);

/* ---- Startup notify configuration ---- */

/**
 * LcStartupNotify:
 * @channel: target channel ID (e.g. "matrix")
 * @room: (nullable): target room ID
 * @thread: (nullable): target thread ID
 * @message: message body to send
 *
 * A single entry from the startup.notify list.  Owned by the
 * #LcConfig object; do not free directly.
 */
struct _LcStartupNotify {
    gchar *channel;
    gchar *room;
    gchar *thread;
    gchar *message;
};

/**
 * lc_config_get_startup_notify:
 * @self: an #LcConfig
 *
 * Returns the list of startup notifications parsed from the
 * "startup.notify" YAML sequence, or %NULL if none are configured.
 * The returned array is owned by the config object.
 *
 * Returns: (transfer none) (element-type LcStartupNotify) (nullable):
 *   array of #LcStartupNotify entries, or %NULL
 */
GPtrArray *
lc_config_get_startup_notify(LcConfig *self);

/*
 * Signals:
 *
 * "config-reloaded":
 *   void user_function(LcConfig *config,
 *                      gpointer  user_data);
 *
 *   Emitted after lc_config_reload() successfully re-parses the
 *   configuration file. Subscribers should re-read any values they
 *   care about via the normal getter API.
 */

/**
 * lc_config_get_audit_log_messages:
 * @self: an #LcConfig
 *
 * Returns whether inbound message bodies should be written to the
 * audit log detail field. Controlled by `audit.log_messages` in the
 * YAML config. Defaults to %FALSE when the key is absent.
 *
 * Returns: %TRUE if message bodies should be logged
 */
gboolean lc_config_get_audit_log_messages(LcConfig *self);

/**
 * lc_config_get_audit_log_responses:
 * @self: an #LcConfig
 *
 * Returns whether AI response bodies should be written to the
 * audit log detail field. Controlled by `audit.log_responses` in the
 * YAML config. Defaults to %FALSE when the key is absent.
 *
 * Returns: %TRUE if response bodies should be logged
 */
gboolean lc_config_get_audit_log_responses(LcConfig *self);

/**
 * lc_config_get_tts_strip_code_blocks:
 * @self: an #LcConfig
 *
 * Returns whether markdown code blocks should be stripped from TTS
 * text before synthesis. Fenced blocks (```...```) are replaced with
 * a brief spoken marker; inline backticks are removed. Controlled by
 * `audio.tts.strip_code_blocks` in the YAML config. Defaults to
 * %TRUE when the key is absent.
 *
 * Returns: %TRUE if code blocks should be stripped before TTS
 */
gboolean lc_config_get_tts_strip_code_blocks(LcConfig *self);

/* ---- Delivery queue (dead letter queue) ---- */

/*
 * VENTURE #802: nothing in libreclaw reads `delivery_queue`.  LcApp
 * never constructed an #LcDeliveryQueue, so no failed send was ever
 * retried, while the default config described a retry queue with
 * backoff.  The keys are gone from the documentation; these getters
 * remain only so the ABI does not change in a micro release.
 */

/**
 * lc_config_get_delivery_queue_max_retries:
 * @self: an #LcConfig
 *
 * Returns the maximum retry count for failed message deliveries.
 * Read from "delivery_queue.max_retries". Defaults to 5.
 *
 * Deprecated: 0.45.0: nothing reads `delivery_queue`; libreclaw does
 *   not retry failed sends (VENTURE #802).
 *
 * Returns: the max retry count
 */
guint lc_config_get_delivery_queue_max_retries(LcConfig *self);

/**
 * lc_config_get_delivery_queue_retry_base_seconds:
 * @self: an #LcConfig
 *
 * Returns the base delay (seconds) for exponential backoff retries.
 * Read from "delivery_queue.retry_base_seconds". Defaults to 30.
 *
 * Deprecated: 0.45.0: nothing reads `delivery_queue` (VENTURE #802).
 *
 * Returns: the base delay in seconds
 */
guint lc_config_get_delivery_queue_retry_base_seconds(LcConfig *self);

/**
 * lc_config_get_delivery_queue_ttl_hours:
 * @self: an #LcConfig
 *
 * Returns the TTL in hours after which dead-letter entries are pruned.
 * Read from "delivery_queue.ttl_hours". Defaults to 24.
 *
 * Deprecated: 0.45.0: nothing reads `delivery_queue` (VENTURE #802).
 *
 * Returns: the TTL in hours
 */
guint lc_config_get_delivery_queue_ttl_hours(LcConfig *self);

/* ---- Provider health ---- */

/**
 * lc_config_get_provider_health_failure_threshold:
 * @self: an #LcConfig
 *
 * Returns the number of consecutive failures before a provider is
 * marked UNHEALTHY. Read from "provider_health.failure_threshold".
 * Defaults to 5.
 *
 * Deprecated: 0.47.0: nothing reads `provider_health`; see `ai.fallbacks`
 *   for what a refused turn does (VENTURE #1002).
 *
 * Returns: the failure threshold
 */
guint lc_config_get_provider_health_failure_threshold(LcConfig *self);

/**
 * lc_config_get_provider_health_cooldown_seconds:
 * @self: an #LcConfig
 *
 * Returns the cooldown period in seconds after a provider goes
 * UNHEALTHY before it can be retried. Read from
 * "provider_health.cooldown_seconds". Defaults to 60.
 *
 * Deprecated: 0.47.0: nothing reads `provider_health` (VENTURE #1002).
 *
 * Returns: the cooldown in seconds
 */
guint lc_config_get_provider_health_cooldown_seconds(LcConfig *self);

/* ---- Session backpressure ---- */

/**
 * lc_config_get_session_max_queue_depth:
 * @self: an #LcConfig
 *
 * Returns the maximum message queue depth per session. 0 = unlimited.
 * Read from "session.max_queue_depth". Defaults to 0 (unlimited).
 *
 * Returns: the max queue depth
 */
guint lc_config_get_session_max_queue_depth(LcConfig *self);

/**
 * lc_config_get_session_queue_overflow:
 * @self: an #LcConfig
 *
 * Returns the queue overflow behavior ("reject" or "drop_oldest").
 * Read from "session.queue_overflow". Defaults to "reject".
 *
 * Returns: (transfer none): "reject" or "drop_oldest"
 */
const gchar * lc_config_get_session_queue_overflow(LcConfig *self);

/**
 * lc_config_get_session_max_wait_queue_depth:
 * @self: an #LcConfig
 *
 * How many channel messages may wait for a free session.
 * Read from "session.max_wait_queue_depth".  Defaults to 32.
 * An explicit 0 refuses every new waiter.  A negative or unparseable
 * value is rejected and the default is used.
 *
 * This is not "session.max_queue_depth".  That key is the per-session
 * message queue (lc_config_get_session_max_queue_depth()), where 0
 * means unlimited.
 *
 * Returns: the waiter-queue cap
 *
 * Since: 0.30.14
 */
guint lc_config_get_session_max_wait_queue_depth(LcConfig *self);

/**
 * lc_config_get_session_max_queue_wait_seconds:
 * @self: an #LcConfig
 *
 * How long a message may wait for a free session, in seconds.
 * Read from "session.max_queue_wait_seconds".  Defaults to 300.
 * An explicit 0 is no age limit.  A negative or unparseable value is
 * rejected and the default is used.
 *
 * Returns: the age limit in seconds
 *
 * Since: 0.30.14
 */
guint lc_config_get_session_max_queue_wait_seconds(LcConfig *self);

/**
 * lc_config_get_session_max_parked:
 * @self: an #LcConfig
 *
 * How many parked conversations to keep.  Read from
 * "session.max_parked".  Defaults to 0, which keeps all of them.
 * A negative or unparseable value is rejected and the default is used.
 *
 * Returns: the parked-conversation cap; 0 means unlimited
 *
 * Since: 0.30.14
 */
guint lc_config_get_session_max_parked(LcConfig *self);

/**
 * lc_config_get_session_fork_history:
 * @self: an #LcConfig
 *
 * How many per-turn records each session keeps for native forks.  Read
 * from "session.fork_history".  Defaults to 200
 * (%LC_SESSION_FORK_HISTORY_DEFAULT).  0 records nothing, so every fork
 * is answered "no_record".  A negative or unparseable value is rejected
 * and the default is used.
 *
 * Returns: the per-session record bound
 *
 * Since: 0.31.0
 */
guint lc_config_get_session_fork_history(LcConfig *self);

/* ---- Loop detection ---- */

/**
 * lc_config_get_loop_detection_window_seconds:
 * @self: an #LcConfig
 *
 * Returns the sliding window size in seconds for duplicate message
 * detection. Read from "loop_detection.window_seconds". Defaults
 * to 60.
 *
 * Deprecated: 0.47.0: nothing reads `loop_detection` (VENTURE #1002).
 *
 * Returns: the window in seconds
 */
guint lc_config_get_loop_detection_window_seconds(LcConfig *self);

/**
 * lc_config_get_loop_detection_max_duplicates:
 * @self: an #LcConfig
 *
 * Returns the maximum number of duplicate messages allowed within
 * the detection window before triggering. Read from
 * "loop_detection.max_duplicates". Defaults to 3.
 *
 * Deprecated: 0.47.0: nothing reads `loop_detection` (VENTURE #1002).
 *
 * Returns: the max duplicate count
 */
guint lc_config_get_loop_detection_max_duplicates(LcConfig *self);

/* ---- Cron overlap prevention ---- */

/**
 * lc_config_get_cron_default_max_concurrent:
 * @self: an #LcConfig
 *
 * Returns the default max_concurrent value for cron jobs that don't
 * specify their own. Read from "cron.default_max_concurrent".
 * Defaults to 1 (no overlap). Use 0 for unlimited.
 *
 * Deprecated: 0.47.0: `cron` is a list of jobs, so it has no member of
 *   its own to read; `max_concurrent` on a job is what applies, through
 *   lc_cron_job_get_max_concurrent() (VENTURE #1002).
 *
 * Returns: the default max concurrent
 */
guint lc_config_get_cron_default_max_concurrent(LcConfig *self);

/* ---- OTel section ---- */

/**
 * lc_config_get_otel_enabled:
 * @self: an #LcConfig
 *
 * Returns: %TRUE if the OTel exporter is enabled ("otel.enabled: true")
 */
gboolean lc_config_get_otel_enabled(LcConfig *self);

/**
 * lc_config_get_otel_endpoint:
 * @self: an #LcConfig
 *
 * Returns the OTLP/HTTP collector endpoint. Defaults to
 * "http://localhost:4318".
 *
 * Returns: (transfer none): the endpoint string
 */
const gchar *lc_config_get_otel_endpoint(LcConfig *self);

/**
 * lc_config_get_otel_service_name:
 * @self: an #LcConfig
 *
 * Returns the OTel service.name resource attribute. Defaults to
 * "libreclaw".
 *
 * Returns: (transfer none): the service name string
 */
const gchar *lc_config_get_otel_service_name(LcConfig *self);

/* ---- Podomation section ---- */

/**
 * lc_config_get_podomation_enabled:
 * @self: an #LcConfig
 *
 * Returns: %TRUE if the podomation integration is enabled
 */
gboolean lc_config_get_podomation_enabled(LcConfig *self);

/**
 * lc_config_get_podomation_config_yaml:
 * @self: an #LcConfig
 *
 * Extracts the "podomation.config" mapping from the parsed config
 * and serializes it back to a YAML string suitable for passing to
 * pod_config_load_from_string(). The caller must free the result.
 *
 * Returns: (transfer full) (nullable): the serialized YAML, or
 *   %NULL if no "config" sub-mapping exists under "podomation"
 */
gchar *lc_config_get_podomation_config_yaml(LcConfig *self);

/**
 * lc_config_get_podomation_dsl:
 * @self: an #LcConfig
 *
 * Returns inline DSL text to parse directly into the podomation engine.
 *
 * Returns: (nullable): the DSL text, or %NULL if not set
 */
const gchar *lc_config_get_podomation_dsl(LcConfig *self);

/**
 * lc_config_get_podomation_unfiltered_passes:
 * @self: an #LcConfig
 *
 * podomation.message_rules.on_unfiltered: what becomes of a message or a
 * reply whose rules did not all run to their end -- one failed, could not be
 * run or was not done in time, or the engine was stopped or reloaded.
 * "block" holds it back and is the default, "pass" lets it through.  Any
 * other value is refused when the file is read.
 *
 * Returns: %TRUE for "pass"
 *
 * Since: 0.54.0
 */
gboolean lc_config_get_podomation_unfiltered_passes(LcConfig *self);

/**
 * lc_config_get_podomation_deadline:
 * @self: an #LcConfig
 *
 * podomation.message_rules.deadline_seconds: how long a message or a reply
 * waits for its rules, 1 to 600 seconds and 30 by default.  Any other value
 * is refused when the file is read.
 *
 * Returns: the seconds
 *
 * Since: 0.54.0
 */
guint lc_config_get_podomation_deadline(LcConfig *self);

/* ---- MCP session provisioning (Since 0.25.0) ---- */

/**
 * lc_config_get_mcp_provisioning_enabled:
 * @self: an #LcConfig
 *
 * Returns `mcp.session_provisioning.enabled`.  Defaults to %FALSE:
 * enabling it hands every spawned session a live credential for the
 * running daemon, which should be a deliberate act.
 *
 * Returns: %TRUE when per-session MCP provisioning is on
 *
 * Since: 0.25.0
 */
gboolean
lc_config_get_mcp_provisioning_enabled(LcConfig *self);

/**
 * lc_config_get_mcp_provisioning_command:
 * @self: an #LcConfig
 *
 * Returns `mcp.session_provisioning.command`.
 *
 * Returns: (transfer full) (nullable): the executable, or %NULL for the
 *   default `libreclaw-mcp-server`
 *
 * Since: 0.25.0
 */
gchar *
lc_config_get_mcp_provisioning_command(LcConfig *self);

/**
 * lc_config_get_mcp_provisioning_api_url:
 * @self: an #LcConfig
 *
 * Returns `mcp.session_provisioning.api_url`.
 *
 * Returns: (transfer full) (nullable): the URL, or %NULL to derive it
 *   from the port the API server actually bound
 *
 * Since: 0.25.0
 */
gchar *
lc_config_get_mcp_provisioning_api_url(LcConfig *self);

/**
 * lc_config_get_mcp_provisioning_allow:
 * @self: an #LcConfig
 *
 * Returns `mcp.session_provisioning.allow` -- the value passed to the
 * spawned server's `--allow` flag.
 *
 * Returns: (transfer full) (nullable): a CSV list, or %NULL to leave the
 *   server on its default read-only policy
 *
 * Since: 0.25.0
 */
gchar *
lc_config_get_mcp_provisioning_allow(LcConfig *self);

/**
 * lc_config_get_mcp_provisioning_ttl:
 * @self: an #LcConfig
 *
 * Returns `mcp.session_provisioning.ttl_seconds`.
 *
 * Returns: the lifetime of minted keys in seconds, or 0 for no expiry
 *
 * Since: 0.25.0
 */
gint64
lc_config_get_mcp_provisioning_ttl(LcConfig *self);

G_END_DECLS
