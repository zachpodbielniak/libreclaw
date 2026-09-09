/*
 * lc-webhook-endpoint.h - Boxed types for webhook endpoint definitions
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

/* ── LcWebhookTarget ───────────────────────────────────────────────── */

#define LC_TYPE_WEBHOOK_TARGET (lc_webhook_target_get_type())

GType lc_webhook_target_get_type(void) G_GNUC_CONST;

/**
 * lc_webhook_target_new:
 * @channel: channel ID to route to (e.g. "matrix", "email")
 * @rooms: (nullable) (element-type utf8): room IDs for room-based channels
 * @users: (nullable) (element-type utf8): user/email addresses for user-based channels
 *
 * Creates a new webhook routing target.  Arrays are deep-copied internally.
 *
 * Returns: (transfer full): a new #LcWebhookTarget
 */
LcWebhookTarget *
lc_webhook_target_new(
    const gchar *channel,
    GPtrArray   *rooms,
    GPtrArray   *users
);

LcWebhookTarget *
lc_webhook_target_copy(const LcWebhookTarget *target);

void
lc_webhook_target_free(LcWebhookTarget *target);

const gchar *
lc_webhook_target_get_channel(const LcWebhookTarget *target);

/**
 * lc_webhook_target_get_rooms:
 * @target: the instance to query
 *
 * Returns: (transfer none) (element-type utf8): the borrowed value; valid while the instance is unchanged
 */
GPtrArray *
lc_webhook_target_get_rooms(const LcWebhookTarget *target);

/**
 * lc_webhook_target_get_users:
 * @target: the instance to query
 *
 * Returns: (transfer none) (element-type utf8): the borrowed value; valid while the instance is unchanged
 */
GPtrArray *
lc_webhook_target_get_users(const LcWebhookTarget *target);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcWebhookTarget, lc_webhook_target_free)

/* ── LcWebhookEndpoint ─────────────────────────────────────────────── */

#define LC_TYPE_WEBHOOK_ENDPOINT (lc_webhook_endpoint_get_type())

GType lc_webhook_endpoint_get_type(void) G_GNUC_CONST;

/**
 * lc_webhook_endpoint_new:
 * @name: a unique human-readable name for this endpoint
 * @path: the URL path to listen on (e.g. "/webhook/gitlab")
 * @targets: (element-type LcWebhookTarget): array of routing targets
 * @mode: processing mode: "raw", "shell_command", or "prompt"
 * @shell_command: (nullable): shell command template (for mode "shell_command")
 * @prompt: (nullable): prompt template (for mode "prompt")
 * @credentials_file: (nullable): per-endpoint credential file override
 *
 * Creates a new webhook endpoint definition.  All string parameters
 * are copied internally and the targets array is deep-copied.
 *
 * Returns: (transfer full): a new #LcWebhookEndpoint
 */
LcWebhookEndpoint *
lc_webhook_endpoint_new(
    const gchar *name,
    const gchar *path,
    GPtrArray   *targets,
    const gchar *mode,
    const gchar *shell_command,
    const gchar *prompt,
    const gchar *credentials_file
);

LcWebhookEndpoint *
lc_webhook_endpoint_copy(const LcWebhookEndpoint *ep);

void
lc_webhook_endpoint_free(LcWebhookEndpoint *ep);

const gchar *
lc_webhook_endpoint_get_name(const LcWebhookEndpoint *ep);

const gchar *
lc_webhook_endpoint_get_path(const LcWebhookEndpoint *ep);

/**
 * lc_webhook_endpoint_get_targets:
 * @ep: the instance to query
 *
 * Returns: (transfer none) (element-type LcWebhookTarget): routing targets
 */
GPtrArray *
lc_webhook_endpoint_get_targets(const LcWebhookEndpoint *ep);

const gchar *
lc_webhook_endpoint_get_mode(const LcWebhookEndpoint *ep);

const gchar *
lc_webhook_endpoint_get_shell_command(const LcWebhookEndpoint *ep);

const gchar *
lc_webhook_endpoint_get_prompt(const LcWebhookEndpoint *ep);

const gchar *
lc_webhook_endpoint_get_credentials_file(const LcWebhookEndpoint *ep);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcWebhookEndpoint, lc_webhook_endpoint_free)

G_END_DECLS
