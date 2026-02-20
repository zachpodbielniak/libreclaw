/*
 * lc-command.c - Boxed type for config-defined bot commands
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * _LcCommand:
 *
 * Private structure holding all fields for a single config-defined
 * command. This is a simple boxed type -- no GObject overhead.
 *
 * Commands are parsed from the top-level "commands" YAML section
 * and dispatched when an inbound message matches "!<name>".
 */
struct _LcCommand {
    gchar             *name;         /* command name without '!' prefix */
    gchar             *description;  /* nullable human-readable desc */
    LcCronPayloadKind  payload_kind; /* shell_command or ai_prompt */
    gchar             *payload;      /* the command string or AI prompt */
    GStrv              channels;     /* nullable: restrict to these rooms */
};

G_DEFINE_BOXED_TYPE(LcCommand, lc_command,
                    lc_command_copy,
                    lc_command_free)

/**
 * lc_command_new:
 * @name: the command name (without the '!' prefix)
 * @description: (nullable): a one-line human-readable description
 * @payload_kind: what kind of action the command performs
 * @payload: the shell command or AI prompt string
 * @channels: (nullable) (array zero-terminated=1): optional list of
 *   channel/room IDs, or %NULL for all channels
 *
 * Creates a new config-defined command definition. All string
 * parameters are copied internally.
 *
 * Returns: (transfer full): a newly allocated #LcCommand
 */
LcCommand *
lc_command_new(
    const gchar       *name,
    const gchar       *description,
    LcCronPayloadKind  payload_kind,
    const gchar       *payload,
    const gchar *const *channels
){
    LcCommand *cmd;

    g_return_val_if_fail(name != NULL, NULL);
    g_return_val_if_fail(payload != NULL, NULL);

    cmd = g_slice_new0(LcCommand);
    cmd->name         = g_strdup(name);
    cmd->description  = g_strdup(description);
    cmd->payload_kind = payload_kind;
    cmd->payload      = g_strdup(payload);
    cmd->channels     = channels ? g_strdupv((gchar **)channels) : NULL;

    return cmd;
}

/**
 * lc_command_copy:
 * @cmd: an #LcCommand
 *
 * Creates a deep copy of @cmd.
 *
 * Returns: (transfer full): a new #LcCommand identical to @cmd
 */
LcCommand *
lc_command_copy(const LcCommand *cmd)
{
    g_return_val_if_fail(cmd != NULL, NULL);

    return lc_command_new(cmd->name,
                          cmd->description,
                          cmd->payload_kind,
                          cmd->payload,
                          (const gchar *const *)cmd->channels);
}

/**
 * lc_command_free:
 * @cmd: (nullable): an #LcCommand, or %NULL
 *
 * Frees all memory associated with @cmd. Safe to call with %NULL.
 */
void
lc_command_free(LcCommand *cmd)
{
    if (cmd == NULL)
        return;

    g_free(cmd->name);
    g_free(cmd->description);
    g_free(cmd->payload);
    g_strfreev(cmd->channels);
    g_slice_free(LcCommand, cmd);
}

/**
 * lc_command_get_name:
 * @cmd: an #LcCommand
 *
 * Returns the command name (without the '!' prefix).
 *
 * Returns: (transfer none): the command name
 */
const gchar *
lc_command_get_name(const LcCommand *cmd)
{
    g_return_val_if_fail(cmd != NULL, NULL);
    return cmd->name;
}

/**
 * lc_command_get_description:
 * @cmd: an #LcCommand
 *
 * Returns the human-readable description, or %NULL if not set.
 *
 * Returns: (transfer none) (nullable): the description string
 */
const gchar *
lc_command_get_description(const LcCommand *cmd)
{
    g_return_val_if_fail(cmd != NULL, NULL);
    return cmd->description;
}

/**
 * lc_command_get_payload_kind:
 * @cmd: an #LcCommand
 *
 * Returns the kind of payload this command carries.
 *
 * Returns: the #LcCronPayloadKind
 */
LcCronPayloadKind
lc_command_get_payload_kind(const LcCommand *cmd)
{
    g_return_val_if_fail(cmd != NULL, LC_CRON_PAYLOAD_SHELL_COMMAND);
    return cmd->payload_kind;
}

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
lc_command_get_payload(const LcCommand *cmd)
{
    g_return_val_if_fail(cmd != NULL, NULL);
    return cmd->payload;
}

/**
 * lc_command_get_channels:
 * @cmd: an #LcCommand
 *
 * Returns the list of channel/room IDs this command is restricted
 * to, or %NULL if available everywhere.
 *
 * Returns: (transfer none) (nullable): a %NULL-terminated string array
 */
GStrv
lc_command_get_channels(const LcCommand *cmd)
{
    g_return_val_if_fail(cmd != NULL, NULL);
    return cmd->channels;
}

/**
 * lc_command_is_available_in:
 * @cmd: an #LcCommand
 * @room_id: (nullable): the room ID to check
 *
 * Returns %TRUE if the command is available in @room_id.
 */
gboolean
lc_command_is_available_in(const LcCommand *cmd, const gchar *room_id)
{
    guint i;

    g_return_val_if_fail(cmd != NULL, FALSE);

    /* no restriction -- available everywhere */
    if (cmd->channels == NULL)
        return TRUE;

    /* no room context -- allow */
    if (room_id == NULL)
        return TRUE;

    for (i = 0; cmd->channels[i] != NULL; i++) {
        if (g_strcmp0(cmd->channels[i], room_id) == 0)
            return TRUE;
    }

    return FALSE;
}
