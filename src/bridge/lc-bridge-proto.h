/*
 * lc-bridge-proto.h - Wire codec for the libreclaw bridge protocol
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The bridge protocol is the wire format spoken between a libreclaw
 * server and a remote tool host (e.g. cmacs) over a single full-duplex
 * carrier (typically a WebSocket).  Every message is one JSON envelope
 * of shape:
 *
 *   { "v": 1, "kind": "<kind>", "id": "<corr-id?>", "payload": {...} }
 *
 * "kind" partitions the carrier into three logical planes:
 *
 *   control.*  — handshake, keepalive, lifecycle
 *   chat.*     — bidirectional chat traffic (mirrors LcInboundMessage
 *                / LcOutboundMessage shape)
 *   mcp.*      — opaque MCP JSON-RPC frames addressed to a named
 *                endpoint (so a client can expose multiple MCP servers
 *                over the same bridge)
 *
 * The codec is pure-function (no GObject) so it can be reused on both
 * the server-side LcBridgeChannel and the client-side LcBridgeClient.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * LC_BRIDGE_PROTOCOL_VERSION:
 *
 * Current bridge protocol major version.  Encoded in the "v" field of
 * every envelope.  Bumped only on backwards-incompatible changes.
 */
#define LC_BRIDGE_PROTOCOL_VERSION 1

/**
 * LC_BRIDGE_MAX_MESSAGE_BYTES:
 *
 * The largest message either end of a bridge accepts, 32 MiB.
 * libsoup's own limit is 128 KiB, and it closes the connection on a
 * longer one: a tool result of that size -- a file, a page, a
 * screenshot -- took the whole bridge down with it.
 *
 * Since: 0.47.0
 */
#define LC_BRIDGE_MAX_MESSAGE_BYTES (32 * 1024 * 1024)

/**
 * LcBridgeFrameKind:
 * @LC_BRIDGE_FRAME_UNKNOWN: Unrecognised kind (parser uses this for
 *   forward-compat — receivers should ignore frames they don't know)
 * @LC_BRIDGE_FRAME_CONTROL_HELLO: Client → server: initial handshake
 * @LC_BRIDGE_FRAME_CONTROL_WELCOME: Server → client: handshake reply
 * @LC_BRIDGE_FRAME_CONTROL_PING: Keepalive ping
 * @LC_BRIDGE_FRAME_CONTROL_PONG: Keepalive reply
 * @LC_BRIDGE_FRAME_CONTROL_BYE: Either side: graceful close intent
 * @LC_BRIDGE_FRAME_CONTROL_ERROR: Either side: protocol-level error
 * @LC_BRIDGE_FRAME_CHAT_MESSAGE_IN: Server → client: deliver inbound
 * @LC_BRIDGE_FRAME_CHAT_MESSAGE_OUT: Client → server: post outbound
 * @LC_BRIDGE_FRAME_CHAT_TYPING: Either side: typing indicator
 * @LC_BRIDGE_FRAME_CHAT_ROOM_ADD: Server → client: room joined
 * @LC_BRIDGE_FRAME_CHAT_ROOM_REMOVE: Server → client: room left
 * @LC_BRIDGE_FRAME_MCP_REQUEST: Either side: MCP JSON-RPC request
 * @LC_BRIDGE_FRAME_MCP_RESPONSE: Either side: MCP JSON-RPC response
 * @LC_BRIDGE_FRAME_MCP_NOTIFY: Either side: MCP notification
 * @LC_BRIDGE_FRAME_MCP_ENDPOINTS_CHANGED: Client → server: re-broadcast
 * @LC_BRIDGE_FRAME_CHAT_STEP: Client → server: one step of the turn that
 *   is running -- a tool the model reached for, or the prose it wrote
 *   between two of them.  Telemetry, never a message: it carries no
 *   sender a router could deliver to and no id anything can reply to.
 * @LC_BRIDGE_FRAME_AGENT_FAILOVER: Client → server: the agent moved to a
 *   fallback backend because its own refused (a usage limit, a rate
 *   limit, a sign-out, an outage), or came back to its own.  The payload
 *   is lc_failover_to_json().  Like a step, telemetry, never a message.
 *   Since: 0.29.0
 * @LC_BRIDGE_FRAME_CHAT_STEERED: Client → server: what became of a
 *   chat.message_in that asked to steer (`steer: true`): its
 *   `message_id`, the `room_id`, and `outcome` -- "delivered" or
 *   "indeterminate" (the running turn took it; it starts no turn of its
 *   own) or "refused" (queued as an ordinary message), with a `reason`
 *   when refused.  Sent before anything the refused message's own turn
 *   sends.  Since: 0.30.0
 * @LC_BRIDGE_FRAME_CHAT_SESSION_DROP: Server → client: forget one
 *   session by its `session_key` -- the live session, its stored rows and
 *   its CLI session ids -- so the key's next message starts a fresh
 *   conversation.  Answered with one chat.session_dropped carrying the
 *   request's envelope id.  Since: 0.30.18
 * @LC_BRIDGE_FRAME_CHAT_SESSION_DROPPED: Client → server: the answer to a
 *   chat.session_drop: the `session_key`, `dropped` (a boolean) and, when
 *   nothing was dropped, a `reason` -- "absent" (no such session, which
 *   is not a failure), "busy" (mid-turn; ask again after the turn),
 *   "invalid" (no usable key), "unsupported" (this agent has no session
 *   manager to drop from) or "failed" (with an `error` message).
 *   Since: 0.30.18
 * @LC_BRIDGE_FRAME_CHAT_SESSION_FORK: Server → client: start a new
 *   session `new_key` as a copy of session `from_key` as the turn that
 *   answered message `at_message` left it, resuming that turn's CLI
 *   session with the CLI's own fork.  The source is never written to.
 *   Answered with one chat.session_forked carrying the request's
 *   envelope id.  Since: 0.31.0
 * @LC_BRIDGE_FRAME_CHAT_SESSION_FORKED: Client → server: the answer to a
 *   chat.session_fork: `from_key`, `at_message`, `new_key` echoed, and
 *   `mode` -- "native" (the new session's first turn forks the recorded
 *   CLI session) or "unavailable" with a `reason`: "cli_cannot_fork",
 *   "no_record", "login_gone" or "busy"; or, for a request that cannot be
 *   used at all, "invalid" (with an `error` -- a missing or malformed
 *   member, or a `new_key` already in use), "unsupported" (no session
 *   manager) or "failed" (storage; with an `error`).  Since: 0.31.0
 * @LC_BRIDGE_FRAME_CHAT_REACTION: Either side: an emoji reaction on a
 *   message, `room_id`, `message_id` (the id the daemon gave the
 *   message), `key` (the emoji) and `added` (%FALSE when it is taken
 *   back).  Client → server: the agent reacts (lc_channel_react()).
 *   Server → client: someone reacted, with `sender` and `sender_name`;
 *   the channel emits #LcChannel::reaction-received.  Only sent to a
 *   peer whose control.hello listed the "reactions" feature.
 *   Since: 0.32.0
 * @LC_BRIDGE_FRAME_MATRIX_VERIFICATION: Client → server: one Matrix
 *   device verification flow opened, moved on or ended -- an
 *   lc_verification_to_json() snapshot, with only what the short
 *   authentication string shows.  Sent again after every control.hello
 *   for each flow still open.  Since: 0.42.0
 * @LC_BRIDGE_FRAME_MATRIX_VERIFY: Server → client: the operator asks
 *   for something: `action` `list`, `start` (`user`, `device`?),
 *   `decide` (`id`, `decision`) or `bootstrap` (`password`, `reset`?).
 *   Only sent to a peer whose control.hello listed "matrix_verify".
 *   Since: 0.42.0
 * @LC_BRIDGE_FRAME_MATRIX_VERIFY_RESULT: Client → server: the answer to
 *   one matrix.verify, echoing its envelope id: `action`, `ok`, and
 *   `reason` and `error` when it failed.  Since: 0.42.0
 * @LC_BRIDGE_FRAME_MATRIX_TOOL: Server → client: act in Matrix as the
 *   agent's account: `action` `send`, `rooms`, `history`,
 *   `media_download`, `media_upload` or `react`, with that action's
 *   members (docs/bridge.org, "Matrix tools").  Only sent to a peer
 *   whose control.hello listed "matrix_tools".  Since: 0.44.0
 * @LC_BRIDGE_FRAME_MATRIX_TOOL_RESULT: Client → server: the answer to
 *   one matrix.tool, echoing its envelope id: `action`, `ok`, the
 *   action's answer members, or `reason` and `error` when it failed.
 *   Since: 0.44.0
 * @LC_BRIDGE_FRAME_CHAT_DELTA: Client → server: the next piece of the
 *   reply the running turn is writing, or a tool it started or finished
 *   (#LcReplyDelta): `room_id`, `message_id`, `seq`, `block`, `kind` and
 *   `text`.  Only for a chat.message_in that said `deltas: true`.  Like a
 *   step, telemetry: the reply is still sent as chat.message_out.
 *   Since: 0.49.0
 * @LC_BRIDGE_FRAME_CHAT_CANCEL: Server → client: end the turn that is
 *   running for `room_id`, and only that one; with `message_id`, the turn
 *   that message started or would start.  Answered with one
 *   chat.cancelled carrying the request's envelope id.  Since: 0.49.0
 * @LC_BRIDGE_FRAME_CHAT_CANCELLED: Client → server: the answer to a
 *   chat.cancel: `room_id` and `message_id` echoed, and `outcome`:
 *   "cancelled" (the turn was running), "dropped" (it had not started, and
 *   will end as it starts), "absent" (no such turn), "invalid" or
 *   "unsupported".  Since: 0.49.0
 * @LC_BRIDGE_FRAME_CALL_RING: Client → server: somebody calls the agent:
 *   what #LcCallCarrier::ring carries.  Answered with a call.join or a
 *   call.refuse naming the same `ring`, or with nothing when it rings
 *   out.  Since: 0.50.0
 * @LC_BRIDGE_FRAME_CALL_JOIN: Server → client: join `call` and carry its
 *   media: `token` opens it on a second connection to the link socket
 *   (docs/bridge.org, "Calls"); `ring` when it answers one.  Only sent to
 *   a peer whose control.hello listed "calls".  Since: 0.50.0
 * @LC_BRIDGE_FRAME_CALL_REFUSE: Server → client: turn `ring` down, and
 *   write `text`, when there is one, in its room.  Since: 0.50.0
 * @LC_BRIDGE_FRAME_CALL_PLACE: Server → client: call somebody: `call`,
 *   `room` or `user` or both, and `video`.  Since: 0.50.0
 * @LC_BRIDGE_FRAME_CALL_LEAVE: Server → client: leave `call`; `reason`.
 *   Since: 0.50.0
 * @LC_BRIDGE_FRAME_CALL_STATE: Client → server: `call` moved on: what
 *   #LcCallCarrier::state carries.  Since: 0.50.0
 * @LC_BRIDGE_FRAME_CHAT_TURN: Client → server: a turn that somebody on
 *   another channel started began or ended: `turn`, `running`,
 *   `room_id`, `channel` and `sender`.  Sent again after every
 *   control.hello for each still running.  Since: 0.51.0
 *
 * Enumeration of bridge frame kinds, derived from the "kind" string
 * in the envelope.  Unknown kinds map to %LC_BRIDGE_FRAME_UNKNOWN so
 * callers can decide to ignore or surface them.
 */
typedef enum {
    LC_BRIDGE_FRAME_UNKNOWN = 0,
    LC_BRIDGE_FRAME_CONTROL_HELLO,
    LC_BRIDGE_FRAME_CONTROL_WELCOME,
    LC_BRIDGE_FRAME_CONTROL_PING,
    LC_BRIDGE_FRAME_CONTROL_PONG,
    LC_BRIDGE_FRAME_CONTROL_BYE,
    LC_BRIDGE_FRAME_CONTROL_ERROR,
    LC_BRIDGE_FRAME_CHAT_MESSAGE_IN,
    LC_BRIDGE_FRAME_CHAT_MESSAGE_OUT,
    LC_BRIDGE_FRAME_CHAT_TYPING,
    LC_BRIDGE_FRAME_CHAT_ROOM_ADD,
    LC_BRIDGE_FRAME_CHAT_ROOM_REMOVE,
    LC_BRIDGE_FRAME_MCP_REQUEST,
    LC_BRIDGE_FRAME_MCP_RESPONSE,
    LC_BRIDGE_FRAME_MCP_NOTIFY,
    LC_BRIDGE_FRAME_MCP_ENDPOINTS_CHANGED,
    LC_BRIDGE_FRAME_CHAT_STEP,
    LC_BRIDGE_FRAME_AGENT_FAILOVER,
    LC_BRIDGE_FRAME_CHAT_STEERED,
    LC_BRIDGE_FRAME_CHAT_SESSION_DROP,
    LC_BRIDGE_FRAME_CHAT_SESSION_DROPPED,
    LC_BRIDGE_FRAME_CHAT_SESSION_FORK,
    LC_BRIDGE_FRAME_CHAT_SESSION_FORKED,
    LC_BRIDGE_FRAME_CHAT_REACTION,
    LC_BRIDGE_FRAME_MATRIX_VERIFICATION,
    LC_BRIDGE_FRAME_MATRIX_VERIFY,
    LC_BRIDGE_FRAME_MATRIX_VERIFY_RESULT,
    LC_BRIDGE_FRAME_MATRIX_TOOL,
    LC_BRIDGE_FRAME_MATRIX_TOOL_RESULT,
    LC_BRIDGE_FRAME_CHAT_DELTA,
    LC_BRIDGE_FRAME_CHAT_CANCEL,
    LC_BRIDGE_FRAME_CHAT_CANCELLED,
    LC_BRIDGE_FRAME_CALL_RING,
    LC_BRIDGE_FRAME_CALL_JOIN,
    LC_BRIDGE_FRAME_CALL_REFUSE,
    LC_BRIDGE_FRAME_CALL_PLACE,
    LC_BRIDGE_FRAME_CALL_LEAVE,
    LC_BRIDGE_FRAME_CALL_STATE,
    LC_BRIDGE_FRAME_CHAT_TURN
} LcBridgeFrameKind;

/**
 * LcBridgeFrame:
 *
 * Parsed view of one bridge envelope.  Lifetime semantics: @kind and
 * @version are by-value; @id is %NULL or a string owned by the
 * underlying JsonNode (do not free); @payload is borrowed from the
 * envelope JsonNode and remains valid as long as the envelope does.
 * Callers that need to outlive the envelope must dup what they need.
 */
typedef struct
{
    LcBridgeFrameKind  kind;
    guint              version;
    const gchar       *id;       /* nullable */
    JsonObject        *payload;  /* nullable; borrowed */
} LcBridgeFrame;

/**
 * lc_bridge_frame_kind_to_string:
 * @kind: a frame kind
 *
 * Returns the canonical wire string for @kind, or "unknown" for
 * %LC_BRIDGE_FRAME_UNKNOWN / out-of-range values.
 *
 * Returns: (transfer none): a constant string
 */
const gchar * lc_bridge_frame_kind_to_string (LcBridgeFrameKind kind);

/**
 * lc_bridge_frame_kind_from_string:
 * @s: (nullable): a wire string
 *
 * Reverse of lc_bridge_frame_kind_to_string().  Returns
 * %LC_BRIDGE_FRAME_UNKNOWN for unrecognised or %NULL inputs.
 *
 * Returns: the matching kind
 */
LcBridgeFrameKind lc_bridge_frame_kind_from_string (const gchar *s);

/**
 * lc_bridge_proto_decode:
 * @envelope: (transfer none): a top-level JsonNode (must be an object)
 * @out_frame: (out caller-allocates): receives the parsed view; the
 *   borrowed pointers inside remain valid as long as @envelope does
 * @error: (nullable): return location for a #GError
 *
 * Parses one bridge envelope.  Validates the version, looks up the
 * kind, and exposes the payload object.  Returns %FALSE on malformed
 * input (non-object root, missing "kind", unsupported "v").
 *
 * Forward compatibility: kinds not recognised by this build set
 * @out_frame->kind to %LC_BRIDGE_FRAME_UNKNOWN but still succeed —
 * receivers should ignore those frames rather than disconnect.
 *
 * Returns: %TRUE on success
 */
gboolean lc_bridge_proto_decode (JsonNode       *envelope,
                                 LcBridgeFrame  *out_frame,
                                 GError        **error);

/**
 * lc_bridge_proto_encode:
 * @kind: the frame kind to send (must not be %LC_BRIDGE_FRAME_UNKNOWN)
 * @id: (nullable): correlation id, or %NULL
 * @payload: (nullable) (transfer none): payload object; will be
 *   copied (by reference; the result holds a fresh JsonObject ref)
 *
 * Builds a JsonNode envelope ready to ship on the wire.  The
 * returned node has the kind serialised via
 * lc_bridge_frame_kind_to_string().
 *
 * Returns: (transfer full): a newly allocated JsonNode of object type
 */
JsonNode * lc_bridge_proto_encode (LcBridgeFrameKind  kind,
                                   const gchar       *id,
                                   JsonObject        *payload);

/**
 * lc_bridge_proto_encode_error:
 * @id: (nullable): correlation id to echo, or %NULL
 * @code: numeric error code
 * @message: human-readable error message
 *
 * Convenience wrapper for the common case of constructing a
 * %LC_BRIDGE_FRAME_CONTROL_ERROR envelope.
 *
 * Returns: (transfer full): a JsonNode object envelope
 */
JsonNode * lc_bridge_proto_encode_error (const gchar *id,
                                         gint         code,
                                         const gchar *message);

/**
 * LC_BRIDGE_ERROR:
 *
 * Error domain for bridge-protocol parsing errors.
 */
#define LC_BRIDGE_ERROR (lc_bridge_error_quark ())
GQuark lc_bridge_error_quark (void);

/**
 * LcBridgeError:
 * @LC_BRIDGE_ERROR_MALFORMED: Envelope JSON does not conform to
 *   { v, kind, id?, payload? }
 * @LC_BRIDGE_ERROR_VERSION_MISMATCH: Envelope "v" not supported
 * @LC_BRIDGE_ERROR_INVALID_PAYLOAD: Kind-specific payload check failed
 * @LC_BRIDGE_ERROR_AUTH_REQUIRED: Authentication missing / invalid
 * @LC_BRIDGE_ERROR_UNAUTHORISED: Authenticated but lacks required scope
 * @LC_BRIDGE_ERROR_TRANSPORT: Underlying carrier failure
 */
typedef enum {
    LC_BRIDGE_ERROR_MALFORMED,
    LC_BRIDGE_ERROR_VERSION_MISMATCH,
    LC_BRIDGE_ERROR_INVALID_PAYLOAD,
    LC_BRIDGE_ERROR_AUTH_REQUIRED,
    LC_BRIDGE_ERROR_UNAUTHORISED,
    LC_BRIDGE_ERROR_TRANSPORT
} LcBridgeError;

G_END_DECLS
