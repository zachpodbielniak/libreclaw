/*
 * lc-hatch.c - Library API for libreclaw workspace hatching
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Implementation of the programmatic hatch wizard.  See lc-hatch.h
 * for the API contract.
 *
 * Since 0.24.0 the AI-guided REPL half lives here too, so the CLI,
 * cmacs, and the dashboard all drive the same scaffolding path instead
 * of the CLI keeping a private copy.
 */

#include "libreclaw.h"
#include "hatch/lc-hatch.h"

#include <errno.h>
#include <json-glib/json-glib.h>
#include <stdio.h>
#include <string.h>

#include <glib/gstdio.h>

/* ------------------------------------------------------------------ */
/* Channel descriptors (private)                                       */
/* ------------------------------------------------------------------ */

typedef enum {
    HATCH_CHAN_MATRIX,
    HATCH_CHAN_LOCAL,
    HATCH_CHAN_CMACS,
    HATCH_CHAN_CLAWTILLA,
    HATCH_CHAN_EMAIL,
    HATCH_CHAN_WEBHOOK
} HatchChanKind;

typedef struct {
    HatchChanKind  kind;

    /* Matrix */
    gchar         *homeserver;
    gchar         *user_id;
    gchar         *access_token;

    /* Local */
    gchar         *prompt;

    /* Email */
    gchar         *imap_host;
    gchar         *smtp_host;
    gchar         *username;
    gchar         *password;

    /* Clawtilla */
    gchar         *socket_path;
    gchar         *agent_id;
    gchar         *token_file;

    /* Webhook */
    guint          port;
    gchar         *path_prefix;
} HatchChan;

static void
hatch_chan_free(HatchChan *c)
{
    if (c == NULL)
        return;
    g_free(c->homeserver);
    g_free(c->user_id);
    g_free(c->access_token);
    g_free(c->prompt);
    g_free(c->imap_host);
    g_free(c->smtp_host);
    g_free(c->username);
    g_free(c->password);
    g_free(c->path_prefix);
    g_free(c->socket_path);
    g_free(c->agent_id);
    g_free(c->token_file);
    g_free(c);
}

/* ------------------------------------------------------------------ */
/* LcHatchContext                                                      */
/* ------------------------------------------------------------------ */

struct _LcHatchContext {
    GObject       parent_instance;

    gchar        *workspace_dir;   /* absolute path */
    gchar        *name;             /* workspace name (validated) */
    gchar        *identity_path;    /* source SOUL.md to copy in */
    LcHatchAiKind ai_kind;
    gboolean      ai_set;
    GPtrArray    *channels;         /* HatchChan*, owned */

    gboolean      podomation_enabled;
    gchar        *podomation_dsl;

    gboolean      audit_enabled;
    gchar        *audit_db_path;

    /* Since 0.18.0: when TRUE, lc_hatch_finalize() writes a
     * CMACS_EMACS_CHANNEL.md file next to config.yaml and
     * references it in agent.identity_files so the embedded
     * libreclaw agent knows its output is rendered in an
     * Emacs org-mode buffer. */
    gboolean      emacs_preamble;
};

G_DEFINE_FINAL_TYPE(LcHatchContext, lc_hatch_context, G_TYPE_OBJECT)

static void
lc_hatch_context_finalize(GObject *object)
{
    LcHatchContext *self = LC_HATCH_CONTEXT(object);

    g_free(self->workspace_dir);
    g_free(self->name);
    g_free(self->identity_path);
    g_clear_pointer(&self->channels, g_ptr_array_unref);
    g_free(self->podomation_dsl);
    g_free(self->audit_db_path);

    G_OBJECT_CLASS(lc_hatch_context_parent_class)->finalize(object);
}

static void
lc_hatch_context_class_init(LcHatchContextClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_hatch_context_finalize;
}

static void
lc_hatch_context_init(LcHatchContext *self)
{
    self->workspace_dir      = NULL;
    self->name               = NULL;
    self->identity_path      = NULL;
    self->ai_kind            = LC_HATCH_AI_CLAUDE;
    self->ai_set             = FALSE;
    self->channels           = g_ptr_array_new_with_free_func(
                                    (GDestroyNotify)hatch_chan_free);
    self->podomation_enabled = FALSE;
    self->podomation_dsl     = NULL;
    self->audit_enabled      = FALSE;
    self->audit_db_path      = NULL;
    self->emacs_preamble     = FALSE;
}

/* ------------------------------------------------------------------ */
/* Constructor                                                         */
/* ------------------------------------------------------------------ */

LcHatchContext *
lc_hatch_context_new(const gchar *workspace_dir)
{
    LcHatchContext *self;

    g_return_val_if_fail(workspace_dir != NULL, NULL);
    g_return_val_if_fail(workspace_dir[0] != '\0', NULL);

    self = g_object_new(LC_TYPE_HATCH_CONTEXT, NULL);
    self->workspace_dir = g_strdup(workspace_dir);
    return self;
}

/* ------------------------------------------------------------------ */
/* Configurators                                                       */
/* ------------------------------------------------------------------ */

static gboolean
validate_name(const gchar *name)
{
    const gchar *p;

    if (name == NULL || name[0] == '\0')
        return FALSE;
    if (!g_ascii_isalpha(name[0]))
        return FALSE;
    for (p = name + 1; *p; p++) {
        if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
            return FALSE;
    }
    return TRUE;
}

gboolean
lc_hatch_set_workspace_name(LcHatchContext *self,
                            const gchar    *name,
                            GError        **error)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);

    if (!validate_name(name)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Invalid workspace name: must match "
                    "^[a-zA-Z][a-zA-Z0-9_-]*$ (got: %s)",
                    name ? name : "(null)");
        return FALSE;
    }

    g_free(self->name);
    self->name = g_strdup(name);
    return TRUE;
}

gboolean
lc_hatch_set_identity(LcHatchContext *self,
                      const gchar    *soul_md_path,
                      GError        **error)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    g_return_val_if_fail(soul_md_path != NULL, FALSE);

    if (!g_file_test(soul_md_path, G_FILE_TEST_EXISTS |
                                    G_FILE_TEST_IS_REGULAR)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Identity file does not exist or is not a "
                    "regular file: %s", soul_md_path);
        return FALSE;
    }

    g_free(self->identity_path);
    self->identity_path = g_strdup(soul_md_path);
    return TRUE;
}

gboolean
lc_hatch_set_ai_provider(LcHatchContext *self,
                         LcHatchAiKind   kind,
                         GError        **error)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);

    if (kind != LC_HATCH_AI_CLAUDE &&
        kind != LC_HATCH_AI_OPENAI &&
        kind != LC_HATCH_AI_BOTH) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Unknown AI provider kind: %d", (int)kind);
        return FALSE;
    }

    self->ai_kind = kind;
    self->ai_set  = TRUE;
    return TRUE;
}

gboolean
lc_hatch_add_matrix_channel(LcHatchContext *self,
                            const gchar    *homeserver,
                            const gchar    *user_id,
                            const gchar    *access_token,
                            GError        **error)
{
    HatchChan *c;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    g_return_val_if_fail(homeserver != NULL, FALSE);
    g_return_val_if_fail(user_id != NULL, FALSE);
    g_return_val_if_fail(access_token != NULL, FALSE);

    if (!g_str_has_prefix(homeserver, "http://") &&
        !g_str_has_prefix(homeserver, "https://")) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Matrix homeserver must start with http:// or "
                    "https:// (got: %s)", homeserver);
        return FALSE;
    }

    if (user_id[0] != '@') {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Matrix user_id must start with '@' "
                    "(got: %s)", user_id);
        return FALSE;
    }

    c = g_new0(HatchChan, 1);
    c->kind         = HATCH_CHAN_MATRIX;
    c->homeserver   = g_strdup(homeserver);
    c->user_id      = g_strdup(user_id);
    c->access_token = g_strdup(access_token);
    g_ptr_array_add(self->channels, c);
    return TRUE;
}

gboolean
lc_hatch_add_local_channel(LcHatchContext *self,
                           const gchar    *prompt,
                           GError        **error)
{
    HatchChan *c;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    (void)error;

    c = g_new0(HatchChan, 1);
    c->kind   = HATCH_CHAN_LOCAL;
    c->prompt = g_strdup(prompt != NULL ? prompt : "libreclaw> ");
    g_ptr_array_add(self->channels, c);
    return TRUE;
}

gboolean
lc_hatch_add_cmacs_channel(LcHatchContext *self, GError **error)
{
    HatchChan *c;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    (void)error;

    c = g_new0(HatchChan, 1);
    c->kind = HATCH_CHAN_CMACS;
    g_ptr_array_add(self->channels, c);
    return TRUE;
}

gboolean
lc_hatch_add_clawtilla_channel(LcHatchContext *self,
                               const gchar    *socket_path,
                               const gchar    *agent_id,
                               const gchar    *token_file,
                               GError        **error)
{
    HatchChan *c;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);

    if (socket_path == NULL || agent_id == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "a clawtilla channel needs both a socket path "
                            "and an agent id");
        return FALSE;
    }

    c = g_new0(HatchChan, 1);
    c->kind = HATCH_CHAN_CLAWTILLA;
    c->socket_path = g_strdup(socket_path);
    c->agent_id = g_strdup(agent_id);
    c->token_file = g_strdup(token_file);
    g_ptr_array_add(self->channels, c);

    return TRUE;
}

gboolean
lc_hatch_add_email_channel(LcHatchContext *self,
                           const gchar    *imap_host,
                           const gchar    *smtp_host,
                           const gchar    *username,
                           const gchar    *password,
                           GError        **error)
{
    HatchChan *c;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    g_return_val_if_fail(imap_host != NULL && imap_host[0] != '\0', FALSE);
    g_return_val_if_fail(smtp_host != NULL && smtp_host[0] != '\0', FALSE);
    g_return_val_if_fail(username != NULL && username[0] != '\0', FALSE);
    g_return_val_if_fail(password != NULL, FALSE);
    (void)error;

    c = g_new0(HatchChan, 1);
    c->kind      = HATCH_CHAN_EMAIL;
    c->imap_host = g_strdup(imap_host);
    c->smtp_host = g_strdup(smtp_host);
    c->username  = g_strdup(username);
    c->password  = g_strdup(password);
    g_ptr_array_add(self->channels, c);
    return TRUE;
}

gboolean
lc_hatch_add_webhook_channel(LcHatchContext *self,
                             guint           port,
                             const gchar    *path_prefix,
                             GError        **error)
{
    HatchChan *c;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    g_return_val_if_fail(path_prefix != NULL, FALSE);

    if (port == 0 || port > 65535) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Webhook port out of range: %u", port);
        return FALSE;
    }

    c = g_new0(HatchChan, 1);
    c->kind        = HATCH_CHAN_WEBHOOK;
    c->port        = port;
    c->path_prefix = g_strdup(path_prefix);
    g_ptr_array_add(self->channels, c);
    return TRUE;
}

gboolean
lc_hatch_enable_podomation(LcHatchContext *self,
                           const gchar    *dsl,
                           GError        **error)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    (void)error;

    self->podomation_enabled = TRUE;
    g_free(self->podomation_dsl);
    self->podomation_dsl = dsl != NULL ? g_strdup(dsl) : NULL;
    return TRUE;
}

gboolean
lc_hatch_enable_audit_log(LcHatchContext *self,
                          const gchar    *db_path,
                          GError        **error)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    (void)error;

    self->audit_enabled = TRUE;
    g_free(self->audit_db_path);
    self->audit_db_path = db_path != NULL ? g_strdup(db_path) : NULL;
    return TRUE;
}

/*
 * Static preamble text.  Written verbatim to
 * <workspace>/CMACS_EMACS_CHANNEL.md on finalize when
 * emacs_preamble is set.  libreclaw loads this file as part of
 * the agent context (via agent.identity_files) so the AI sees
 * it as part of the system prompt from the first turn.
 *
 * The content explains the cmacs buffer layout and directs the
 * AI to emit org-mode markup with headings at level 3 or deeper
 * so it doesn't collide with the buffer's own `*` / `**` layout.
 */
static const char EMACS_PREAMBLE_MD[] =
"# cmacs Emacs channel — response rendering notes\n"
"\n"
"You are answering a user through the cmacs-libreclaw chat\n"
"integration.  Your responses are rendered as org-mode content\n"
"inside an Emacs buffer.  Each message is placed as the body of\n"
"a level-2 heading:\n"
"\n"
"```\n"
"* Messages\n"
"** 2026-04-15 14:30:12  user\n"
"   <user's message here>\n"
"** 2026-04-15 14:30:18  <your-agent-name>\n"
"   <your response body is inserted here>\n"
"```\n"
"\n"
"The buffer also has a `* Compose` section below the messages\n"
"where the user types their next input.\n"
"\n"
"## Heading levels — important\n"
"\n"
"The buffer reserves these heading levels for structural layout:\n"
"\n"
"- `*`  (level 1) — top-level sections (`* Messages`, `* Compose`)\n"
"- `**` (level 2) — individual message headings\n"
"\n"
"If you want to use headings in your response, **start at `***`\n"
"(level 3) or deeper**.  Never emit `*` or `**` headings in a\n"
"response body — they would break the buffer's structural\n"
"parsing and org-mode would re-file parts of your message under\n"
"the wrong section.\n"
"\n"
"Example: if you're giving a multi-section answer, use:\n"
"\n"
"```\n"
"*** Section one\n"
"...content...\n"
"\n"
"*** Section two\n"
"...content...\n"
"\n"
"**** Sub-section under section two\n"
"...content...\n"
"```\n"
"\n"
"## Org-mode formatting you can use\n"
"\n"
"Full org markup is rendered inline in the buffer:\n"
"\n"
"- `*bold*`, `/italic/`, `=verbatim=`, `~code~`, `+strikethrough+`\n"
"- Lists with `-`, `+`, or `1.`\n"
"- Checkboxes: `- [ ]` / `- [X]`\n"
"- Source blocks with syntax highlighting:\n"
"  ```\n"
"  #+begin_src c\n"
"  int main (void) { return 0; }\n"
"  #+end_src\n"
"  ```\n"
"  Always name the language (`c`, `elisp`, `python`, `bash`,\n"
"  `rust`, `sh`, `yaml`, `json`, `sql`, `haskell`, `perl`,\n"
"  `x86asm`, …).  Inline code via `~code~` or `=verbatim=`.\n"
"- Block quotes: `#+begin_quote ... #+end_quote`\n"
"- Examples/output: `#+begin_example ... #+end_example`\n"
"- File links: `[[file:/absolute/path][description]]`\n"
"- Web links: `[[https://example.com][description]]`\n"
"- Internal links to headings: `[[*Section one]]`\n"
"- Tables: standard `|` syntax; org realigns them on save\n"
"\n"
"## Style\n"
"\n"
"- Keep lines ≤ 80 characters so the buffer wraps cleanly.\n"
"- Prefer org-mode formatting over plain markdown — most of the\n"
"  overlap works in both, but org-specific forms render better\n"
"  inside Emacs.\n"
"- Avoid trailing whitespace on heading lines; org is strict.\n"
"- Put code in `#+begin_src` blocks, not indented prose —\n"
"  indented prose gets parsed as a fixed-width example block.\n"
"- When referencing files the user has open, use absolute paths\n"
"  in `[[file:...]]` links so they click through in the buffer.\n"
"\n"
"## Bridge-tunnelled MCP tools\n"
"\n"
"cmacs connects back to libreclaw over a *bridge*: a WebSocket\n"
"carrier that tunnels one or more MCP tool hosts (cmacs's own MCP\n"
"socket, plus any sub-process servers it fronts).  More than one\n"
"bridge can be connected at once, so every message that arrives\n"
"over a bridge is tagged with the speaking bridge's id:\n"
"\n"
"```\n"
"[bridge: bridge:emacs:2](sender: cmacs)(room: *scratch*)\n"
"(call tools as: bridge:emacs:2__<endpoint>__<tool>): <message>\n"
"```\n"
"\n"
"To act on such a message, call the tools belonging to *that*\n"
"bridge.  Tool names are namespaced as\n"
"`<bridge-id>__<endpoint>__<tool>`, where `<bridge-id>` is the\n"
"exact value from the message's `[bridge: ...]` tag, `<endpoint>`\n"
"is the MCP host on that bridge (e.g. `cmacs`), and `<tool>` is\n"
"the tool name.  Never call another bridge's tools for a message\n"
"that arrived on this one — the ids disambiguate which client,\n"
"and which Emacs instance, you are talking to.\n"
"\n"
"## Other channels (if configured)\n"
"\n"
"If libreclaw is also configured with Matrix, email, or webhook\n"
"channels, messages on those channels are rendered by clients\n"
"that do not understand org syntax.  When in doubt, prefer\n"
"markup that degrades gracefully: `*bold*`, `_italic_`, and\n"
"backtick-code work in both org-mode and most chat clients.\n";

gboolean
lc_hatch_include_emacs_preamble(LcHatchContext *self, GError **error)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);
    (void)error;

    self->emacs_preamble = TRUE;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* YAML serialization                                                  */
/* ------------------------------------------------------------------ */

/*
 * Channel emitters.  LibreClaw's YAML schema treats `channels:` as
 * a MAPPING whose keys are channel IDs (matrix, local, email,
 * webhook) and whose values are channel-specific property
 * mappings.  Every channel must carry `enabled: true` for libreclaw
 * to actually activate it at startup.
 *
 * Each helper below emits its block at 2-space indent (i.e. nested
 * directly under the caller's `channels:` key), matching the layout
 * used by deps/libreclaw/data/default-config.yaml and
 * deps/libreclaw/data/test-local-config.yaml.
 */

/*
 * append_scalar:
 * @s: the document so far
 * @key: the key, with its indentation (and "- ") in front
 * @value: (nullable): what somebody typed; none is an empty string
 *
 * One `key: "value"` line.  Quoted by json-glib, whose string escapes are
 * a subset of YAML's: a password with a quote in it used to give a file
 * that did not load, and one with a backslash a different password.
 */
static void
append_scalar(GString *s, const gchar *key, const gchar *value)
{
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_VALUE);
    g_autofree gchar *quoted = NULL;

    json_node_set_string(node, value != NULL ? value : "");
    quoted = json_to_string(node, FALSE);
    g_string_append_printf(s, "%s: %s\n", key, quoted);
}

static void
append_matrix_channel(GString *s, const HatchChan *c)
{
    g_string_append        (s, "  matrix:\n");
    g_string_append        (s, "    enabled: true\n");
    append_scalar(s, "    homeserver", c->homeserver);
    append_scalar(s, "    user_id", c->user_id);
    append_scalar(s, "    access_token", c->access_token);
    g_string_append        (s, "    require_mention: true\n");
}

static void
append_local_channel(GString *s, const HatchChan *c)
{
    g_string_append        (s, "  local:\n");
    g_string_append        (s, "    enabled: true\n");
    if (c->prompt != NULL && c->prompt[0] != '\0') {
        append_scalar(s, "    prompt", c->prompt);
    }
}

static void
append_clawtilla_channel(GString *s, const HatchChan *c)
{
    /* Clawtilla: this agent joins a fleet run by a clawtilla daemon.  It
     * dials out to the daemon's socket, so nothing needs to be reachable
     * from outside -- see libreclaw/src/channel/lc-clawtilla-channel.h. */
    g_string_append(s, "  clawtilla:\n");
    g_string_append(s, "    enabled: true\n");
    append_scalar(s, "    socket", c->socket_path);
    append_scalar(s, "    agent_id", c->agent_id);

    if (c->token_file != NULL)
        append_scalar(s, "    token_file", c->token_file);

    g_string_append(s, "    reconnect_backoff_seconds: 5\n");
}

static void
append_cmacs_channel(GString *s, const HatchChan *c)
{
    (void)c;
    /* Cmacs (in-process Emacs-native) channel: no credentials, no
     * host config — the Emacs host drives rooms dynamically via
     * lc_cmacs_channel_inject_message().  See
     * libreclaw/src/channel/lc-cmacs-channel.h. */
    g_string_append(s, "  cmacs:\n");
    g_string_append(s, "    enabled: true\n");
}

static void
append_email_channel(GString *s, const HatchChan *c)
{
    g_string_append        (s, "  email:\n");
    g_string_append        (s, "    enabled: true\n");
    append_scalar(s, "    imap_host", c->imap_host);
    g_string_append        (s, "    imap_port: 993\n");
    append_scalar(s, "    smtp_host", c->smtp_host);
    g_string_append        (s, "    smtp_port: 587\n");
    append_scalar(s, "    username", c->username);
    append_scalar(s, "    password", c->password);
    g_string_append        (s, "    reply_mode: \"reply-to-sender\"\n");
    g_string_append        (s, "    html_handling: \"raw-text\"\n");
}

static void
append_webhook_channel(GString *s, const HatchChan *c)
{
    g_string_append        (s, "  webhook:\n");
    g_string_append        (s, "    enabled: true\n");
    g_string_append_printf (s, "    listen_port: %u\n", c->port);
    g_string_append        (s, "    endpoints:\n");
    g_string_append        (s, "      - name: \"default\"\n");
    append_scalar(s, "        path", c->path_prefix);
    g_string_append        (s, "        mode: \"raw\"\n");
}

/*
 * Default model identifier for an AI kind.  Shipped as the
 * `ai.model` scalar — libreclaw's session manager requires a
 * non-NULL model here or it g_return_val_if_fail's out during
 * lc_session_manager_new (hence the CRITICAL that this function
 * exists to prevent).
 */
static const gchar *
default_model_for_kind(LcHatchAiKind kind)
{
    switch (kind) {
    case LC_HATCH_AI_CLAUDE: return "opus";
    case LC_HATCH_AI_OPENAI: return "openai/gpt-4o";
    case LC_HATCH_AI_BOTH:   return "opus";
    default:                 return "opus";
    }
}

/*
 * Emit the `ai:` block.  Always includes `ai.model` (the default
 * model used by the session manager and the single-provider path)
 * plus `ai.default_effort`.  When the user chose BOTH, we also
 * write an `ai.providers` sequence + `ai.default` so libreclaw's
 * smart router can fall back across providers.
 */
static void
append_ai_block(GString *s, LcHatchAiKind kind)
{
    g_string_append        (s, "ai:\n");
    /* A model alone means claude-code, which cannot run OpenAI's */
    if (kind == LC_HATCH_AI_OPENAI)
        append_scalar(s, "  provider", "opencode");
    append_scalar(s, "  model", default_model_for_kind(kind));
    g_string_append        (s, "  default_effort: \"medium\"\n");

    if (kind == LC_HATCH_AI_BOTH) {
        g_string_append(s,
            "  providers:\n"
            "    - name: \"claude\"\n"
            "      provider: \"claude-code\"\n"
            "      model: \"opus\"\n"
            "    - name: \"openai\"\n"
            "      provider: \"opencode\"\n"
            "      model: \"openai/gpt-4o\"\n"
            "  default: \"claude\"\n");
    }
}

gchar *
lc_hatch_preview(LcHatchContext *self, GError **error)
{
    g_autoptr(GString) s = NULL;
    guint i;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), NULL);

    if (self->name == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "Hatch: workspace name not set — call "
                            "lc_hatch_set_workspace_name() before "
                            "preview/finalize");
        return NULL;
    }
    if (self->channels->len == 0) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "Hatch: at least one channel must be "
                            "added before preview/finalize");
        return NULL;
    }
    if (!self->ai_set) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "Hatch: AI provider not set — call "
                            "lc_hatch_set_ai_provider() before "
                            "preview/finalize");
        return NULL;
    }

    s = g_string_new(
        "# libreclaw config.yaml — generated by lc_hatch_finalize()\n"
        "#\n"
        "# Edit as needed.  Regenerating via the hatch wizard will\n"
        "# only overwrite this file if lc_hatch_finalize() is called\n"
        "# with overwrite=TRUE.  See libreclaw/data/default-config.yaml\n"
        "# for the full schema reference.\n\n");

    /* ── agent ────────────────────────────────────────────────── */
    g_string_append        (s, "agent:\n");
    append_scalar(s, "  name", self->name);
    append_scalar(s, "  workspace", self->workspace_dir);
    if (self->identity_path != NULL || self->emacs_preamble) {
        /* lc_hatch_finalize() writes each referenced file into
         * the workspace (copying from identity_path for SOUL.md,
         * dumping the embedded EMACS_PREAMBLE_MD constant for
         * CMACS_EMACS_CHANNEL.md), so the agent block references
         * them by relative name — libreclaw resolves each against
         * the workspace at load time. */
        g_string_append(s, "  identity_files:\n");
        if (self->emacs_preamble) {
            g_string_append(s, "    - CMACS_EMACS_CHANNEL.md\n");
        }
        if (self->identity_path != NULL) {
            g_string_append(s, "    - SOUL.md\n");
        }
    }
    g_string_append(s, "\n");

    /* ── ai ───────────────────────────────────────────────────── */
    append_ai_block(s, self->ai_kind);
    g_string_append(s, "\n");

    /* ── channels ─────────────────────────────────────────────── */
    g_string_append(s, "channels:\n");
    for (i = 0; i < self->channels->len; i++) {
        HatchChan *c = g_ptr_array_index(self->channels, i);
        switch (c->kind) {
        case HATCH_CHAN_MATRIX:  append_matrix_channel (s, c); break;
        case HATCH_CHAN_LOCAL:   append_local_channel  (s, c); break;
        case HATCH_CHAN_CMACS:   append_cmacs_channel  (s, c); break;
        case HATCH_CHAN_CLAWTILLA: append_clawtilla_channel(s, c); break;
        case HATCH_CHAN_EMAIL:   append_email_channel  (s, c); break;
        case HATCH_CHAN_WEBHOOK: append_webhook_channel(s, c); break;
        }
    }
    g_string_append(s, "\n");

    /* ── session (minimal sane defaults) ──────────────────────── */
    g_string_append(s,
        "session:\n"
        "  max_sessions: 10\n"
        "  timeout_minutes: 30\n");
    {
        g_autofree gchar *persist_dir = NULL;
        persist_dir = g_build_filename(self->workspace_dir,
                                       "sessions", NULL);
        append_scalar(s, "  persist_dir", persist_dir);
        g_string_append(s, "\n");
    }

    /* ── podomation (optional) ────────────────────────────────── */
    if (self->podomation_enabled) {
        g_string_append(s, "podomation:\n  enabled: true\n");
        if (self->podomation_dsl != NULL) {
            gchar **lines;
            gchar **lp;

            g_string_append(s, "  dsl: |2\n");
            /* Indent each DSL line by 4 spaces — valid YAML block
             * scalar indentation, stated in the header (2 more than
             * the key) so a first line with spaces of its own does not
             * set it. */
            lines = g_strsplit(self->podomation_dsl, "\n", -1);
            for (lp = lines; *lp != NULL; lp++) {
                g_string_append_printf(s, "    %s\n", *lp);
            }
            g_strfreev(lines);
        }
        g_string_append(s, "\n");
    }

    /* ── audit log (optional) ────────────────────────────────── */
    if (self->audit_enabled) {
        g_autofree gchar *default_db = NULL;
        const gchar *db_path;

        if (self->audit_db_path != NULL) {
            db_path = self->audit_db_path;
        } else {
            default_db = g_build_filename(self->workspace_dir,
                                          "audit.sqlite", NULL);
            db_path = default_db;
        }
        g_string_append(s,
            "audit:\n"
            "  enabled: true\n");
        append_scalar(s, "  database_path", db_path);
        g_string_append(s, "\n");
    }

    return g_string_free(g_steal_pointer(&s), FALSE);
}

/* ------------------------------------------------------------------ */
/* Finalize — writes workspace to disk                                 */
/* ------------------------------------------------------------------ */

static gboolean
copy_file(const gchar *src, const gchar *dst, GError **error)
{
    g_autofree gchar *contents = NULL;
    gsize len = 0;

    if (!g_file_get_contents(src, &contents, &len, error))
        return FALSE;
    return g_file_set_contents(dst, contents, len, error);
}

gboolean
lc_hatch_finalize(LcHatchContext *self,
                  gboolean        overwrite,
                  GError        **error)
{
    g_autofree gchar *yaml       = NULL;
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *gitignore   = NULL;

    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), FALSE);

    yaml = lc_hatch_preview(self, error);
    if (yaml == NULL)
        return FALSE;

    /* Create workspace directory if missing. */
    if (g_mkdir_with_parents(self->workspace_dir, 0755) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to create workspace directory: %s",
                    self->workspace_dir);
        return FALSE;
    }

    config_path = g_build_filename(self->workspace_dir,
                                   "config.yaml", NULL);
    if (!overwrite &&
        g_file_test(config_path, G_FILE_TEST_EXISTS)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "config.yaml already exists at %s "
                    "(pass overwrite=TRUE to replace)",
                    config_path);
        return FALSE;
    }

    /*
     * The answers may include a Matrix access token or an email
     * password, and the file carries them.  Created private rather than
     * tightened afterwards, so there is no moment it is not -- and a
     * file being replaced is made private first, because GLib gives the
     * new file the mode of the old one.
     */
    if (g_chmod(config_path, 0600) != 0 && errno != ENOENT) {
        gint saved_errno = errno;

        g_set_error(error, G_FILE_ERROR,
                    g_file_error_from_errno(saved_errno),
                    "could not make %s private: %s", config_path,
                    g_strerror(saved_errno));
        return FALSE;
    }
    if (!g_file_set_contents_full(config_path, yaml, -1,
                                  G_FILE_SET_CONTENTS_CONSISTENT,
                                  0600, error))
        return FALSE;

    /* Copy SOUL.md if one was provided. */
    if (self->identity_path != NULL) {
        g_autofree gchar *dst = NULL;
        dst = g_build_filename(self->workspace_dir, "SOUL.md", NULL);
        if (!copy_file(self->identity_path, dst, error))
            return FALSE;
    }

    /* Write the cmacs/Emacs channel preamble if requested.
     * Always overwrite — the content is baked into the build and
     * regenerating should pick up any changes to the canonical
     * preamble from an updated libreclaw. */
    if (self->emacs_preamble) {
        g_autofree gchar *pdst = NULL;
        pdst = g_build_filename(self->workspace_dir,
                                "CMACS_EMACS_CHANNEL.md", NULL);
        if (!g_file_set_contents(pdst, EMACS_PREAMBLE_MD, -1, error))
            return FALSE;
    }

    /* Write a minimal .gitignore — the config, which may hold a
     * credential, then audit DB, logs, cache. */
    gitignore = g_build_filename(self->workspace_dir,
                                 ".gitignore", NULL);
    if (!g_file_test(gitignore, G_FILE_TEST_EXISTS)) {
        const gchar *ignore_body =
            "# libreclaw workspace (generated by lc_hatch_finalize)\n"
            "config.yaml\n"
            "audit.sqlite\n"
            "audit.sqlite-*\n"
            "logs/\n"
            "cache/\n"
            "var/\n"
            "*.log\n";
        if (!g_file_set_contents(gitignore, ignore_body, -1, error))
            return FALSE;
    }

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Accessors                                                           */
/* ------------------------------------------------------------------ */

const gchar *
lc_hatch_context_get_workspace_dir(LcHatchContext *self)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), NULL);
    return self->workspace_dir;
}

gchar *
lc_hatch_context_get_config_path(LcHatchContext *self)
{
    g_return_val_if_fail(LC_IS_HATCH_CONTEXT(self), NULL);
    if (self->workspace_dir == NULL)
        return NULL;
    return g_build_filename(self->workspace_dir, "config.yaml", NULL);
}


/* ------------------------------------------------------------------ */
/* AI-guided scaffolding (Since 0.24.0)                                */
/* ------------------------------------------------------------------ */

/*
 * A scaffolding turn is a synchronous CLI round trip that can take tens
 * of seconds, so the REPL shows a spinner on stderr (stdout carries the
 * AI's actual output and must stay clean for piping).
 */
typedef struct {
    gint         stop;   /* atomic flag: non-zero = stop */
    GThread     *thread;
    const gchar *label;
} HatchSpinner;

static gpointer
spinner_thread_func(gpointer user_data)
{
    HatchSpinner      *sp = (HatchSpinner *)user_data;
    static const char *frames[] = {
        "\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9",
        "\xe2\xa0\xb8", "\xe2\xa0\xbc", "\xe2\xa0\xb4",
        "\xe2\xa0\xa6", "\xe2\xa0\xa7", "\xe2\xa0\x87",
        "\xe2\xa0\x8f"
    };
    int i = 0;

    while (!g_atomic_int_get(&sp->stop)) {
        fprintf(stderr, "\r\033[2m%s\033[0m  %s ",
                sp->label, frames[i % G_N_ELEMENTS(frames)]);
        fflush(stderr);
        g_usleep(80000); /* 80 ms per frame */
        i++;
    }

    /* Erase the spinner line so it does not survive the turn. */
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
    g_thread_join(sp->thread);   /* waits for it to erase its line */
    g_free(sp);
}

gchar *
lc_hatch_build_skill_prompt(const gchar *skills_dir,
                            const gchar *description)
{
    GString *prompt;

    g_return_val_if_fail(skills_dir != NULL, NULL);

    prompt = g_string_new(NULL);

    g_string_append_printf(prompt,
        "You are creating a new LibreClaw skill file.\n"
        "\n"
        "Skills directory: %s\n"
        "\n"
        "A skill is a single markdown file with YAML frontmatter.  When an\n"
        "inbound message contains any of the skill's trigger keywords, the\n"
        "skill's body is prepended to the AI prompt as extra context.  The\n"
        "skills directory is watched, so a new file is picked up\n"
        "immediately -- no restart.\n"
        "\n"
        "Write exactly one file, named after the skill in kebab-case with a\n"
        "'.md' extension, into the directory above.\n"
        "\n"
        "REQUIRED format -- this is parsed strictly, so match it exactly:\n"
        "\n"
        "---\n"
        "name: short-skill-name\n"
        "description: One line explaining when this skill applies.\n"
        "triggers:\n"
        "  - keyword one\n"
        "  - keyword two\n"
        "---\n"
        "\n"
        "# Skill body\n"
        "\n"
        "Markdown instructions the agent should follow when this fires.\n"
        "\n"
        "Rules:\n"
        "  - 'name' is REQUIRED; the file fails to load without it.\n"
        "  - 'triggers' are matched as case-insensitive SUBSTRINGS of the\n"
        "    message body. Prefer distinctive multi-word phrases: a trigger\n"
        "    like 'the' would fire on nearly every message.\n"
        "  - The body should be instructions, not prose about the skill.\n"
        "  - Keep it focused. One skill, one job.\n"
        "\n",
        skills_dir);

    if (description != NULL && description[0] != '\0') {
        g_string_append_printf(prompt,
            "What the user wants this skill to do:\n"
            "\n"
            "%s\n"
            "\n"
            "Draft the file from that description, show it to the user for\n"
            "review, then write it to disk once they approve.  Ask about\n"
            "anything genuinely ambiguous rather than guessing.\n",
            description);
    } else {
        g_string_append(prompt,
            "The user has not said what the skill should do yet.  Ask them,\n"
            "then draft the file, show it for review, and write it once\n"
            "approved.\n");
    }

    return g_string_free(prompt, FALSE);
}

gboolean
lc_hatch_run_repl(gpointer      client,
                  const gchar  *workdir,
                  const gchar  *initial_prompt,
                  GError      **error)
{
    g_autoptr(AiMessage)  init_msg  = NULL;
    g_autoptr(AiResponse) init_resp = NULL;
    g_autofree gchar     *init_text = NULL;
    g_autofree gchar     *prev_cwd  = NULL;
    GList                *msg_list  = NULL;
    HatchSpinner         *spinner   = NULL;
    gchar                 buf[4096];
    gboolean              ok = TRUE;

    g_return_val_if_fail(client != NULL, FALSE);
    g_return_val_if_fail(workdir != NULL, FALSE);
    g_return_val_if_fail(initial_prompt != NULL, FALSE);

    /* The AI writes files with its own tools, relative to CWD. */
    prev_cwd = g_get_current_dir();
    if (g_chdir(workdir) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Cannot enter '%s': %s",
                    workdir, g_strerror(errno));
        return FALSE;
    }

    init_msg = ai_message_new_user(initial_prompt);
    msg_list = g_list_append(NULL, init_msg);

    spinner   = spinner_start("thinking");
    init_resp = ai_cli_client_chat_sync(client, msg_list, NULL, error);
    spinner_stop(spinner);
    spinner   = NULL;
    g_list_free(msg_list);

    if (init_resp == NULL) {
        ok = FALSE;
        goto out;
    }

    init_text = ai_response_get_text(init_resp);
    if (init_text != NULL)
        g_print("%s\n\n", init_text);

    g_print("> ");
    fflush(stdout);

    while (fgets(buf, (gint)sizeof(buf), stdin) != NULL) {
        g_autoptr(AiMessage)  turn_msg  = NULL;
        g_autoptr(AiResponse) turn_resp = NULL;
        g_autoptr(GError)     turn_err  = NULL;
        g_autofree gchar     *turn_text = NULL;
        gchar                *nl;

        nl = strchr(buf, '\n');
        if (nl != NULL)
            *nl = '\0';

        if (g_ascii_strcasecmp(buf, "exit") == 0 ||
            g_ascii_strcasecmp(buf, "quit") == 0)
            break;

        if (buf[0] == '\0') {
            g_print("> ");
            fflush(stdout);
            continue;
        }

        turn_msg = ai_message_new_user(buf);
        msg_list = g_list_append(NULL, turn_msg);

        spinner   = spinner_start("thinking");
        turn_resp = ai_cli_client_chat_sync(client, msg_list, NULL,
                                            &turn_err);
        spinner_stop(spinner);
        spinner   = NULL;
        g_list_free(msg_list);

        if (turn_resp == NULL) {
            g_printerr("AI call failed: %s\n",
                       turn_err != NULL ? turn_err->message
                                        : "unknown error");
            ok = FALSE;
            break;
        }

        turn_text = ai_response_get_text(turn_resp);
        if (turn_text != NULL)
            g_print("%s\n\n", turn_text);

        g_print("> ");
        fflush(stdout);
    }

out:
    /* Always restore CWD: the caller may keep running (embedded hosts
     * such as cmacs share the process). */
    if (prev_cwd != NULL)
        (void)g_chdir(prev_cwd);

    return ok;
}
