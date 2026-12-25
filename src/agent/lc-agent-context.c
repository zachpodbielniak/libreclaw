/*
 * lc-agent-context.c - Agent identity and system prompt builder
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"

/**
 * _LcAgentContext:
 *
 * Private instance structure. Holds the agent name, workspace path,
 * and the assembled system prompt built by concatenating identity
 * files from disk.
 */
struct _LcAgentContext {
    GObject  parent_instance;

    gchar   *name;
    gchar   *workspace;
    gchar   *system_prompt;
};

G_DEFINE_FINAL_TYPE(LcAgentContext, lc_agent_context, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_agent_context_dispose(GObject *object)
{
    LcAgentContext *self = LC_AGENT_CONTEXT(object);

    g_clear_pointer(&self->name, g_free);
    g_clear_pointer(&self->workspace, g_free);
    g_clear_pointer(&self->system_prompt, g_free);

    G_OBJECT_CLASS(lc_agent_context_parent_class)->dispose(object);
}

static void
lc_agent_context_class_init(LcAgentContextClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = lc_agent_context_dispose;
}

static void
lc_agent_context_init(LcAgentContext *self)
{
    self->name          = NULL;
    self->workspace     = NULL;
    self->system_prompt = NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/*
 * lc_agent_context_new:
 * @name: the agent's display name
 * @workspace: filesystem path to the agent's workspace directory
 *
 * Creates a new agent context. Identity files must be loaded
 * separately via lc_agent_context_load_identity().
 *
 * Returns: (transfer full): a new #LcAgentContext
 */
LcAgentContext *
lc_agent_context_new(
    const gchar *name,
    const gchar *workspace
){
    LcAgentContext *self;

    g_return_val_if_fail(name != NULL, NULL);
    g_return_val_if_fail(workspace != NULL, NULL);

    self = (LcAgentContext *)g_object_new(LC_TYPE_AGENT_CONTEXT, NULL);
    self->name      = g_strdup(name);
    self->workspace = g_strdup(workspace);

    return self;
}

/*
 * lc_agent_context_load_identity:
 * @self: an #LcAgentContext
 * @files: (array zero-terminated=1): %NULL-terminated array of file
 *   paths relative to the workspace (e.g. "SOUL.md", "USER.md")
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Reads each file in @files from the workspace directory and
 * concatenates their contents to build the agent's system prompt.
 * Files that cannot be read are skipped with a warning. If NO
 * files could be read at all, %FALSE is returned and @error is set.
 *
 * Returns: %TRUE if at least one identity file was loaded
 */
gboolean
lc_agent_context_load_identity(
    LcAgentContext     *self,
    const gchar *const *files,
    GError            **error
){
    GString *prompt;
    guint    files_loaded;
    guint    i;

    g_return_val_if_fail(LC_IS_AGENT_CONTEXT(self), FALSE);
    g_return_val_if_fail(files != NULL, FALSE);

    /* replace any previously assembled prompt */
    g_clear_pointer(&self->system_prompt, g_free);

    prompt       = g_string_new(NULL);
    files_loaded = 0;

    for (i = 0; files[i] != NULL; i++) {
        g_autofree gchar *full_path = NULL;
        g_autofree gchar *contents  = NULL;
        gsize             length    = 0;
        GError           *read_err  = NULL;

        /* build full path: workspace / filename */
        full_path = g_build_filename(self->workspace, files[i], NULL);

        if (!lc_guarded_get_contents(full_path, LC_GUARDED_TEXT_MAX,
                                     &contents, &length, &read_err)) {
            g_warning("Could not read identity file '%s': %s",
                      full_path, read_err->message);
            g_error_free(read_err);
            continue;
        }

        /* append a section header and the file contents */
        g_string_append_printf(prompt, "# %s\n\n%s\n\n", files[i], contents);
        files_loaded++;

        g_info("Loaded identity file: '%s' (%zu bytes)", files[i], length);
    }

    if (files_loaded == 0) {
        g_string_free(prompt, TRUE);
        g_set_error(error, LC_ERROR, LC_ERROR_AGENT_IDENTITY,
                    "No identity files could be read from workspace '%s'",
                    self->workspace);
        return FALSE;
    }

    self->system_prompt = g_string_free(prompt, FALSE);

    g_info("Agent identity assembled: %u file(s), %zu bytes total",
           files_loaded, strlen(self->system_prompt));

    return TRUE;
}

/*
 * lc_agent_context_get_system_prompt:
 * @self: an #LcAgentContext
 *
 * Returns the assembled system prompt built from the loaded identity
 * files. Returns %NULL if load_identity() has not been called.
 *
 * Returns: (transfer none) (nullable): the system prompt string
 */
const gchar *
lc_agent_context_get_system_prompt(LcAgentContext *self)
{
    g_return_val_if_fail(LC_IS_AGENT_CONTEXT(self), NULL);
    return self->system_prompt;
}

/*
 * lc_agent_context_get_name:
 * @self: an #LcAgentContext
 *
 * Returns the agent's display name.
 *
 * Returns: (transfer none): the agent name
 */
const gchar *
lc_agent_context_get_name(LcAgentContext *self)
{
    g_return_val_if_fail(LC_IS_AGENT_CONTEXT(self), NULL);
    return self->name;
}

/*
 * lc_agent_context_get_workspace:
 * @self: an #LcAgentContext
 *
 * Returns the filesystem path to the agent's workspace directory.
 *
 * Returns: (transfer none): the workspace path
 */
const gchar *
lc_agent_context_get_workspace(LcAgentContext *self)
{
    g_return_val_if_fail(LC_IS_AGENT_CONTEXT(self), NULL);
    return self->workspace;
}
