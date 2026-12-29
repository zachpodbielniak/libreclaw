/*
 * lc-bridge-proto.c - Bridge protocol codec
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"
#include "bridge/lc-bridge-private.h"

#include <string.h>

G_DEFINE_QUARK (lc-bridge-error-quark, lc_bridge_error)

/* Single source of truth for kind ↔ string mapping.  Order matters:
 * indices must match the LcBridgeFrameKind enum.  Tests cover the
 * symmetry. */
static const gchar * const KIND_STRINGS[] = {
    "unknown",
    "control.hello",
    "control.welcome",
    "control.ping",
    "control.pong",
    "control.bye",
    "control.error",
    "chat.message_in",
    "chat.message_out",
    "chat.typing",
    "chat.room.add",
    "chat.room.remove",
    "mcp.request",
    "mcp.response",
    "mcp.notify",
    "mcp.endpoints_changed",
    "chat.step",
    "agent.failover",
    "chat.steered",
    "chat.session_drop",
    "chat.session_dropped",
    "chat.session_fork",
    "chat.session_forked",
    "chat.reaction",
    "matrix.verification",
    "matrix.verify",
    "matrix.verify_result",
    "matrix.tool",
    "matrix.tool_result",
    "chat.delta",
    "chat.cancel",
    "chat.cancelled",
    "call.ring",
    "call.join",
    "call.refuse",
    "call.place",
    "call.leave",
    "call.state",
    "chat.turn"
};

#define KIND_COUNT G_N_ELEMENTS (KIND_STRINGS)

const gchar *
lc_bridge_frame_kind_to_string (LcBridgeFrameKind kind)
{
    if ((guint) kind >= KIND_COUNT)
        return KIND_STRINGS[LC_BRIDGE_FRAME_UNKNOWN];
    return KIND_STRINGS[kind];
}

LcBridgeFrameKind
lc_bridge_frame_kind_from_string (const gchar *s)
{
    guint i;

    if (s == NULL)
        return LC_BRIDGE_FRAME_UNKNOWN;
    /* Start at index 1 to skip "unknown" — we never want a wire
     * literal of "unknown" to round-trip back to a recognised kind. */
    for (i = 1; i < KIND_COUNT; i++)
    {
        if (strcmp (s, KIND_STRINGS[i]) == 0)
            return (LcBridgeFrameKind) i;
    }
    return LC_BRIDGE_FRAME_UNKNOWN;
}

gboolean
lc_bridge_proto_decode (JsonNode      *envelope,
                        LcBridgeFrame *out_frame,
                        GError       **error)
{
    JsonObject *obj;
    JsonNode   *v_node;
    JsonNode   *kind_node;
    JsonNode   *id_node;
    JsonNode   *payload_node;
    gint64      version_i;
    const gchar *kind_str;

    g_return_val_if_fail (out_frame != NULL, FALSE);

    memset (out_frame, 0, sizeof (*out_frame));
    out_frame->kind = LC_BRIDGE_FRAME_UNKNOWN;

    if (envelope == NULL || JSON_NODE_TYPE (envelope) != JSON_NODE_OBJECT)
    {
        g_set_error_literal (error, LC_BRIDGE_ERROR,
                             LC_BRIDGE_ERROR_MALFORMED,
                             "envelope must be a JSON object");
        return FALSE;
    }

    obj = json_node_get_object (envelope);

    v_node = json_object_get_member (obj, "v");
    if (v_node == NULL || JSON_NODE_TYPE (v_node) != JSON_NODE_VALUE
        || json_node_get_value_type (v_node) != G_TYPE_INT64)
    {
        g_set_error_literal (error, LC_BRIDGE_ERROR,
                             LC_BRIDGE_ERROR_MALFORMED,
                             "missing or non-numeric \"v\"");
        return FALSE;
    }
    version_i = json_node_get_int (v_node);
    if (version_i != LC_BRIDGE_PROTOCOL_VERSION)
    {
        g_set_error (error, LC_BRIDGE_ERROR,
                     LC_BRIDGE_ERROR_VERSION_MISMATCH,
                     "unsupported bridge protocol version %"
                     G_GINT64_FORMAT,
                     version_i);
        return FALSE;
    }
    out_frame->version = (guint) version_i;

    kind_node = json_object_get_member (obj, "kind");
    if (kind_node == NULL || JSON_NODE_TYPE (kind_node) != JSON_NODE_VALUE
        || json_node_get_value_type (kind_node) != G_TYPE_STRING)
    {
        g_set_error_literal (error, LC_BRIDGE_ERROR,
                             LC_BRIDGE_ERROR_MALFORMED,
                             "missing or non-string \"kind\"");
        return FALSE;
    }
    kind_str = json_node_get_string (kind_node);
    out_frame->kind = lc_bridge_frame_kind_from_string (kind_str);

    id_node = json_object_get_member (obj, "id");
    if (id_node != NULL && JSON_NODE_HOLDS_VALUE (id_node))
        out_frame->id = json_node_get_string (id_node);

    payload_node = json_object_get_member (obj, "payload");
    if (payload_node != NULL && JSON_NODE_TYPE (payload_node) == JSON_NODE_OBJECT)
        out_frame->payload = json_node_get_object (payload_node);

    return TRUE;
}

JsonNode *
lc_bridge_proto_encode (LcBridgeFrameKind  kind,
                        const gchar       *id,
                        JsonObject        *payload)
{
    g_autoptr(JsonBuilder) b = json_builder_new ();

    json_builder_begin_object (b);

    json_builder_set_member_name (b, "v");
    json_builder_add_int_value (b, LC_BRIDGE_PROTOCOL_VERSION);

    json_builder_set_member_name (b, "kind");
    json_builder_add_string_value (b, lc_bridge_frame_kind_to_string (kind));

    if (id != NULL)
    {
        json_builder_set_member_name (b, "id");
        json_builder_add_string_value (b, id);
    }

    if (payload != NULL)
    {
        JsonNode *pnode = json_node_new (JSON_NODE_OBJECT);
        json_node_set_object (pnode, payload);
        json_builder_set_member_name (b, "payload");
        json_builder_add_value (b, pnode);
    }

    json_builder_end_object (b);
    return json_builder_get_root (b);
}

JsonNode *
lc_bridge_proto_encode_error (const gchar *id,
                              gint         code,
                              const gchar *message)
{
    g_autoptr(JsonObject) payload = json_object_new ();
    JsonNode *envelope;

    json_object_set_int_member    (payload, "code", code);
    json_object_set_string_member (payload, "message",
                                   message != NULL ? message : "");

    envelope = lc_bridge_proto_encode (LC_BRIDGE_FRAME_CONTROL_ERROR,
                                       id, payload);
    return envelope;
}

/* ── message size ─────────────────────────────────────────────────── */

/* libsoup 3.8's limit on a whole message, next to the older one on a
 * frame.  Looked up by name at run time: which libsoup is running is not
 * settled by the headers of the build. */
#define TOTAL_SIZE_PROPERTY "max-total-message-size"

static gboolean
total_size_can_be_set (SoupWebsocketConnection *connection)
{
    return g_object_class_find_property (G_OBJECT_GET_CLASS (connection),
                                         TOTAL_SIZE_PROPERTY) != NULL;
}

void
lc_bridge_accept_large_messages (SoupWebsocketConnection *connection)
{
    soup_websocket_connection_set_max_incoming_payload_size (
        connection, LC_BRIDGE_MAX_MESSAGE_BYTES);
    if (total_size_can_be_set (connection))
        g_object_set (connection, TOTAL_SIZE_PROPERTY,
                      (guint64) LC_BRIDGE_MAX_MESSAGE_BYTES, NULL);
}

gchar *
lc_bridge_too_large_reason (SoupWebsocketConnection *connection,
                            const GError            *error)
{
    if (!g_error_matches (error, SOUP_WEBSOCKET_ERROR,
                          SOUP_WEBSOCKET_CLOSE_TOO_BIG))
        return NULL;

    /* Fedora 44's libsoup 3.6.6 has 3.8's limit, and its words for it,
     * with 128 KiB compiled in and no property (VENTURE #1100). */
    if (!total_size_can_be_set (connection)
        && strstr (error->message, TOTAL_SIZE_PROPERTY) != NULL)
        return g_strdup_printf (
            "a message was larger than the 128 KiB that this libsoup "
            "(%u.%u.%u) allows a server, a limit it has no setting for; "
            "libsoup 3.8 has one", soup_get_major_version (),
            soup_get_minor_version (), soup_get_micro_version ());

    return g_strdup_printf ("a message was larger than the bridge's limit "
                            "of %d MiB",
                            LC_BRIDGE_MAX_MESSAGE_BYTES / (1024 * 1024));
}
