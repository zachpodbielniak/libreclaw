/*
 * test-device-verifier.c - LcVerification snapshots show only safe text
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #595 review (M1): a verification snapshot carries strings the
 * other side chose -- user id, device id, room id, a cancellation's
 * reason -- to a terminal (`libreclaw matrix-verify`), a decision card
 * (the clawtilla link), the log and the audit log.  None of them may
 * carry a control character or a mark that reorders text.  Every build
 * runs these: the snapshot type is liblc's.
 */

#include "libreclaw.h"

#include <string.h>

/* No C0, DEL, C1, ESC or bidi/zero-width character anywhere in @s. */
static void
assert_printable(const gchar *s)
{
    const gchar *p;

    g_assert_nonnull(s);
    g_assert_true(g_utf8_validate(s, -1, NULL));
    for (p = s; *p != '\0'; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);

        g_assert_false(c < 0x20 || c == 0x7F || (c >= 0x80 && c <= 0x9F));
        g_assert_false((c >= 0x200B && c <= 0x200F) ||
                       (c >= 0x202A && c <= 0x202E) ||
                       (c >= 0x2060 && c <= 0x2069) || c == 0xFEFF);
    }
}

static void
check_escape(
    const gchar *in,
    const gchar *expected
){
    g_autofree gchar *out = lc_verification_escape(in);

    g_assert_cmpstr(out, ==, expected);
}

/* The escaping itself: what is replaced, by what, and what is kept. */
static void
test_escape(void)
{
    /* Ordinary ids, and emoji, come back as they were. */
    check_escape("@alice:example.org", "@alice:example.org");
    check_escape("ABCDEFGHIJ", "ABCDEFGHIJ");
    check_escape("\xF0\x9F\x90\xB6 Dog", "\xF0\x9F\x90\xB6 Dog");
    check_escape("", "");
    g_assert_null(lc_verification_escape(NULL));

    /* A terminal escape and a carriage return: a device id that would
     * clear the screen and overwrite the line it is on. */
    check_escape("DEV\x1b[2J\rTRUSTED", "DEV\\x1B[2J\\x0DTRUSTED");
    check_escape("a\nb\tc\x7f", "a\\x0Ab\\x09c\\x7F");
    /* C1 controls (CSI as one character) and a byte that is not UTF-8. */
    check_escape("x\xC2\x9By", "x\\x9By");
    check_escape("x\xFFy", "x\\xFFy");
    /* Text that reorders or hides itself. */
    check_escape("\xE2\x80\xAE" "evil", "\\u{202E}evil");
    check_escape("a\xE2\x80\x8B" "b", "a\\u{200B}b");
    check_escape("\xE2\x81\xA6x\xE2\x81\xA9", "\\u{2066}x\\u{2069}");
    /* A backslash cannot fake an escape. */
    check_escape("\\x1B", "\\\\x1B");
}

/*
 * A snapshot takes the escaped form of everything the other side chose,
 * so every consumer -- the getters, the link's JSON -- shows only that.
 */
static void
test_snapshot_is_safe(void)
{
    g_autoptr(LcVerification) v = NULL;
    g_autoptr(JsonObject) json = NULL;
    g_autoptr(JsonGenerator) gen = json_generator_new();
    g_autoptr(JsonNode) node = NULL;
    g_autofree gchar *text = NULL;

    v = lc_verification_new("id\x1b", "matrix",
                            LC_VERIFICATION_STATE_CANCELLED,
                            "@mallory\r:example.org", "DEV\x1b[2J\rALICEDEV",
                            "!room\xE2\x80\xAE:example.org", FALSE);
    lc_verification_set_cancelled(v, "m.user\x1b", "go \x1b[31maway\r");

    assert_printable(lc_verification_get_id(v));
    assert_printable(lc_verification_get_other_user_id(v));
    assert_printable(lc_verification_get_other_device_id(v));
    assert_printable(lc_verification_get_room_id(v));
    assert_printable(lc_verification_get_cancel_code(v));
    assert_printable(lc_verification_get_cancel_reason(v));
    g_assert_cmpstr(lc_verification_get_other_device_id(v), ==,
                    "DEV\\x1B[2J\\x0DALICEDEV");

    json = lc_verification_to_json(v);
    node = json_node_init_object(json_node_alloc(), json);
    json_generator_set_root(gen, node);
    text = json_generator_to_data(gen, NULL);
    /* JSON would escape ESC as \u001b anyway; what matters is that the
     * decoded values -- what a card shows -- are clean. */
    assert_printable(json_object_get_string_member(json, "other_device"));
    assert_printable(json_object_get_string_member(json, "other_user"));
    assert_printable(json_object_get_string_member(json, "cancel_reason"));
    g_assert_null(strstr(text, "\\u001b"));
}

/*
 * A hint (the peer verifies in plaintext) is carried by the snapshot,
 * escaped, and on the link as `hint`; a decision on a flow that ended so
 * answers with its own wire reason, not a generic one.
 */
static void
test_hint_and_reason(void)
{
    g_autoptr(LcVerification) v = NULL;
    g_autoptr(JsonObject) json = NULL;
    g_autoptr(GError) error = NULL;

    v = lc_verification_new("id", "matrix", LC_VERIFICATION_STATE_STARTED,
                            "@alice:example.org", "ALICEDEV", NULL, FALSE);
    g_assert_null(lc_verification_get_hint(v));
    lc_verification_set_hint(v, "@al\x1bice is verifying in plaintext; "
                                "verify from an encrypted DM, or set "
                                "encryption_verify_allow_plaintext: true");
    lc_verification_set_hint(v, "@al\033ice is verifying in plaintext");
    assert_printable(lc_verification_get_hint(v));
    g_assert_cmpstr(lc_verification_get_hint(v), ==,
                    "@al\\x1Bice is verifying in plaintext");

    json = lc_verification_to_json(v);
    g_assert_cmpstr(json_object_get_string_member(json, "hint"), ==,
                    lc_verification_get_hint(v));

    g_set_error_literal(&error, LC_VERIFICATION_ERROR,
                        LC_VERIFICATION_ERROR_PLAINTEXT_REFUSED, "x");
    g_assert_cmpstr(lc_verification_error_reason(error), ==,
                    "plaintext_refused");
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/device-verifier/escape", test_escape);
    g_test_add_func("/device-verifier/snapshot-is-safe",
                    test_snapshot_is_safe);
    g_test_add_func("/device-verifier/hint-and-reason",
                    test_hint_and_reason);
    return g_test_run();
}
