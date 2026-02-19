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
            { 0, NULL, NULL }
        };
        GType g_define_type_id = g_enum_register_static("LcRoutingMode", values);
        g_once_init_leave(&g_define_type_id__volatile, g_define_type_id);
    }
    return g_define_type_id__volatile;
}
