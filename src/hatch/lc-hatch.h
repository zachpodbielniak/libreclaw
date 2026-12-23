/*
 * lc-hatch.h - Library API for libreclaw workspace hatching
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The hatch library API exposes libreclaw's workspace scaffolding
 * wizard as a set of programmatic functions.  The CLI `libreclaw
 * hatch` subcommand is an interactive frontend; hosts embedding
 * libreclaw (for example, cmacs via cmacs-libreclaw-hatch.el) drive
 * the same scaffolding logic via this API and build their own UI on
 * top.
 *
 * Usage:
 *
 *   g_autoptr(LcHatchContext) ctx = lc_hatch_context_new("/home/me/.libreclaw");
 *   lc_hatch_set_workspace_name(ctx, "my-bot", NULL);
 *   lc_hatch_set_identity(ctx, "/home/me/SOUL.md", NULL);
 *   lc_hatch_set_ai_provider(ctx, LC_HATCH_AI_CLAUDE, NULL);
 *   lc_hatch_add_matrix_channel(ctx, "https://matrix.example.com",
 *                               "@bot:example.com",
 *                               "syt_...", NULL);
 *   g_autofree gchar *yaml = lc_hatch_preview(ctx, NULL);
 *   lc_hatch_finalize(ctx, FALSE, NULL);
 *
 * The context is NOT a long-lived object; it is a scratchpad that
 * collects configuration choices and emits a YAML file + directory
 * tree on finalize.  Destroy it when done.
 *
 * Since: 0.18.0
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LcHatchAiKind:
 * @LC_HATCH_AI_CLAUDE: use Claude (anthropic) as the AI provider
 * @LC_HATCH_AI_OPENAI: use OpenAI as the AI provider
 * @LC_HATCH_AI_BOTH: configure both providers with smart routing
 *
 * Which AI provider(s) the hatched workspace is wired up to use.
 *
 * Since: 0.18.0
 */
typedef enum {
    LC_HATCH_AI_CLAUDE = 0,
    LC_HATCH_AI_OPENAI = 1,
    LC_HATCH_AI_BOTH   = 2
} LcHatchAiKind;

#define LC_TYPE_HATCH_CONTEXT (lc_hatch_context_get_type())

G_DECLARE_FINAL_TYPE(LcHatchContext, lc_hatch_context,
                     LC, HATCH_CONTEXT, GObject)

/**
 * lc_hatch_context_new:
 * @workspace_dir: (not nullable): absolute path where the workspace
 *   will be created.  Parent directory must exist; the workspace
 *   directory itself will be created on finalize if it does not
 *   already exist.
 *
 * Creates a new hatch context.  The context collects configuration
 * choices and writes them out to disk when lc_hatch_finalize() is
 * called.  Until finalize runs, nothing touches the filesystem —
 * preview and validation are all in-memory.
 *
 * Returns: (transfer full): a new #LcHatchContext
 *
 * Since: 0.18.0
 */
LcHatchContext *
lc_hatch_context_new(const gchar *workspace_dir);

/**
 * lc_hatch_set_workspace_name:
 * @self: an #LcHatchContext
 * @name: (not nullable): a short descriptive name for the workspace
 *   (used in systemd unit names, bot presence strings, log prefixes)
 * @error: (out) (optional): return location for a #GError
 *
 * Validates and stores the workspace name.  Names must be non-empty
 * and match `^[a-zA-Z][a-zA-Z0-9_-]*$`.
 *
 * Returns: %TRUE on success, %FALSE on validation error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_set_workspace_name(LcHatchContext *self,
                            const gchar    *name,
                            GError        **error);

/**
 * lc_hatch_set_identity:
 * @self: an #LcHatchContext
 * @soul_md_path: (not nullable): absolute path to a SOUL.md identity
 *   file.  The file will be copied into the workspace on finalize.
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE on success, %FALSE if the path does not exist or is
 *   not readable
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_set_identity(LcHatchContext *self,
                      const gchar    *soul_md_path,
                      GError        **error);

/**
 * lc_hatch_set_ai_provider:
 * @self: an #LcHatchContext
 * @kind: which provider to configure
 * @error: (out) (optional): return location for a #GError
 *
 * Sets the AI provider selection for the hatched workspace.  This
 * determines which provider blocks are emitted into the config YAML.
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_set_ai_provider(LcHatchContext *self,
                         LcHatchAiKind   kind,
                         GError        **error);

/**
 * lc_hatch_add_matrix_channel:
 * @self: an #LcHatchContext
 * @homeserver: (not nullable): homeserver base URL, for example
 *   `https://matrix.example.com`
 * @user_id: (not nullable): fully-qualified Matrix user ID of the
 *   bot, for example `@bot:example.com`
 * @access_token: (not nullable): Matrix access token (use
 *   `${auth-source:matrix:@bot:example.com}` for auth-source rather
 *   than a raw token)
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_add_matrix_channel(LcHatchContext *self,
                            const gchar    *homeserver,
                            const gchar    *user_id,
                            const gchar    *access_token,
                            GError        **error);

/**
 * lc_hatch_add_local_channel:
 * @self: an #LcHatchContext
 * @prompt: (nullable): prompt string for the local stdin/stdout
 *   channel, or %NULL for the default `libreclaw> `
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_add_local_channel(LcHatchContext *self,
                           const gchar    *prompt,
                           GError        **error);

/**
 * lc_hatch_add_cmacs_channel:
 * @self: an #LcHatchContext
 * @error: (out) (optional): return location for a #GError
 *
 * Adds a cmacs (in-process Emacs-native) channel to the hatched
 * workspace.  Takes no parameters — the channel is driven entirely
 * by the Emacs host at runtime via
 * lc_cmacs_channel_inject_message() and a response callback.
 * This is the recommended channel kind for workspaces running
 * inside cmacs.
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_add_cmacs_channel(LcHatchContext *self, GError **error);

/**
 * lc_hatch_add_clawtilla_channel:
 * @self: an #LcHatchContext
 * @socket_path: the clawtilla daemon's agent socket
 * @agent_id: this agent's id, as clawtilla knows it
 * @token_file: (nullable): file holding the shared secret
 * @error: (out) (optional): return location for a #GError
 *
 * Adds a clawtilla channel, joining this agent to a fleet run by a
 * clawtilla daemon.
 *
 * The token is referenced by file rather than given inline so it does not
 * end up in config.yaml, which gets copied around and pasted into bug
 * reports.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.26.0
 */
gboolean
lc_hatch_add_clawtilla_channel(LcHatchContext *self,
                               const gchar    *socket_path,
                               const gchar    *agent_id,
                               const gchar    *token_file,
                               GError        **error);

/**
 * lc_hatch_add_email_channel:
 * @self: an #LcHatchContext
 * @imap_host: (not nullable): IMAP server hostname
 * @smtp_host: (not nullable): SMTP server hostname
 * @username: (not nullable): account username
 * @password: (not nullable): account password (prefer
 *   `${auth-source:...}` indirection)
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_add_email_channel(LcHatchContext *self,
                           const gchar    *imap_host,
                           const gchar    *smtp_host,
                           const gchar    *username,
                           const gchar    *password,
                           GError        **error);

/**
 * lc_hatch_add_webhook_channel:
 * @self: an #LcHatchContext
 * @port: TCP port to listen on
 * @path_prefix: (not nullable): HTTP path prefix (for example
 *   `/libreclaw/webhooks`)
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_add_webhook_channel(LcHatchContext *self,
                             guint           port,
                             const gchar    *path_prefix,
                             GError        **error);

/**
 * lc_hatch_enable_podomation:
 * @self: an #LcHatchContext
 * @dsl: (nullable): inline podomation DSL to include in the config,
 *   or %NULL to enable podomation with no pods
 * @error: (out) (optional): return location for a #GError
 *
 * Enables podomation in the hatched workspace and optionally seeds
 * it with a DSL block.
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_enable_podomation(LcHatchContext *self,
                           const gchar    *dsl,
                           GError        **error);

/**
 * lc_hatch_enable_audit_log:
 * @self: an #LcHatchContext
 * @db_path: (nullable): absolute path to the audit sqlite database,
 *   or %NULL to use `<workspace_dir>/audit.sqlite`
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_enable_audit_log(LcHatchContext *self,
                          const gchar    *db_path,
                          GError        **error);

/**
 * lc_hatch_include_emacs_preamble:
 * @self: an #LcHatchContext
 * @error: (out) (optional): return location for a #GError
 *
 * Flags the hatch context to include a cmacs / Emacs channel
 * response-formatting preamble in the hatched workspace.
 *
 * On lc_hatch_finalize() this writes a
 * `CMACS_EMACS_CHANNEL.md` file into the workspace directory
 * and adds it to the generated YAML's
 * `agent.identity_files` list.  Libreclaw then loads the file
 * as part of its agent context, so the AI session sees the
 * preamble as part of the system prompt from the first turn.
 *
 * The preamble tells the AI that its responses are rendered in
 * an Emacs org-mode buffer — specifically that it should start
 * headings at `***` (third level) because the buffer reserves
 * `*` and `**` for structural organization, and that full
 * org-mode markup (source blocks, links, lists, tables) is
 * available and rendered inline.
 *
 * Additive with lc_hatch_set_identity(): if the user also
 * provides their own SOUL.md, both files are listed in
 * `agent.identity_files` and libreclaw loads both.
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_include_emacs_preamble(LcHatchContext *self, GError **error);

/**
 * lc_hatch_preview:
 * @self: an #LcHatchContext
 * @error: (out) (optional): return location for a #GError
 *
 * Serializes the current hatch configuration to a YAML string
 * without touching the filesystem.  Use this to show the user what
 * finalize will produce.
 *
 * Returns: (transfer full) (nullable): a newly-allocated YAML string,
 *   free with g_free().  Returns %NULL on error.
 *
 * Since: 0.18.0
 */
gchar *
lc_hatch_preview(LcHatchContext *self, GError **error);

/**
 * lc_hatch_finalize:
 * @self: an #LcHatchContext
 * @overwrite: if %TRUE, overwrite an existing `config.yaml` in the
 *   workspace directory; if %FALSE, refuse to overwrite and return
 *   an error
 * @error: (out) (optional): return location for a #GError
 *
 * Creates the workspace directory tree and writes `config.yaml` (mode
 * 0600, whatever the file it replaces had, since it may hold access
 * tokens; and named in the generated `.gitignore`; Since 0.47.0),
 * plus any identity files, systemd unit, and `.gitignore`.  This is
 * the only function in the API that touches the filesystem.
 *
 * Returns: %TRUE on success, %FALSE on error
 *
 * Since: 0.18.0
 */
gboolean
lc_hatch_finalize(LcHatchContext *self,
                  gboolean        overwrite,
                  GError        **error);

/**
 * lc_hatch_context_get_workspace_dir:
 * @self: an #LcHatchContext
 *
 * Returns: (transfer none) (nullable): the workspace directory path
 *
 * Since: 0.18.0
 */
const gchar *
lc_hatch_context_get_workspace_dir(LcHatchContext *self);

/**
 * lc_hatch_context_get_config_path:
 * @self: an #LcHatchContext
 *
 * Returns: (transfer full) (nullable): the full path to the
 *   `config.yaml` that finalize would write.  Free with g_free().
 *
 * Since: 0.18.0
 */
gchar *
lc_hatch_context_get_config_path(LcHatchContext *self);

/* ------------------------------------------------------------------ */
/* AI-guided scaffolding (Since 0.24.0)                                */
/* ------------------------------------------------------------------ */
/*
 * Until 0.24.0 there were two unconnected hatches: this library API,
 * which collects choices and emits config.yaml, and the CLI's AI REPL,
 * which did not use LcHatchContext at all.  The REPL half now lives
 * here so the CLI, cmacs, and the dashboard can all drive it, and the
 * CLI is a thin frontend over it.
 */

/**
 * lc_hatch_build_skill_prompt:
 * @skills_dir: (not nullable): directory the skill file should be
 *   written into
 * @description: (nullable): what the skill should do, in the user's
 *   words.  When %NULL the AI asks for it.
 *
 * Builds the scaffolding prompt for a single SKILL.md, describing the
 * exact YAML frontmatter contract that #LcSkill parses so the generated
 * file loads without hand-editing.
 *
 * Returns: (transfer full): the prompt to send as the first turn
 *
 * Since: 0.24.0
 */
gchar *
lc_hatch_build_skill_prompt(const gchar *skills_dir,
                            const gchar *description);

/**
 * lc_hatch_run_repl:
 * @client: (not nullable) (type gpointer): an `AiCliClient` to drive
 * @workdir: (not nullable): directory the AI writes into; the process
 *   CWD is changed to it for the duration
 * @initial_prompt: (not nullable): the first turn
 * @error: return location for a #GError
 *
 * Runs an interactive scaffolding conversation on stdin/stdout: sends
 * @initial_prompt, prints the reply, then loops reading user turns
 * until EOF or "exit"/"quit".  The AI writes files itself using its own
 * tools — this function never parses the response.
 *
 * Returns: %TRUE if the session ended normally.
 *
 * Since: 0.24.0
 */
gboolean
lc_hatch_run_repl(gpointer      client,
                  const gchar  *workdir,
                  const gchar  *initial_prompt,
                  GError      **error);

G_END_DECLS
