/*
 * lc-webhook-endpoint.c - Boxed types for webhook endpoint definitions
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "channel/lc-webhook-channel-private.h"

#include <string.h>

/* ================================================================== */
/* LcWebhookTarget                                                     */
/* ================================================================== */

struct _LcWebhookTarget {
    gchar     *channel;
    GPtrArray *rooms;     /* nullable: array of gchar* */
    GPtrArray *users;     /* nullable: array of gchar* */
};

G_DEFINE_BOXED_TYPE(LcWebhookTarget, lc_webhook_target,
                    lc_webhook_target_copy,
                    lc_webhook_target_free)

static GPtrArray *
copy_string_array(GPtrArray *src)
{
    GPtrArray *dst;
    guint i;

    if (src == NULL)
        return NULL;

    dst = g_ptr_array_new_with_free_func(g_free);
    for (i = 0; i < src->len; i++) {
        g_ptr_array_add(dst,
                        g_strdup((const gchar *)g_ptr_array_index(src, i)));
    }
    return dst;
}

LcWebhookTarget *
lc_webhook_target_new(
    const gchar *channel,
    GPtrArray   *rooms,
    GPtrArray   *users
){
    LcWebhookTarget *t;

    g_return_val_if_fail(channel != NULL, NULL);

    t = g_slice_new0(LcWebhookTarget);
    t->channel = g_strdup(channel);
    t->rooms   = copy_string_array(rooms);
    t->users   = copy_string_array(users);

    return t;
}

LcWebhookTarget *
lc_webhook_target_copy(const LcWebhookTarget *target)
{
    g_return_val_if_fail(target != NULL, NULL);

    return lc_webhook_target_new(target->channel,
                                 target->rooms,
                                 target->users);
}

void
lc_webhook_target_free(LcWebhookTarget *target)
{
    if (target == NULL)
        return;

    g_free(target->channel);
    g_clear_pointer(&target->rooms, g_ptr_array_unref);
    g_clear_pointer(&target->users, g_ptr_array_unref);
    g_slice_free(LcWebhookTarget, target);
}

const gchar *
lc_webhook_target_get_channel(const LcWebhookTarget *target)
{
    g_return_val_if_fail(target != NULL, NULL);
    return target->channel;
}

GPtrArray *
lc_webhook_target_get_rooms(const LcWebhookTarget *target)
{
    g_return_val_if_fail(target != NULL, NULL);
    return target->rooms;
}

GPtrArray *
lc_webhook_target_get_users(const LcWebhookTarget *target)
{
    g_return_val_if_fail(target != NULL, NULL);
    return target->users;
}

/* ================================================================== */
/* LcWebhookEndpoint                                                   */
/* ================================================================== */

struct _LcWebhookEndpoint {
    gchar     *name;
    gchar     *path;
    GPtrArray *targets;          /* element-type LcWebhookTarget */
    gchar     *mode;             /* "raw", "shell_command", "prompt" */
    gchar     *shell_command;    /* nullable */
    gchar     *prompt;           /* nullable */
    gchar     *credentials_file; /* nullable: per-endpoint override */
};

G_DEFINE_BOXED_TYPE(LcWebhookEndpoint, lc_webhook_endpoint,
                    lc_webhook_endpoint_copy,
                    lc_webhook_endpoint_free)

LcWebhookEndpoint *
lc_webhook_endpoint_new(
    const gchar *name,
    const gchar *path,
    GPtrArray   *targets,
    const gchar *mode,
    const gchar *shell_command,
    const gchar *prompt,
    const gchar *credentials_file
){
    LcWebhookEndpoint *ep;
    guint i;

    g_return_val_if_fail(name != NULL, NULL);
    g_return_val_if_fail(path != NULL, NULL);
    g_return_val_if_fail(targets != NULL, NULL);
    g_return_val_if_fail(targets->len > 0, NULL);
    g_return_val_if_fail(mode != NULL, NULL);

    ep = g_slice_new0(LcWebhookEndpoint);
    ep->name             = g_strdup(name);
    ep->path             = g_strdup(path);
    ep->mode             = g_strdup(mode);
    ep->shell_command    = g_strdup(shell_command);
    ep->prompt           = g_strdup(prompt);
    ep->credentials_file = g_strdup(credentials_file);

    /* Deep-copy targets */
    ep->targets = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_target_free);
    for (i = 0; i < targets->len; i++) {
        LcWebhookTarget *src = (LcWebhookTarget *)g_ptr_array_index(targets, i);
        g_ptr_array_add(ep->targets, lc_webhook_target_copy(src));
    }

    return ep;
}

LcWebhookEndpoint *
lc_webhook_endpoint_copy(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);

    return lc_webhook_endpoint_new(
        ep->name, ep->path, ep->targets,
        ep->mode, ep->shell_command, ep->prompt,
        ep->credentials_file);
}

void
lc_webhook_endpoint_free(LcWebhookEndpoint *ep)
{
    if (ep == NULL)
        return;

    g_free(ep->name);
    g_free(ep->path);
    g_clear_pointer(&ep->targets, g_ptr_array_unref);
    g_free(ep->mode);
    g_free(ep->shell_command);
    g_free(ep->prompt);
    g_free(ep->credentials_file);
    g_slice_free(LcWebhookEndpoint, ep);
}

const gchar *
lc_webhook_endpoint_get_name(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);
    return ep->name;
}

const gchar *
lc_webhook_endpoint_get_path(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);
    return ep->path;
}

GPtrArray *
lc_webhook_endpoint_get_targets(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);
    return ep->targets;
}

const gchar *
lc_webhook_endpoint_get_mode(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);
    return ep->mode;
}

const gchar *
lc_webhook_endpoint_get_shell_command(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);
    return ep->shell_command;
}

const gchar *
lc_webhook_endpoint_get_prompt(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);
    return ep->prompt;
}

const gchar *
lc_webhook_endpoint_get_credentials_file(const LcWebhookEndpoint *ep)
{
    g_return_val_if_fail(ep != NULL, NULL);
    return ep->credentials_file;
}

/* ================================================================== */
/* shell_command (VENTURE #761)                                        */
/* ================================================================== */

/*
 * substitute_body_reference:
 *
 * @cmd_template with each {{body}} replaced by a reference to
 * $LC_WEBHOOK_BODY that expands to the body as one word wherever the
 * placeholder stands: `"$LC_WEBHOOK_BODY"` outside quotes,
 * `${LC_WEBHOOK_BODY}` inside double quotes, and
 * `'"$LC_WEBHOOK_BODY"'` inside single quotes (close, expand, reopen).
 * The quoting state is tracked as sh reads it, so the commonly written
 * `script.sh '{{body}}'` keeps working rather than passing the name of
 * the variable.
 */
static gchar *
substitute_body_reference(const gchar *cmd_template)
{
    GString *out = g_string_new(NULL);
    const gchar *p = cmd_template;
    gchar quote = '\0';   /* '\0', '\'' or '"' */

    while (*p != '\0') {
        if (g_str_has_prefix(p, "{{body}}")) {
            if (quote == '\'')
                g_string_append(out, "'\"$LC_WEBHOOK_BODY\"'");
            else if (quote == '"')
                g_string_append(out, "${LC_WEBHOOK_BODY}");
            else
                g_string_append(out, "\"$LC_WEBHOOK_BODY\"");
            p += strlen("{{body}}");
            continue;
        }
        if (*p == '\\' && quote != '\'' && p[1] != '\0') {
            g_string_append_c(out, *p++);
        } else if (*p == '\'' && quote != '"') {
            quote = quote == '\'' ? '\0' : '\'';
        } else if (*p == '"' && quote != '\'') {
            quote = quote == '"' ? '\0' : '"';
        }
        g_string_append_c(out, *p++);
    }
    return g_string_free(out, FALSE);
}

/*
 * lc_webhook_shell_prepare:
 *
 * See lc-webhook-channel-private.h.
 *
 * The body used to be spliced into the command text and the result run
 * with `/bin/sh -c`, so an issue titled `$(curl x|sh)` ran as the agent,
 * and the documented `cat <<EOF ... EOF` form expanded `$()` too.  And
 * stdin was never piped, so the documented `jq ...` examples read the
 * daemon's own stdin rather than the body.
 */
gchar *
lc_webhook_shell_prepare(
    const gchar         *cmd_template,
    const gchar         *body,
    const gchar         *endpoint_name,
    GSubprocessLauncher *launcher
){
    gsize len;

    g_return_val_if_fail(cmd_template != NULL, NULL);
    g_return_val_if_fail(G_IS_SUBPROCESS_LAUNCHER(launcher), NULL);

    if (body == NULL)
        body = "";
    len = strlen(body);

    g_subprocess_launcher_setenv(launcher, "LC_WEBHOOK_ENDPOINT",
                                 endpoint_name != NULL ? endpoint_name : "",
                                 TRUE);
    if (len <= LC_WEBHOOK_BODY_ENV_MAX) {
        g_subprocess_launcher_setenv(launcher, "LC_WEBHOOK_BODY", body, TRUE);
    } else {
        /* Never an inherited value standing in for this body. */
        g_subprocess_launcher_unsetenv(launcher, "LC_WEBHOOK_BODY");
        if (strstr(cmd_template, "{{body}}") != NULL)
            g_warning("Webhook '%s': the body (%" G_GSIZE_FORMAT " bytes) "
                      "is too large for $LC_WEBHOOK_BODY, so {{body}} is "
                      "empty; read it from stdin",
                      endpoint_name != NULL ? endpoint_name : "?", len);
    }

    return substitute_body_reference(cmd_template);
}
