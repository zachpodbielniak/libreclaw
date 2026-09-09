/*
 * lc-attachments-config.h - Boxed type for attachment handling configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcAttachmentsConfig controls how inbound channel attachments
 * (images, documents, audio, video) are materialised on disk before
 * being handed off to the AI backend.
 *
 * When enabled, the channel layer downloads each attachment to the
 * configured tmpdir and populates the LcAttachment's file_path so
 * the session pipeline can include the local path in the prompt.
 * This lets CLI-based AI providers (claude-code, opencode) open the
 * files via their built-in Read tool instead of replying with
 * "I cannot see the attached file".
 *
 * Size caps and TTL-based cleanup protect against runaway disk use.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_ATTACHMENTS_CONFIG (lc_attachments_config_get_type())

/**
 * LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR:
 *
 * Default directory for downloaded attachments when no explicit
 * `attachments.tmpdir` is configured.  A per-message UUID
 * subdirectory is created under this so simultaneous messages do
 * not collide.
 */
#define LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR      "/tmp/libreclaw-attachments"

/**
 * LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB:
 *
 * Default per-attachment size cap in megabytes.
 */
#define LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB ((guint)50)

/**
 * LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS:
 *
 * Default age (in seconds) after which a downloaded attachment is
 * eligible for cleanup.  10 minutes is enough time for claude-code
 * to open the file during a normal session turn without leaving
 * zombie files lingering on disk indefinitely.
 */
#define LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS    ((guint)600)

GType lc_attachments_config_get_type(void) G_GNUC_CONST;

/**
 * lc_attachments_config_new:
 * @enabled: whether attachment downloading is active
 * @tmpdir: (nullable): filesystem directory to download into; when
 *   %NULL the compiled-in default
 *   %LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR is used
 * @max_size_mb: per-attachment size cap in megabytes; 0 means the
 *   compiled-in default, %LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB
 * @cleanup_after_seconds: age in seconds at which downloaded files
 *   become eligible for TTL-based purging; 0 means the compiled-in
 *   default, %LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS
 *
 * Creates a new #LcAttachmentsConfig.  All strings are deep-copied.
 *
 * Returns: (transfer full): a new #LcAttachmentsConfig
 */
LcAttachmentsConfig *
lc_attachments_config_new(
    gboolean     enabled,
    const gchar *tmpdir,
    guint        max_size_mb,
    guint        cleanup_after_seconds
);

/**
 * lc_attachments_config_copy:
 * @ac: (nullable): the config to deep-copy
 *
 * Returns: (transfer full) (nullable): an independent copy, or %NULL
 *   when @ac is %NULL
 */
LcAttachmentsConfig *
lc_attachments_config_copy(const LcAttachmentsConfig *ac);

/**
 * lc_attachments_config_free:
 * @ac: (nullable): the config to free
 *
 * Frees a previously allocated #LcAttachmentsConfig.  Safe to call
 * with %NULL.
 */
void
lc_attachments_config_free(LcAttachmentsConfig *ac);

/* Accessors ---------------------------------------------------------------- */

/**
 * lc_attachments_config_get_enabled:
 * @ac: an #LcAttachmentsConfig
 *
 * Returns: %TRUE when attachment downloading is enabled
 */
gboolean
lc_attachments_config_get_enabled(const LcAttachmentsConfig *ac);

/**
 * lc_attachments_config_get_tmpdir:
 * @ac: an #LcAttachmentsConfig
 *
 * Returns: (transfer none): the configured tmp directory.  Never
 *   %NULL -- falls back to the compiled-in default if the user did
 *   not set one.
 */
const gchar *
lc_attachments_config_get_tmpdir(const LcAttachmentsConfig *ac);

/**
 * lc_attachments_config_get_max_size_mb:
 * @ac: an #LcAttachmentsConfig
 *
 * Returns: per-attachment size cap in megabytes
 */
guint
lc_attachments_config_get_max_size_mb(const LcAttachmentsConfig *ac);

/**
 * lc_attachments_config_get_max_size_bytes:
 * @ac: an #LcAttachmentsConfig
 *
 * Convenience wrapper that returns the size cap expressed in bytes,
 * suitable for comparing against HTTP Content-Length headers.
 *
 * Returns: the size cap in bytes
 */
gint64
lc_attachments_config_get_max_size_bytes(const LcAttachmentsConfig *ac);

/**
 * lc_attachments_config_get_cleanup_after_seconds:
 * @ac: an #LcAttachmentsConfig
 *
 * Returns: age in seconds at which downloaded files become eligible
 *   for TTL-based purging
 */
guint
lc_attachments_config_get_cleanup_after_seconds(const LcAttachmentsConfig *ac);

/**
 * lc_attachments_config_purge_tmpdir:
 * @ac: an #LcAttachmentsConfig
 *
 * Walks the configured tmpdir and deletes per-event subdirectories
 * whose modification time is older than cleanup_after_seconds.
 * Leaves the top-level tmpdir in place.  Safe to call when the
 * tmpdir does not exist, is not a directory, or is not readable --
 * such cases are logged at debug level and skipped.
 *
 * Intended to be invoked at application startup and periodically via
 * cron / heartbeat.  Runs synchronously.
 *
 * Returns: the number of subdirectories successfully purged
 */
guint
lc_attachments_config_purge_tmpdir(const LcAttachmentsConfig *ac);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcAttachmentsConfig,
                              lc_attachments_config_free)

G_END_DECLS
