/*
 * test-bridge-proto.c - Unit tests for the bridge envelope codec
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* ── helpers ──────────────────────────────────────────────────────── */

static JsonObject *
make_payload (const gchar *key, const gchar *value)
{
    JsonObject *o = json_object_new ();
    json_object_set_string_member (o, key, value);
    return o;
}

static JsonNode *
parse (const gchar *str)
{
    g_autoptr(JsonParser) p = json_parser_new ();
    g_assert_true (json_parser_load_from_data (p, str, -1, NULL));
    return json_node_copy (json_parser_get_root (p));
}

/* ── kind round-trip ──────────────────────────────────────────────── */

static void
test_kind_round_trip (void)
{
    LcBridgeFrameKind k;

    /* Every defined kind (skip UNKNOWN at index 0) must round-trip
     * through its wire string. */
    for (k = LC_BRIDGE_FRAME_CONTROL_HELLO;
         k <= LC_BRIDGE_FRAME_MCP_ENDPOINTS_CHANGED; k++)
    {
        const gchar *s = lc_bridge_frame_kind_to_string (k);
        g_assert_nonnull (s);
        g_assert_cmpstr (s, !=, "unknown");
        g_assert_cmpint (lc_bridge_frame_kind_from_string (s), ==, k);
    }
}

static void
test_kind_unknown (void)
{
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("not-a-real-kind"),
                     ==, LC_BRIDGE_FRAME_UNKNOWN);
    g_assert_cmpint (lc_bridge_frame_kind_from_string (NULL),
                     ==, LC_BRIDGE_FRAME_UNKNOWN);
    /* "unknown" must NOT round-trip back to KNOWN — protects against
     * accidental kind-name collisions. */
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("unknown"),
                     ==, LC_BRIDGE_FRAME_UNKNOWN);
}

/* ── encode → decode ──────────────────────────────────────────────── */

static void
test_encode_decode_with_payload (void)
{
    g_autoptr(JsonObject) payload = make_payload ("greeting", "hi");
    g_autoptr(JsonNode) env =
        lc_bridge_proto_encode (LC_BRIDGE_FRAME_CONTROL_HELLO, "42",
                                 payload);
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_true (lc_bridge_proto_decode (env, &f, &error));
    g_assert_no_error (error);
    g_assert_cmpint (f.kind, ==, LC_BRIDGE_FRAME_CONTROL_HELLO);
    g_assert_cmpuint (f.version, ==, LC_BRIDGE_PROTOCOL_VERSION);
    g_assert_cmpstr (f.id, ==, "42");
    g_assert_nonnull (f.payload);
    g_assert_cmpstr (json_object_get_string_member (f.payload, "greeting"),
                     ==, "hi");
}

static void
test_encode_no_id_no_payload (void)
{
    g_autoptr(JsonNode) env =
        lc_bridge_proto_encode (LC_BRIDGE_FRAME_CONTROL_PING, NULL, NULL);
    JsonObject *obj = json_node_get_object (env);

    g_assert_false (json_object_has_member (obj, "id"));
    g_assert_false (json_object_has_member (obj, "payload"));
    g_assert_cmpstr (json_object_get_string_member (obj, "kind"), ==,
                     "control.ping");
    g_assert_cmpint (json_object_get_int_member (obj, "v"), ==,
                     LC_BRIDGE_PROTOCOL_VERSION);
}

/* ── error-path checks ────────────────────────────────────────────── */

static void
test_decode_rejects_non_object (void)
{
    g_autoptr(JsonNode) bad = parse ("[1,2,3]");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (bad, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_MALFORMED);
}

static void
test_decode_rejects_missing_kind (void)
{
    g_autoptr(JsonNode) bad = parse ("{\"v\": 1}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (bad, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_MALFORMED);
}

static void
test_decode_rejects_bad_version (void)
{
    g_autoptr(JsonNode) bad = parse ("{\"v\": 999, \"kind\":\"control.ping\"}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (bad, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_VERSION_MISMATCH);
}

static void
test_decode_unknown_kind_is_forward_compat (void)
{
    g_autoptr(JsonNode) env = parse (
        "{\"v\": 1, \"kind\": \"future.something\", \"payload\": {}}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    /* Unknown kinds must SUCCEED but mark f.kind as UNKNOWN — receivers
     * choose whether to drop or NACK. */
    g_assert_true (lc_bridge_proto_decode (env, &f, &error));
    g_assert_cmpint (f.kind, ==, LC_BRIDGE_FRAME_UNKNOWN);
}

/* ── error envelope shortcut ──────────────────────────────────────── */

static void
test_encode_error_envelope (void)
{
    g_autoptr(JsonNode) env =
        lc_bridge_proto_encode_error ("corr-7", 42, "boom");
    JsonObject *obj = json_node_get_object (env);
    JsonObject *payload;

    g_assert_cmpstr (json_object_get_string_member (obj, "kind"), ==,
                     "control.error");
    g_assert_cmpstr (json_object_get_string_member (obj, "id"), ==, "corr-7");
    payload = json_object_get_object_member (obj, "payload");
    g_assert_nonnull (payload);
    g_assert_cmpint (json_object_get_int_member    (payload, "code"), ==, 42);
    g_assert_cmpstr (json_object_get_string_member (payload, "message"), ==,
                     "boom");
}

static void
test_encode_error_null_message (void)
{
    /* Null message should land as empty string, not crash. */
    g_autoptr(JsonNode) env = lc_bridge_proto_encode_error (NULL, 0, NULL);
    JsonObject *obj = json_node_get_object (env);
    JsonObject *payload;

    g_assert_false (json_object_has_member (obj, "id"));
    payload = json_object_get_object_member (obj, "payload");
    g_assert_nonnull (payload);
    g_assert_cmpstr (json_object_get_string_member (payload, "message"), ==,
                     "");
}

/* ── extended edge cases ──────────────────────────────────────────── */

static void
test_kind_to_string_out_of_range (void)
{
    /* Negative is a valid enum slot if cast; pass an integer way past
     * the last known kind and confirm we fall back to "unknown". */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string ((LcBridgeFrameKind) 9999),
                     ==, "unknown");
}

static void
test_kind_to_string_unknown_index (void)
{
    /* Index 0 (UNKNOWN) maps to the literal "unknown". */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_UNKNOWN),
                     ==, "unknown");
}

static void
test_kind_from_string_empty (void)
{
    g_assert_cmpint (lc_bridge_frame_kind_from_string (""),
                     ==, LC_BRIDGE_FRAME_UNKNOWN);
}

static void
test_encode_empty_string_id (void)
{
    /* Empty string id is NOT NULL — it should serialise as an empty
     * "id" field, distinct from omitting it altogether. */
    g_autoptr(JsonNode) env =
        lc_bridge_proto_encode (LC_BRIDGE_FRAME_CONTROL_PING, "", NULL);
    JsonObject *obj = json_node_get_object (env);

    g_assert_true (json_object_has_member (obj, "id"));
    g_assert_cmpstr (json_object_get_string_member (obj, "id"), ==, "");
}

static void
test_encode_decode_roundtrip_all_kinds (void)
{
    LcBridgeFrameKind k;

    for (k = LC_BRIDGE_FRAME_CONTROL_HELLO;
         k <= LC_BRIDGE_FRAME_MCP_ENDPOINTS_CHANGED; k++)
    {
        g_autoptr(JsonObject) payload = make_payload ("k", "v");
        g_autofree gchar *id = g_strdup_printf ("id-%d", (int) k);
        g_autoptr(JsonNode) env =
            lc_bridge_proto_encode (k, id, payload);
        LcBridgeFrame f;
        g_autoptr(GError) error = NULL;

        g_assert_true (lc_bridge_proto_decode (env, &f, &error));
        g_assert_no_error (error);
        g_assert_cmpint (f.kind, ==, k);
        g_assert_cmpstr (f.id,  ==, id);
        g_assert_nonnull (f.payload);
        g_assert_cmpstr (json_object_get_string_member (f.payload, "k"),
                          ==, "v");
    }
}

static void
test_decode_extra_unknown_fields_ignored (void)
{
    /* Forward-compat: receivers must tolerate unknown top-level keys
     * (e.g. trace ids added in a future version). */
    g_autoptr(JsonNode) env = parse (
        "{\"v\":1, \"kind\":\"control.ping\", "
        " \"id\":\"abc\", \"trace_id\":\"future\", \"extra\": 123 }");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_true (lc_bridge_proto_decode (env, &f, &error));
    g_assert_cmpint (f.kind, ==, LC_BRIDGE_FRAME_CONTROL_PING);
    g_assert_cmpstr (f.id,   ==, "abc");
}

static void
test_decode_id_non_string_treated_as_absent (void)
{
    /* Wire spec is "id is string-or-absent"; an integer id is
     * tolerated (decode succeeds) but we don't surface it.  The
     * stricter check is that we don't crash. */
    g_autoptr(JsonNode) env = parse (
        "{\"v\":1, \"kind\":\"control.ping\", \"id\": 42 }");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_true (lc_bridge_proto_decode (env, &f, &error));
    g_assert_cmpint (f.kind, ==, LC_BRIDGE_FRAME_CONTROL_PING);
    /* json_node_get_string on a non-string value returns NULL, which
     * is the same as id being absent.  We treat them the same — the
     * point is no crash on malformed-but-parseable JSON. */
    g_assert_null (f.id);
}

static void
test_decode_payload_non_object_ignored (void)
{
    g_autoptr(JsonNode) env = parse (
        "{\"v\":1, \"kind\":\"control.ping\", \"payload\": \"oops\" }");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_true (lc_bridge_proto_decode (env, &f, &error));
    /* Non-object payload is silently dropped to NULL. */
    g_assert_null (f.payload);
}

static void
test_decode_payload_array_ignored (void)
{
    g_autoptr(JsonNode) env = parse (
        "{\"v\":1, \"kind\":\"control.ping\", \"payload\": [1,2,3] }");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_true (lc_bridge_proto_decode (env, &f, &error));
    g_assert_null (f.payload);
}

static void
test_decode_null_envelope (void)
{
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (NULL, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_MALFORMED);
}

static void
test_decode_v_zero_rejected (void)
{
    g_autoptr(JsonNode) env = parse ("{\"v\":0, \"kind\":\"control.ping\"}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (env, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_VERSION_MISMATCH);
}

static void
test_decode_v_string_rejected (void)
{
    g_autoptr(JsonNode) env = parse ("{\"v\":\"1\", \"kind\":\"control.ping\"}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (env, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_MALFORMED);
}

static void
test_decode_kind_non_string_rejected (void)
{
    g_autoptr(JsonNode) env = parse ("{\"v\":1, \"kind\": 7}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (env, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_MALFORMED);
}

static void
test_decode_empty_object_rejected (void)
{
    g_autoptr(JsonNode) env = parse ("{}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_false (lc_bridge_proto_decode (env, &f, &error));
    g_assert_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_MALFORMED);
}

static void
test_decode_minimal_valid (void)
{
    /* Smallest legal envelope. */
    g_autoptr(JsonNode) env = parse ("{\"v\":1, \"kind\":\"control.bye\"}");
    LcBridgeFrame f;
    g_autoptr(GError) error = NULL;

    g_assert_true (lc_bridge_proto_decode (env, &f, &error));
    g_assert_cmpint (f.kind, ==, LC_BRIDGE_FRAME_CONTROL_BYE);
    g_assert_null   (f.id);
    g_assert_null   (f.payload);
}

static void
test_error_quark_stable (void)
{
    /* The quark must be a stable non-zero value (used by g_error_matches). */
    g_assert_cmpuint ((guint) lc_bridge_error_quark (), !=, 0);
    g_assert_cmpuint ((guint) LC_BRIDGE_ERROR,
                      ==, (guint) lc_bridge_error_quark ());
}

/* ── turn steps ───────────────────────────────────────────────────── */

/*
 * The kind table is positional, so a name inserted rather than appended
 * silently renames every kind after it -- an agent would then send
 * `chat.step` and be understood as `mcp.request`.  Round-tripping every
 * value is what makes that a test failure rather than a mystery on a
 * mixed-version fleet.
 */
static void
test_every_frame_kind_round_trips (void)
{
    LcBridgeFrameKind kind;

    for (kind = LC_BRIDGE_FRAME_UNKNOWN;
         kind <= LC_BRIDGE_FRAME_MATRIX_VERIFY_RESULT;
         kind++)
    {
        const gchar *name = lc_bridge_frame_kind_to_string (kind);

        g_assert_nonnull (name);
        g_assert_cmpint (lc_bridge_frame_kind_from_string (name), ==, kind);
    }

    /*
     * And the two that pin the ends, so a table that round-tripped
     * while being uniformly shifted would still fail.
     */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_STEP),
                     ==, "chat.step");
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_AGENT_FAILOVER),
                     ==, "agent.failover");
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_STEERED),
                     ==, "chat.steered");
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("chat.steered"),
                     ==, LC_BRIDGE_FRAME_CHAT_STEERED);
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_TYPING),
                     ==, "chat.typing");

    /* The session-drop pair (Since 0.30.18), the new far end. */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_SESSION_DROP),
                     ==, "chat.session_drop");
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_SESSION_DROPPED),
                     ==, "chat.session_dropped");
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("chat.session_dropped"),
                     ==, LC_BRIDGE_FRAME_CHAT_SESSION_DROPPED);

    /* The session-fork pair (Since 0.31.0) */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_SESSION_FORK),
                     ==, "chat.session_fork");
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_SESSION_FORKED),
                     ==, "chat.session_forked");
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("chat.session_fork"),
                     ==, LC_BRIDGE_FRAME_CHAT_SESSION_FORK);

    /* Reactions (Since 0.32.0). */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_REACTION),
                     ==, "chat.reaction");
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("chat.reaction"),
                     ==, LC_BRIDGE_FRAME_CHAT_REACTION);

    /* Matrix device verification (Since 0.42.0), the new far end. */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_MATRIX_VERIFICATION),
                     ==, "matrix.verification");
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("matrix.verify"),
                     ==, LC_BRIDGE_FRAME_MATRIX_VERIFY);
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_MATRIX_VERIFY_RESULT),
                     ==, "matrix.verify_result");
    /* Matrix tools (Since 0.44.0, VENTURE #735), the new far end. */
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("matrix.tool"),
                     ==, LC_BRIDGE_FRAME_MATRIX_TOOL);
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_MATRIX_TOOL_RESULT),
                     ==, "matrix.tool_result");
    /* A reply as it is written (Since 0.49.0, VENTURE #1047), the new far end. */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_DELTA),
                     ==, "chat.delta");
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("chat.cancel"),
                     ==, LC_BRIDGE_FRAME_CHAT_CANCEL);
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_CANCELLED),
                     ==, "chat.cancelled");
    /* Calls (Since 0.50.0, VENTURE #1050), the new far end. */
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CALL_RING),
                     ==, "call.ring");
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("call.join"),
                     ==, LC_BRIDGE_FRAME_CALL_JOIN);
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("call.refuse"),
                     ==, LC_BRIDGE_FRAME_CALL_REFUSE);
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("call.place"),
                     ==, LC_BRIDGE_FRAME_CALL_PLACE);
    g_assert_cmpint (lc_bridge_frame_kind_from_string ("call.leave"),
                     ==, LC_BRIDGE_FRAME_CALL_LEAVE);
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CALL_STATE),
                     ==, "call.state");
    g_assert_cmpstr (lc_bridge_frame_kind_to_string (LC_BRIDGE_FRAME_CHAT_TURN),
                     ==, "chat.turn");
    g_assert_cmpstr (lc_bridge_frame_kind_to_string ((LcBridgeFrameKind) (LC_BRIDGE_FRAME_CHAT_TURN + 1)),
                     ==, "unknown");
}

static void
test_a_turn_step_carries_what_it_was_given (void)
{
    g_autoptr(LcTurnStep) step =
        lc_turn_step_new (LC_TURN_STEP_TOOL, NULL, "Bash", "make test", TRUE);
    g_autoptr(LcTurnStep) copy = lc_turn_step_copy (step);

    g_assert_cmpint (lc_turn_step_get_kind (copy), ==, LC_TURN_STEP_TOOL);
    g_assert_cmpstr (lc_turn_step_get_tool_name (copy), ==, "Bash");
    g_assert_cmpstr (lc_turn_step_get_detail (copy), ==, "make test");
    g_assert_true (lc_turn_step_get_failed (copy));
    g_assert_null (lc_turn_step_get_text (copy));
}

/*
 * An unrecognised spelling reads as status, not as text.
 *
 * Zero is a real member of the enum, and text is the kind a reader
 * renders in the agent's own voice -- a step a build does not
 * understand being drawn as the agent's prose is the wrong direction to
 * be wrong in.
 */
static void
test_an_unknown_step_kind_reads_as_status (void)
{
    LcTurnStepKind kind;

    for (kind = LC_TURN_STEP_TEXT; kind <= LC_TURN_STEP_STATUS; kind++)
    {
        const gchar *name = lc_turn_step_kind_to_string (kind);

        g_assert_cmpint (lc_turn_step_kind_from_string (name), ==, kind);
    }

    g_assert_cmpint (lc_turn_step_kind_from_string ("telepathy"), ==,
                     LC_TURN_STEP_STATUS);
    g_assert_cmpint (lc_turn_step_kind_from_string (NULL), ==,
                     LC_TURN_STEP_STATUS);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/lc/bridge/proto/kind/round-trip",
                     test_kind_round_trip);
    g_test_add_func ("/lc/bridge/proto/kind/unknown",
                     test_kind_unknown);
    g_test_add_func ("/lc/bridge/proto/kind/to-string-out-of-range",
                     test_kind_to_string_out_of_range);
    g_test_add_func ("/lc/bridge/proto/kind/to-string-unknown-index",
                     test_kind_to_string_unknown_index);
    g_test_add_func ("/lc/bridge/proto/kind/from-string-empty",
                     test_kind_from_string_empty);

    g_test_add_func ("/lc/bridge/proto/encode/with-payload",
                     test_encode_decode_with_payload);
    g_test_add_func ("/lc/bridge/proto/encode/no-id-no-payload",
                     test_encode_no_id_no_payload);
    g_test_add_func ("/lc/bridge/proto/encode/empty-string-id",
                     test_encode_empty_string_id);
    g_test_add_func ("/lc/bridge/proto/encode/decode-roundtrip-all-kinds",
                     test_encode_decode_roundtrip_all_kinds);
    g_test_add_func ("/lc/bridge/proto/encode/error-envelope",
                     test_encode_error_envelope);
    g_test_add_func ("/lc/bridge/proto/encode/error-null-message",
                     test_encode_error_null_message);

    g_test_add_func ("/lc/bridge/proto/decode/rejects-non-object",
                     test_decode_rejects_non_object);
    g_test_add_func ("/lc/bridge/proto/decode/rejects-missing-kind",
                     test_decode_rejects_missing_kind);
    g_test_add_func ("/lc/bridge/proto/decode/rejects-bad-version",
                     test_decode_rejects_bad_version);
    g_test_add_func ("/lc/bridge/proto/decode/unknown-kind-forward-compat",
                     test_decode_unknown_kind_is_forward_compat);
    g_test_add_func ("/lc/bridge/proto/decode/extra-unknown-fields-ignored",
                     test_decode_extra_unknown_fields_ignored);
    g_test_add_func ("/lc/bridge/proto/decode/id-non-string-treated-as-absent",
                     test_decode_id_non_string_treated_as_absent);
    g_test_add_func ("/lc/bridge/proto/decode/payload-non-object-ignored",
                     test_decode_payload_non_object_ignored);
    g_test_add_func ("/lc/bridge/proto/decode/payload-array-ignored",
                     test_decode_payload_array_ignored);
    g_test_add_func ("/lc/bridge/proto/decode/null-envelope",
                     test_decode_null_envelope);
    g_test_add_func ("/lc/bridge/proto/decode/v-zero-rejected",
                     test_decode_v_zero_rejected);
    g_test_add_func ("/lc/bridge/proto/decode/v-string-rejected",
                     test_decode_v_string_rejected);
    g_test_add_func ("/lc/bridge/proto/decode/kind-non-string-rejected",
                     test_decode_kind_non_string_rejected);
    g_test_add_func ("/lc/bridge/proto/decode/empty-object-rejected",
                     test_decode_empty_object_rejected);
    g_test_add_func ("/lc/bridge/proto/decode/minimal-valid",
                     test_decode_minimal_valid);

    g_test_add_func ("/lc/bridge/proto/kinds/round-trip",
                     test_every_frame_kind_round_trips);
    g_test_add_func ("/lc/bridge/proto/step/carries",
                     test_a_turn_step_carries_what_it_was_given);
    g_test_add_func ("/lc/bridge/proto/step/unknown-is-status",
                     test_an_unknown_step_kind_reads_as_status);
    g_test_add_func ("/lc/bridge/proto/error-quark/stable",
                     test_error_quark_stable);

    return g_test_run ();
}
