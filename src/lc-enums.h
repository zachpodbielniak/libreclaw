/*
 * lc-enums.h - Enumeration types for libreclaw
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

/**
 * LcChannelState:
 * @LC_CHANNEL_STATE_DISCONNECTED: channel is not connected
 * @LC_CHANNEL_STATE_CONNECTING: channel is connecting
 * @LC_CHANNEL_STATE_CONNECTED: channel is connected and operational
 * @LC_CHANNEL_STATE_RECONNECTING: channel is reconnecting after a failure
 * @LC_CHANNEL_STATE_ERROR: channel encountered an unrecoverable error
 *
 * Represents the connection state of a messaging channel.
 */
typedef enum {
    LC_CHANNEL_STATE_DISCONNECTED,
    LC_CHANNEL_STATE_CONNECTING,
    LC_CHANNEL_STATE_CONNECTED,
    LC_CHANNEL_STATE_RECONNECTING,
    LC_CHANNEL_STATE_ERROR
} LcChannelState;

/**
 * LcSessionState:
 * @LC_SESSION_STATE_IDLE: session is idle, ready for messages
 * @LC_SESSION_STATE_PROCESSING: session is processing a message
 * @LC_SESSION_STATE_ERROR: session encountered an error
 *
 * Represents the processing state of a session.
 */
typedef enum {
    LC_SESSION_STATE_IDLE,
    LC_SESSION_STATE_PROCESSING,
    LC_SESSION_STATE_ERROR
} LcSessionState;

/**
 * LcCronPayloadKind:
 * @LC_CRON_PAYLOAD_SHELL_COMMAND: execute a shell command
 * @LC_CRON_PAYLOAD_AI_PROMPT: send a prompt through an AI session
 *
 * Specifies what action a cron job performs when triggered.
 */
typedef enum {
    LC_CRON_PAYLOAD_SHELL_COMMAND,
    LC_CRON_PAYLOAD_AI_PROMPT
} LcCronPayloadKind;

/**
 * LcMessageOrigin:
 * @LC_MESSAGE_ORIGIN_CHANNEL: message originated from a channel
 * @LC_MESSAGE_ORIGIN_CRON: message originated from a cron job
 * @LC_MESSAGE_ORIGIN_INTERNAL: message originated internally
 *
 * Identifies where a message came from.
 */
typedef enum {
    LC_MESSAGE_ORIGIN_CHANNEL,
    LC_MESSAGE_ORIGIN_CRON,
    LC_MESSAGE_ORIGIN_INTERNAL
} LcMessageOrigin;

/**
 * LcRoutingMode:
 * @LC_ROUTING_MODE_SENDER_ROOM: one session per sender per room (default)
 * @LC_ROUTING_MODE_ROOM: one session per room, all senders share it
 *
 * Controls how inbound messages are mapped to AI sessions.
 */
typedef enum {
    LC_ROUTING_MODE_SENDER_ROOM,
    LC_ROUTING_MODE_ROOM
} LcRoutingMode;

GType lc_channel_state_get_type(void) G_GNUC_CONST;
GType lc_session_state_get_type(void) G_GNUC_CONST;
GType lc_cron_payload_kind_get_type(void) G_GNUC_CONST;
GType lc_message_origin_get_type(void) G_GNUC_CONST;
GType lc_routing_mode_get_type(void) G_GNUC_CONST;

#define LC_TYPE_CHANNEL_STATE (lc_channel_state_get_type())
#define LC_TYPE_SESSION_STATE (lc_session_state_get_type())
#define LC_TYPE_CRON_PAYLOAD_KIND (lc_cron_payload_kind_get_type())
#define LC_TYPE_MESSAGE_ORIGIN (lc_message_origin_get_type())
#define LC_TYPE_ROUTING_MODE (lc_routing_mode_get_type())

G_END_DECLS
