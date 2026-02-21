/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-attachment.c - Unit tests for LcAttachment boxed type
 */

#include "libreclaw.h"

/**
 * test_attachment_new:
 *
 * Creates an LcAttachment with all fields populated and verifies
 * each getter returns the expected value.
 */
static void
test_attachment_new(void)
{
    LcAttachment *att;

    att = lc_attachment_new(
        LC_ATTACHMENT_KIND_IMAGE,
        "photo.png",
        "image/png",
        "https://example.com/photo.png",
        "/tmp/photo.png",
        1024
    );
    g_assert_nonnull(att);

    g_assert_cmpint(lc_attachment_get_kind(att), ==, LC_ATTACHMENT_KIND_IMAGE);
    g_assert_cmpstr(lc_attachment_get_filename(att), ==, "photo.png");
    g_assert_cmpstr(lc_attachment_get_mime_type(att), ==, "image/png");
    g_assert_cmpstr(lc_attachment_get_url(att), ==, "https://example.com/photo.png");
    g_assert_cmpstr(lc_attachment_get_file_path(att), ==, "/tmp/photo.png");
    g_assert_cmpint(lc_attachment_get_size(att), ==, 1024);

    lc_attachment_free(att);
}

/**
 * test_attachment_nulls:
 *
 * Creates an LcAttachment with NULL optional fields and verifies
 * they come back as NULL.
 */
static void
test_attachment_nulls(void)
{
    LcAttachment *att;

    att = lc_attachment_new(
        LC_ATTACHMENT_KIND_FILE,
        NULL,
        NULL,
        NULL,
        NULL,
        -1
    );
    g_assert_nonnull(att);

    g_assert_cmpint(lc_attachment_get_kind(att), ==, LC_ATTACHMENT_KIND_FILE);
    g_assert_null(lc_attachment_get_filename(att));
    g_assert_null(lc_attachment_get_mime_type(att));
    g_assert_null(lc_attachment_get_url(att));
    g_assert_null(lc_attachment_get_file_path(att));
    g_assert_cmpint(lc_attachment_get_size(att), ==, -1);

    lc_attachment_free(att);
}

/**
 * test_attachment_copy:
 *
 * Copies an LcAttachment and verifies the copy is an independent
 * allocation with identical field values.
 */
static void
test_attachment_copy(void)
{
    LcAttachment *orig;
    LcAttachment *copy;

    orig = lc_attachment_new(
        LC_ATTACHMENT_KIND_AUDIO,
        "voice.ogg",
        "audio/ogg",
        "https://example.com/voice.ogg",
        NULL,
        8192
    );
    g_assert_nonnull(orig);

    copy = lc_attachment_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpint(lc_attachment_get_kind(copy), ==,
                    lc_attachment_get_kind(orig));
    g_assert_cmpstr(lc_attachment_get_filename(copy), ==,
                    lc_attachment_get_filename(orig));
    g_assert_cmpstr(lc_attachment_get_mime_type(copy), ==,
                    lc_attachment_get_mime_type(orig));
    g_assert_cmpstr(lc_attachment_get_url(copy), ==,
                    lc_attachment_get_url(orig));
    g_assert_cmpint(lc_attachment_get_size(copy), ==,
                    lc_attachment_get_size(orig));

    lc_attachment_free(orig);
    lc_attachment_free(copy);
}

/**
 * test_attachment_free_null:
 *
 * Verifies that lc_attachment_free(NULL) is a no-op.
 */
static void
test_attachment_free_null(void)
{
    lc_attachment_free(NULL);
}

/**
 * test_attachment_boxed_type:
 *
 * Verifies that the GType is registered and the type name
 * is correct.
 */
static void
test_attachment_boxed_type(void)
{
    GType type;

    type = LC_TYPE_ATTACHMENT;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_cmpstr(g_type_name(type), ==, "LcAttachment");
}

/**
 * test_message_inbound_attachments:
 *
 * Creates an inbound message, adds attachments to it, and verifies
 * the attachment array contents. Also verifies that copying the
 * message copies the attachments.
 */
static void
test_message_inbound_attachments(void)
{
    LcInboundMessage *msg;
    LcInboundMessage *copy;
    LcAttachment     *att;
    GPtrArray        *attachments;

    msg = lc_inbound_message_new(
        "matrix", "@alice:example.com", "Alice",
        "!room:example.com", NULL, "see attached", 0
    );
    g_assert_nonnull(msg);

    /* initially empty */
    attachments = lc_inbound_message_get_attachments(msg);
    g_assert_nonnull(attachments);
    g_assert_cmpuint(attachments->len, ==, 0);

    /* add an attachment */
    att = lc_attachment_new(LC_ATTACHMENT_KIND_IMAGE, "pic.jpg",
                            "image/jpeg", NULL, "/tmp/pic.jpg", 2048);
    lc_inbound_message_add_attachment(msg, att);
    lc_attachment_free(att);

    attachments = lc_inbound_message_get_attachments(msg);
    g_assert_cmpuint(attachments->len, ==, 1);
    g_assert_cmpstr(lc_attachment_get_filename(g_ptr_array_index(attachments, 0)),
                    ==, "pic.jpg");

    /* copy should include attachments */
    copy = lc_inbound_message_copy(msg);
    attachments = lc_inbound_message_get_attachments(copy);
    g_assert_cmpuint(attachments->len, ==, 1);
    g_assert_cmpstr(lc_attachment_get_filename(g_ptr_array_index(attachments, 0)),
                    ==, "pic.jpg");

    lc_inbound_message_free(msg);
    lc_inbound_message_free(copy);
}

/**
 * test_message_outbound_attachments:
 *
 * Creates an outbound message, adds attachments to it, and verifies
 * the attachment array contents. Also verifies that copying the
 * message copies the attachments.
 */
static void
test_message_outbound_attachments(void)
{
    LcOutboundMessage *msg;
    LcOutboundMessage *copy;
    LcAttachment      *att;
    GPtrArray         *attachments;

    msg = lc_outbound_message_new(
        "matrix", "!room:example.com", NULL,
        "here is a file", NULL, NULL
    );
    g_assert_nonnull(msg);

    /* initially empty */
    attachments = lc_outbound_message_get_attachments(msg);
    g_assert_nonnull(attachments);
    g_assert_cmpuint(attachments->len, ==, 0);

    /* add two attachments */
    att = lc_attachment_new(LC_ATTACHMENT_KIND_FILE, "doc.pdf",
                            "application/pdf", NULL, "/tmp/doc.pdf", 4096);
    lc_outbound_message_add_attachment(msg, att);
    lc_attachment_free(att);

    att = lc_attachment_new(LC_ATTACHMENT_KIND_VIDEO, "clip.mp4",
                            "video/mp4", "https://example.com/clip.mp4",
                            NULL, 65536);
    lc_outbound_message_add_attachment(msg, att);
    lc_attachment_free(att);

    attachments = lc_outbound_message_get_attachments(msg);
    g_assert_cmpuint(attachments->len, ==, 2);
    g_assert_cmpstr(lc_attachment_get_filename(g_ptr_array_index(attachments, 0)),
                    ==, "doc.pdf");
    g_assert_cmpstr(lc_attachment_get_filename(g_ptr_array_index(attachments, 1)),
                    ==, "clip.mp4");

    /* copy should include attachments */
    copy = lc_outbound_message_copy(msg);
    attachments = lc_outbound_message_get_attachments(copy);
    g_assert_cmpuint(attachments->len, ==, 2);
    g_assert_cmpstr(lc_attachment_get_filename(g_ptr_array_index(attachments, 0)),
                    ==, "doc.pdf");

    lc_outbound_message_free(msg);
    lc_outbound_message_free(copy);
}

/* ========================================================================= */
/* edge case tests                                                           */
/* ========================================================================= */

/**
 * test_attachment_copy_all_nulls:
 *
 * Copying an attachment where all optional fields are NULL must work
 * and produce an identical copy.
 */
static void
test_attachment_copy_all_nulls(void)
{
    LcAttachment *orig;
    LcAttachment *copy;

    orig = lc_attachment_new(LC_ATTACHMENT_KIND_FILE,
                              NULL, NULL, NULL, NULL, -1);
    g_assert_nonnull(orig);

    copy = lc_attachment_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpint(lc_attachment_get_kind(copy), ==, LC_ATTACHMENT_KIND_FILE);
    g_assert_null(lc_attachment_get_filename(copy));
    g_assert_null(lc_attachment_get_mime_type(copy));
    g_assert_null(lc_attachment_get_url(copy));
    g_assert_null(lc_attachment_get_file_path(copy));
    g_assert_cmpint(lc_attachment_get_size(copy), ==, -1);

    lc_attachment_free(orig);
    lc_attachment_free(copy);
}

/**
 * test_attachment_all_kinds:
 *
 * Verifies that all LcAttachmentKind values can be stored and
 * retrieved correctly.
 */
static void
test_attachment_all_kinds(void)
{
    LcAttachment *att;

    att = lc_attachment_new(LC_ATTACHMENT_KIND_FILE, NULL, NULL, NULL, NULL, 0);
    g_assert_cmpint(lc_attachment_get_kind(att), ==, LC_ATTACHMENT_KIND_FILE);
    lc_attachment_free(att);

    att = lc_attachment_new(LC_ATTACHMENT_KIND_IMAGE, NULL, NULL, NULL, NULL, 0);
    g_assert_cmpint(lc_attachment_get_kind(att), ==, LC_ATTACHMENT_KIND_IMAGE);
    lc_attachment_free(att);

    att = lc_attachment_new(LC_ATTACHMENT_KIND_AUDIO, NULL, NULL, NULL, NULL, 0);
    g_assert_cmpint(lc_attachment_get_kind(att), ==, LC_ATTACHMENT_KIND_AUDIO);
    lc_attachment_free(att);

    att = lc_attachment_new(LC_ATTACHMENT_KIND_VIDEO, NULL, NULL, NULL, NULL, 0);
    g_assert_cmpint(lc_attachment_get_kind(att), ==, LC_ATTACHMENT_KIND_VIDEO);
    lc_attachment_free(att);
}

/**
 * test_attachment_special_chars:
 *
 * Filenames and paths with special characters (spaces, unicode,
 * colons) must be stored and retrieved verbatim.
 */
static void
test_attachment_special_chars(void)
{
    LcAttachment *att;

    att = lc_attachment_new(
        LC_ATTACHMENT_KIND_FILE,
        "my file (2).tar.gz",
        "application/gzip",
        "https://example.com/files/my%20file%20(2).tar.gz",
        "/tmp/path with spaces/my file (2).tar.gz",
        999999
    );
    g_assert_nonnull(att);

    g_assert_cmpstr(lc_attachment_get_filename(att), ==,
                    "my file (2).tar.gz");
    g_assert_cmpstr(lc_attachment_get_file_path(att), ==,
                    "/tmp/path with spaces/my file (2).tar.gz");
    g_assert_cmpint(lc_attachment_get_size(att), ==, 999999);

    lc_attachment_free(att);
}

/**
 * test_attachment_autoptr:
 *
 * Verifies that g_autoptr(LcAttachment) works without leaks or
 * crashes.
 */
static void
test_attachment_autoptr(void)
{
    g_autoptr(LcAttachment) att = NULL;

    att = lc_attachment_new(LC_ATTACHMENT_KIND_IMAGE,
                             "autoptr.png", "image/png",
                             NULL, "/tmp/autoptr.png", 512);
    g_assert_nonnull(att);
    g_assert_cmpstr(lc_attachment_get_filename(att), ==, "autoptr.png");
    /* att is freed automatically at scope exit */
}

/**
 * test_attachment_zero_size:
 *
 * A size of 0 should be stored as 0, not confused with -1 (unknown).
 */
static void
test_attachment_zero_size(void)
{
    LcAttachment *att;

    att = lc_attachment_new(LC_ATTACHMENT_KIND_FILE,
                             "empty.txt", "text/plain",
                             NULL, NULL, 0);
    g_assert_cmpint(lc_attachment_get_size(att), ==, 0);
    lc_attachment_free(att);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/attachment/new", test_attachment_new);
    g_test_add_func("/attachment/nulls", test_attachment_nulls);
    g_test_add_func("/attachment/copy", test_attachment_copy);
    g_test_add_func("/attachment/free-null", test_attachment_free_null);
    g_test_add_func("/attachment/boxed-type", test_attachment_boxed_type);
    g_test_add_func("/attachment/inbound-message", test_message_inbound_attachments);
    g_test_add_func("/attachment/outbound-message", test_message_outbound_attachments);

    /* edge cases */
    g_test_add_func("/attachment/copy-all-nulls",
                    test_attachment_copy_all_nulls);
    g_test_add_func("/attachment/all-kinds",
                    test_attachment_all_kinds);
    g_test_add_func("/attachment/special-chars",
                    test_attachment_special_chars);
    g_test_add_func("/attachment/autoptr",
                    test_attachment_autoptr);
    g_test_add_func("/attachment/zero-size",
                    test_attachment_zero_size);

    return g_test_run();
}
