/*
 * lc-local-channel.h - Local stdin/stdout channel implementation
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

#define LC_TYPE_LOCAL_CHANNEL (lc_local_channel_get_type())

G_DECLARE_FINAL_TYPE(LcLocalChannel, lc_local_channel, LC, LOCAL_CHANNEL, GObject)

/**
 * lc_local_channel_new:
 *
 * Creates a new local channel that reads from stdin and writes to stdout.
 * This channel implements the #LcChannel interface for interactive
 * terminal sessions.
 *
 * Returns: (transfer full): a new #LcLocalChannel
 */
LcLocalChannel *
lc_local_channel_new(void);

/**
 * lc_local_channel_set_prompt:
 * @self: an #LcLocalChannel
 * @prompt: the prompt string to display before reading input
 *
 * Sets the prompt string displayed to the user before each input line.
 * If @prompt is %NULL, no prompt is displayed.
 */
void
lc_local_channel_set_prompt(
    LcLocalChannel *self,
    const gchar    *prompt
);

/**
 * lc_local_channel_get_prompt:
 * @self: an #LcLocalChannel
 *
 * Retrieves the current prompt string.
 *
 * Returns: (transfer none) (nullable): the current prompt string,
 *   or %NULL if no prompt is set
 */
const gchar *
lc_local_channel_get_prompt(LcLocalChannel *self);

G_END_DECLS
