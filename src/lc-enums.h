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
 * @LC_CRON_PAYLOAD_REPORT: render a template-based report
 * @LC_CRON_PAYLOAD_THREAD_DUMP: capture an in-process stack backtrace
 *
 * Specifies what action a cron job or command performs when triggered.
 */
typedef enum {
    LC_CRON_PAYLOAD_SHELL_COMMAND,
    LC_CRON_PAYLOAD_AI_PROMPT,
    LC_CRON_PAYLOAD_REPORT,
    LC_CRON_PAYLOAD_THREAD_DUMP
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
 * @LC_ROUTING_MODE_AGENT: one session per channel; every room and every
 *   sender shares it, so the agent is a single conversation
 *
 * Controls how inbound messages are mapped to AI sessions.
 *
 * The default suits a bot serving several people in shared rooms, where
 * each person deserves a context of their own.  It is the wrong shape
 * for an orchestrator, whose whole job is carrying one operator's
 * intent into conversations with subordinates: under sender-room each
 * counterparty is a separate context, and a constraint given in one
 * never reaches the others.  LC_ROUTING_MODE_AGENT is that escape
 * hatch, at the cost of serialising turns -- one session processes one
 * message at a time, so three busy rooms take turns instead of running
 * concurrently.
 */
typedef enum {
    LC_ROUTING_MODE_SENDER_ROOM,
    LC_ROUTING_MODE_ROOM,
    LC_ROUTING_MODE_AGENT
} LcRoutingMode;

/**
 * LcAttachmentKind:
 * @LC_ATTACHMENT_KIND_FILE: generic file attachment
 * @LC_ATTACHMENT_KIND_IMAGE: image (PNG, JPEG, GIF, etc.)
 * @LC_ATTACHMENT_KIND_AUDIO: audio file or voice message
 * @LC_ATTACHMENT_KIND_VIDEO: video file or clip
 *
 * Classifies the type of media attached to a message.
 */
typedef enum {
    LC_ATTACHMENT_KIND_FILE,
    LC_ATTACHMENT_KIND_IMAGE,
    LC_ATTACHMENT_KIND_AUDIO,
    LC_ATTACHMENT_KIND_VIDEO
} LcAttachmentKind;

/**
 * LcMessageStatus:
 * @LC_MESSAGE_STATUS_PENDING: message is queued for delivery
 * @LC_MESSAGE_STATUS_SENT: message was sent to the channel
 * @LC_MESSAGE_STATUS_DELIVERED: message was confirmed delivered
 * @LC_MESSAGE_STATUS_FAILED: message delivery failed
 * @LC_MESSAGE_STATUS_EDITED: message was edited after sending
 *
 * Tracks the delivery lifecycle of an outbound message.
 */
typedef enum {
    LC_MESSAGE_STATUS_PENDING,
    LC_MESSAGE_STATUS_SENT,
    LC_MESSAGE_STATUS_DELIVERED,
    LC_MESSAGE_STATUS_FAILED,
    LC_MESSAGE_STATUS_EDITED
} LcMessageStatus;

/**
 * LcChannelCapability:
 * @LC_CHANNEL_CAPABILITY_NONE: no optional capabilities
 * @LC_CHANNEL_CAPABILITY_ATTACHMENTS: channel supports file/media attachments
 * @LC_CHANNEL_CAPABILITY_REACTIONS: channel supports emoji reactions
 * @LC_CHANNEL_CAPABILITY_EDITING: channel supports editing sent messages
 * @LC_CHANNEL_CAPABILITY_TYPING: channel supports typing indicators
 * @LC_CHANNEL_CAPABILITY_PRESENCE: channel supports online/offline presence
 * @LC_CHANNEL_CAPABILITY_THREADING: channel supports threaded replies
 * @LC_CHANNEL_CAPABILITY_RICH_TEXT: channel supports HTML/markdown formatting
  * @LC_CHANNEL_CAPABILITY_POLLS: channel supports message polls
  * @LC_CHANNEL_CAPABILITY_SEND_TEXT: channel supports sending plain text
  * @LC_CHANNEL_CAPABILITY_SEND_HTML: channel supports sending HTML
  * @LC_CHANNEL_CAPABILITY_STEPS: channel can carry the steps of a turn
  *   while it runs -- the tools the model reached for and the prose it
  *   wrote between them.  Distinct from %LC_CHANNEL_CAPABILITY_TYPING,
  *   which says only that something is happening.  Declared by the
  *   channels whose far end can show a step without it landing in the
  *   conversation as a message somebody has to read.
  * @LC_CHANNEL_CAPABILITY_STEER: the far end can ask for a message to be
  *   steered into the turn its session is running
  *   (lc_inbound_message_set_steer()) and be told what became of it
  *   (lc_channel_send_steered()).  Since 0.30.0.
  *
  * Bitfield flags declaring what optional features a channel supports.
 * Channels return these from lc_channel_get_capabilities() so callers
 * can adapt their behavior to the channel's feature set.
 */
typedef enum /*< flags >*/ {
    LC_CHANNEL_CAPABILITY_NONE        = 0,
    LC_CHANNEL_CAPABILITY_ATTACHMENTS = 1 << 0,
    LC_CHANNEL_CAPABILITY_REACTIONS   = 1 << 1,
    LC_CHANNEL_CAPABILITY_EDITING     = 1 << 2,
    LC_CHANNEL_CAPABILITY_TYPING      = 1 << 3,
    LC_CHANNEL_CAPABILITY_PRESENCE    = 1 << 4,
    LC_CHANNEL_CAPABILITY_THREADING   = 1 << 5,
    LC_CHANNEL_CAPABILITY_RICH_TEXT   = 1 << 6,
    LC_CHANNEL_CAPABILITY_POLLS       = 1 << 7,
    LC_CHANNEL_CAPABILITY_SEND_TEXT   = 1 << 8,
    LC_CHANNEL_CAPABILITY_SEND_HTML   = 1 << 9,
    LC_CHANNEL_CAPABILITY_STEPS       = 1 << 10,
    LC_CHANNEL_CAPABILITY_STEER       = 1 << 11
} LcChannelCapability;

/**
 * LcHealthStatus:
 * @LC_HEALTH_STATUS_HEALTHY: component is fully operational
 * @LC_HEALTH_STATUS_DEGRADED: component is operational with issues
 * @LC_HEALTH_STATUS_UNHEALTHY: component is non-functional
 * @LC_HEALTH_STATUS_UNKNOWN: health state cannot be determined
 *
 * Represents the operational health of a channel or component.
 */
typedef enum {
    LC_HEALTH_STATUS_HEALTHY,
    LC_HEALTH_STATUS_DEGRADED,
    LC_HEALTH_STATUS_UNHEALTHY,
    LC_HEALTH_STATUS_UNKNOWN
} LcHealthStatus;

/**
 * LcEmailHtmlHandling:
 * @LC_EMAIL_HTML_RAW_TEXT: strip all HTML tags, keep plain text
 * @LC_EMAIL_HTML_RAW_HTML: keep original HTML
 * @LC_EMAIL_HTML_CONVERT: convert HTML to plain text using converter command
 *
 * Controls how incoming HTML emails are processed before being passed to the AI.
 */
typedef enum {
    LC_EMAIL_HTML_RAW_TEXT,
    LC_EMAIL_HTML_RAW_HTML,
    LC_EMAIL_HTML_CONVERT
} LcEmailHtmlHandling;

/**
 * LcEmailReplyMode:
 * @LC_EMAIL_REPLY_OFF: do not reply to incoming emails
 * @LC_EMAIL_REPLY_TO_SENDER: reply to the original sender (only if whitelisted)
 * @LC_EMAIL_RE: always reply toPLY_FIXED_ADDRESS a fixed address
 *
 * Controls how the channel routes AI responses for incoming emails.
 */
typedef enum {
    LC_EMAIL_REPLY_OFF,
    LC_EMAIL_REPLY_TO_SENDER,
    LC_EMAIL_REPLY_FIXED_ADDRESS
} LcEmailReplyMode;

/**
 * LcQueueOverflowBehavior:
 * @LC_QUEUE_OVERFLOW_REJECT: reject new messages when queue is full (default)
 * @LC_QUEUE_OVERFLOW_DROP_OLDEST: drop oldest queued message to make room
 *
 * Controls what happens when a session's message queue reaches max depth.
 */
typedef enum {
    LC_QUEUE_OVERFLOW_REJECT,
    LC_QUEUE_OVERFLOW_DROP_OLDEST
} LcQueueOverflowBehavior;

/**
 * LcGuardianVerdict:
 * @LC_GUARDIAN_VERDICT_ALLOW: no issues detected, proceed normally
 * @LC_GUARDIAN_VERDICT_WARN: suspicious content, inject advisory context
 * @LC_GUARDIAN_VERDICT_BLOCK: refuse to process, send block reason
 *
 * Verdict returned by guardian evaluators after analyzing a message.
 */
typedef enum {
    LC_GUARDIAN_VERDICT_ALLOW,
    LC_GUARDIAN_VERDICT_WARN,
    LC_GUARDIAN_VERDICT_BLOCK
} LcGuardianVerdict;

/**
 * LcReplyParts:
 * @LC_REPLY_PARTS_END: every part is sent after the turn (the default)
 * @LC_REPLY_PARTS_LIVE: a part is sent when the next tool call starts
 * @LC_REPLY_PARTS_LAST: only the last part is sent
 *
 * When a channel sends the parts of one reply.  An unknown configuration
 * value is reported and means @LC_REPLY_PARTS_END.  The clawtilla channel
 * does not take the setting: each part would wake the agent that asked.
 *
 * Since: 0.53.0
 */
typedef enum {
    LC_REPLY_PARTS_END,
    LC_REPLY_PARTS_LIVE,
    LC_REPLY_PARTS_LAST
} LcReplyParts;

GType lc_queue_overflow_behavior_get_type(void) G_GNUC_CONST;
GType lc_channel_state_get_type(void) G_GNUC_CONST;
GType lc_session_state_get_type(void) G_GNUC_CONST;
GType lc_cron_payload_kind_get_type(void) G_GNUC_CONST;
GType lc_message_origin_get_type(void) G_GNUC_CONST;
GType lc_routing_mode_get_type(void) G_GNUC_CONST;
GType lc_attachment_kind_get_type(void) G_GNUC_CONST;
GType lc_message_status_get_type(void) G_GNUC_CONST;
GType lc_channel_capability_get_type(void) G_GNUC_CONST;
GType lc_health_status_get_type(void) G_GNUC_CONST;
GType lc_email_html_handling_get_type(void) G_GNUC_CONST;
GType lc_email_reply_mode_get_type(void) G_GNUC_CONST;
GType lc_guardian_verdict_get_type(void) G_GNUC_CONST;
GType lc_reply_parts_get_type(void) G_GNUC_CONST;

#define LC_TYPE_QUEUE_OVERFLOW_BEHAVIOR (lc_queue_overflow_behavior_get_type())
#define LC_TYPE_CHANNEL_STATE (lc_channel_state_get_type())
#define LC_TYPE_SESSION_STATE (lc_session_state_get_type())
#define LC_TYPE_CRON_PAYLOAD_KIND (lc_cron_payload_kind_get_type())
#define LC_TYPE_MESSAGE_ORIGIN (lc_message_origin_get_type())
#define LC_TYPE_ROUTING_MODE (lc_routing_mode_get_type())
#define LC_TYPE_ATTACHMENT_KIND (lc_attachment_kind_get_type())
#define LC_TYPE_MESSAGE_STATUS (lc_message_status_get_type())
#define LC_TYPE_CHANNEL_CAPABILITY (lc_channel_capability_get_type())
#define LC_TYPE_HEALTH_STATUS (lc_health_status_get_type())
#define LC_TYPE_EMAIL_HTML_HANDLING (lc_email_html_handling_get_type())
#define LC_TYPE_EMAIL_REPLY_MODE (lc_email_reply_mode_get_type())
#define LC_TYPE_GUARDIAN_VERDICT (lc_guardian_verdict_get_type())
#define LC_TYPE_REPLY_PARTS (lc_reply_parts_get_type())

G_END_DECLS
