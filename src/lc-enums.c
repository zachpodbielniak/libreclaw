/*
 * lc-enums.c - Enumeration type registration for libreclaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/*
 * Suppress -Wdiscarded-qualifiers for this file. The g_once_init_enter
 * pattern used by GLib's enum registration triggers a volatile qualifier
 * warning in gatomic.h — this is a known GLib issue, not a bug in our code.
 */
#pragma GCC diagnostic ignored "-Wdiscarded-qualifiers"

/* Register LcChannelState as a GLib enum type */
GType
lc_channel_state_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_CHANNEL_STATE_DISCONNECTED, "LC_CHANNEL_STATE_DISCONNECTED", "disconnected" },
            { LC_CHANNEL_STATE_CONNECTING, "LC_CHANNEL_STATE_CONNECTING", "connecting" },
            { LC_CHANNEL_STATE_CONNECTED, "LC_CHANNEL_STATE_CONNECTED", "connected" },
            { LC_CHANNEL_STATE_RECONNECTING, "LC_CHANNEL_STATE_RECONNECTING", "reconnecting" },
            { LC_CHANNEL_STATE_ERROR, "LC_CHANNEL_STATE_ERROR", "error" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcChannelState", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcSessionState as a GLib enum type */
GType
lc_session_state_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_SESSION_STATE_IDLE, "LC_SESSION_STATE_IDLE", "idle" },
            { LC_SESSION_STATE_PROCESSING, "LC_SESSION_STATE_PROCESSING", "processing" },
            { LC_SESSION_STATE_ERROR, "LC_SESSION_STATE_ERROR", "error" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcSessionState", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcCronPayloadKind as a GLib enum type */
GType
lc_cron_payload_kind_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_CRON_PAYLOAD_SHELL_COMMAND, "LC_CRON_PAYLOAD_SHELL_COMMAND", "shell-command" },
            { LC_CRON_PAYLOAD_AI_PROMPT, "LC_CRON_PAYLOAD_AI_PROMPT", "ai-prompt" },
            { LC_CRON_PAYLOAD_REPORT, "LC_CRON_PAYLOAD_REPORT", "report" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcCronPayloadKind", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcMessageOrigin as a GLib enum type */
GType
lc_message_origin_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_MESSAGE_ORIGIN_CHANNEL, "LC_MESSAGE_ORIGIN_CHANNEL", "channel" },
            { LC_MESSAGE_ORIGIN_CRON, "LC_MESSAGE_ORIGIN_CRON", "cron" },
            { LC_MESSAGE_ORIGIN_INTERNAL, "LC_MESSAGE_ORIGIN_INTERNAL", "internal" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcMessageOrigin", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcRoutingMode as a GLib enum type */
GType
lc_routing_mode_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_ROUTING_MODE_SENDER_ROOM, "LC_ROUTING_MODE_SENDER_ROOM", "sender-room" },
            { LC_ROUTING_MODE_ROOM, "LC_ROUTING_MODE_ROOM", "room" },
            { LC_ROUTING_MODE_AGENT, "LC_ROUTING_MODE_AGENT", "agent" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcRoutingMode", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcAttachmentKind as a GLib enum type */
GType
lc_attachment_kind_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_ATTACHMENT_KIND_FILE, "LC_ATTACHMENT_KIND_FILE", "file" },
            { LC_ATTACHMENT_KIND_IMAGE, "LC_ATTACHMENT_KIND_IMAGE", "image" },
            { LC_ATTACHMENT_KIND_AUDIO, "LC_ATTACHMENT_KIND_AUDIO", "audio" },
            { LC_ATTACHMENT_KIND_VIDEO, "LC_ATTACHMENT_KIND_VIDEO", "video" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcAttachmentKind", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcMessageStatus as a GLib enum type */
GType
lc_message_status_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_MESSAGE_STATUS_PENDING, "LC_MESSAGE_STATUS_PENDING", "pending" },
            { LC_MESSAGE_STATUS_SENT, "LC_MESSAGE_STATUS_SENT", "sent" },
            { LC_MESSAGE_STATUS_DELIVERED, "LC_MESSAGE_STATUS_DELIVERED", "delivered" },
            { LC_MESSAGE_STATUS_FAILED, "LC_MESSAGE_STATUS_FAILED", "failed" },
            { LC_MESSAGE_STATUS_EDITED, "LC_MESSAGE_STATUS_EDITED", "edited" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcMessageStatus", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcChannelCapability as a GLib flags type */
GType
lc_channel_capability_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GFlagsValue values[] = {
            { LC_CHANNEL_CAPABILITY_NONE, "LC_CHANNEL_CAPABILITY_NONE", "none" },
            { LC_CHANNEL_CAPABILITY_ATTACHMENTS, "LC_CHANNEL_CAPABILITY_ATTACHMENTS", "attachments" },
            { LC_CHANNEL_CAPABILITY_REACTIONS, "LC_CHANNEL_CAPABILITY_REACTIONS", "reactions" },
            { LC_CHANNEL_CAPABILITY_EDITING, "LC_CHANNEL_CAPABILITY_EDITING", "editing" },
            { LC_CHANNEL_CAPABILITY_TYPING, "LC_CHANNEL_CAPABILITY_TYPING", "typing" },
            { LC_CHANNEL_CAPABILITY_PRESENCE, "LC_CHANNEL_CAPABILITY_PRESENCE", "presence" },
            { LC_CHANNEL_CAPABILITY_THREADING, "LC_CHANNEL_CAPABILITY_THREADING", "threading" },
            { LC_CHANNEL_CAPABILITY_RICH_TEXT, "LC_CHANNEL_CAPABILITY_RICH_TEXT", "rich-text" },
            { LC_CHANNEL_CAPABILITY_POLLS, "LC_CHANNEL_CAPABILITY_POLLS", "polls" },
            { LC_CHANNEL_CAPABILITY_SEND_TEXT, "LC_CHANNEL_CAPABILITY_SEND_TEXT", "send-text" },
            { LC_CHANNEL_CAPABILITY_SEND_HTML, "LC_CHANNEL_CAPABILITY_SEND_HTML", "send-html" },
            { LC_CHANNEL_CAPABILITY_STEPS, "LC_CHANNEL_CAPABILITY_STEPS", "steps" },
            { LC_CHANNEL_CAPABILITY_STEER, "LC_CHANNEL_CAPABILITY_STEER", "steer" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_flags_register_static("LcChannelCapability", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcHealthStatus as a GLib enum type */
GType
lc_health_status_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_HEALTH_STATUS_HEALTHY, "LC_HEALTH_STATUS_HEALTHY", "healthy" },
            { LC_HEALTH_STATUS_DEGRADED, "LC_HEALTH_STATUS_DEGRADED", "degraded" },
            { LC_HEALTH_STATUS_UNHEALTHY, "LC_HEALTH_STATUS_UNHEALTHY", "unhealthy" },
            { LC_HEALTH_STATUS_UNKNOWN, "LC_HEALTH_STATUS_UNKNOWN", "unknown" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcHealthStatus", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcEmailHtmlHandling as a GLib enum type */
GType
lc_email_html_handling_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_EMAIL_HTML_RAW_TEXT, "LC_EMAIL_HTML_RAW_TEXT", "raw-text" },
            { LC_EMAIL_HTML_RAW_HTML, "LC_EMAIL_HTML_RAW_HTML", "raw-html" },
            { LC_EMAIL_HTML_CONVERT, "LC_EMAIL_HTML_CONVERT", "convert" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcEmailHtmlHandling", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcEmailReplyMode as a GLib enum type */
GType
lc_email_reply_mode_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_EMAIL_REPLY_OFF, "LC_EMAIL_REPLY_OFF", "off" },
            { LC_EMAIL_REPLY_TO_SENDER, "LC_EMAIL_REPLY_TO_SENDER", "reply-to-sender" },
            { LC_EMAIL_REPLY_FIXED_ADDRESS, "LC_EMAIL_REPLY_FIXED_ADDRESS", "fixed-address" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcEmailReplyMode", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcQueueOverflowBehavior as a GLib enum type */
GType
lc_queue_overflow_behavior_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_QUEUE_OVERFLOW_REJECT, "LC_QUEUE_OVERFLOW_REJECT", "reject" },
            { LC_QUEUE_OVERFLOW_DROP_OLDEST, "LC_QUEUE_OVERFLOW_DROP_OLDEST", "drop-oldest" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcQueueOverflowBehavior", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcGuardianVerdict as a GLib enum type */
GType
lc_guardian_verdict_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_GUARDIAN_VERDICT_ALLOW, "LC_GUARDIAN_VERDICT_ALLOW", "allow" },
            { LC_GUARDIAN_VERDICT_WARN, "LC_GUARDIAN_VERDICT_WARN", "warn" },
            { LC_GUARDIAN_VERDICT_BLOCK, "LC_GUARDIAN_VERDICT_BLOCK", "block" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcGuardianVerdict", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}

/* Register LcReplyParts as a GLib enum type (Since 0.53.0) */
GType
lc_reply_parts_get_type(void)
{
    static volatile gsize g_define_type_id__volatile = 0;

    if (g_once_init_enter(&g_define_type_id__volatile)) {
        static const GEnumValue values[] = {
            { LC_REPLY_PARTS_END, "LC_REPLY_PARTS_END", "end" },
            { LC_REPLY_PARTS_LIVE, "LC_REPLY_PARTS_LIVE", "live" },
            { LC_REPLY_PARTS_LAST, "LC_REPLY_PARTS_LAST", "last" },
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcReplyParts", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}
