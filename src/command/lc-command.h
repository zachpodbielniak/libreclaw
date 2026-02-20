/*
 * lc-command.h - Boxed type for config-defined bot commands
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

/* LcCronPayloadKind is provided via the libreclaw.h umbrella
 * through lc-enums.h -- reused here since the semantics are
 * identical (shell_command vs ai_prompt). */

G_BEGIN_DECLS

#define LC_TYPE_COMMAND (lc_command_get_type())

GType lc_command_get_type(void) G_GNUC_CONST;

/**
 * lc_command_new:
 * @name: the command name (without the '!' prefix)
 * @description: (nullable): a one-line human-readable description
 * @payload_kind: what kind of action the command performs
 * @payload: the shell command or AI prompt string
 * @channels: (nullable) (array zero-terminated=1): optional list of
 *   channel/room IDs this command is available in, or %NULL for all
 *
 * Creates a new config-defined command definition. Commands are
 * dispatched when an inbound message matches "!@name". The @payload
 * is interpreted according to @payload_kind: for
 * %LC_CRON_PAYLOAD_SHELL_COMMAND it is executed as a shell command
 * (stdout sent as the response), for %LC_CRON_PAYLOAD_AI_PROMPT it
 * is sent through an AI session and the AI's response is returned.
 *
 * If @channels is non-%NULL, the command is only available in the
 * listed rooms/channels. Otherwise it is available everywhere.
 *
 * Returns: (transfer full): a new #LcCommand
 */
LcCommand *
lc_command_new(
    const gchar       *name,
    const gchar       *description,
    LcCronPayloadKind  payload_kind,
    const gchar       *payload,
    const gchar *const *channels
);

/**
 * lc_command_copy:
 * @cmd: an #LcCommand
 *
 * Creates a deep copy of @cmd.
 *
 * Returns: (transfer full): a copy of @cmd
 */
LcCommand *
lc_command_copy(const LcCommand *cmd);

/**
 * lc_command_free:
 * @cmd: (nullable): an #LcCommand, or %NULL
 *
 * Frees the memory associated with @cmd. If @cmd is %NULL, this
 * function does nothing.
 */
void
lc_command_free(LcCommand *cmd);

/**
 * lc_command_get_name:
 * @cmd: an #LcCommand
 *
 * Returns the command name (without the '!' prefix). For example,
 * "healthcheck" for the command invoked as "!healthcheck".
 *
 * Returns: (transfer none): the command name
 */
const gchar *
lc_command_get_name(const LcCommand *cmd);

/**
 * lc_command_get_description:
 * @cmd: an #LcCommand
 *
 * Returns the human-readable description of the command, or %NULL
 * if none was provided.
 *
 * Returns: (transfer none) (nullable): the description
 */
const gchar *
lc_command_get_description(const LcCommand *cmd);

/**
 * lc_command_get_payload_kind:
 * @cmd: an #LcCommand
 *
 * Returns the kind of payload this command carries.
 *
 * Returns: the #LcCronPayloadKind
 */
LcCronPayloadKind
lc_command_get_payload_kind(const LcCommand *cmd);

/**
 * lc_command_get_payload:
 * @cmd: an #LcCommand
 *
 * Returns the payload string -- either a shell command or an AI
 * prompt depending on the payload kind.
 *
 * Returns: (transfer none): the payload string
 */
const gchar *
lc_command_get_payload(const LcCommand *cmd);

/**
 * lc_command_get_channels:
 * @cmd: an #LcCommand
 *
 * Returns the list of channel/room IDs this command is restricted
 * to, or %NULL if the command is available in all channels.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string
 *   array, or %NULL
 */
GStrv
lc_command_get_channels(const LcCommand *cmd);

/**
 * lc_command_is_available_in:
 * @cmd: an #LcCommand
 * @room_id: (nullable): the room ID to check
 *
 * Returns %TRUE if the command is available in @room_id. A command
 * with no channels restriction is available everywhere. If @room_id
 * is %NULL the command is considered available (no room context).
 *
 * Returns: %TRUE if the command should be shown/dispatched
 */
gboolean
lc_command_is_available_in(const LcCommand *cmd, const gchar *room_id);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcCommand, lc_command_free)

G_END_DECLS
