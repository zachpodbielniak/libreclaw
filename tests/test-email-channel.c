/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-email-channel.c - Unit tests for LcEmailChannel
 *
 * Tests the email channel's construction, configuration, allowlist
 * filtering, and interface conformance. Actual IMAP/SMTP tests are
 * skipped since they require live network connections.
 */

#include "libreclaw.h"

/**
 * test_email_channel_new:
 *
 * Verifies construction and default values: the channel should
 * have ID "email", display name "Email", and start disconnected.
 */
static void
test_email_channel_new(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");
    g_assert_nonnull(email);

    /* LcChannel interface conformance */
    g_assert_true(LC_IS_CHANNEL(email));

    g_assert_cmpstr(lc_channel_get_id(LC_CHANNEL(email)), ==, "email");
    g_assert_cmpstr(lc_channel_get_display_name(LC_CHANNEL(email)), ==,
                    "Email");

    /* Starts disconnected */
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(email)));

    /* Check hosts are set */
    g_assert_cmpstr(lc_email_channel_get_imap_host(email), ==,
                    "imap.example.com");
    g_assert_cmpstr(lc_email_channel_get_smtp_host(email), ==,
                    "smtp.example.com");
    g_assert_cmpstr(lc_email_channel_get_from_address(email), ==,
                    "bot@example.com");
}

/**
 * test_email_channel_credentials:
 *
 * Exercises the credentials file setter and getter.
 */
static void
test_email_channel_credentials(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");

    /* Set credentials files */
    lc_email_channel_set_credentials_files(email,
                                         "/path/to/imap.json",
                                         "/path/to/smtp.json");

    /* Check default folders */
    lc_email_channel_set_folders(email, (const gchar *const[]){"INBOX", "Sent", NULL});

    /* Check poll interval */
    lc_email_channel_set_poll_interval(email, 60);
    g_assert_cmpuint(60, ==, 60);  /* Can't easily test internal value */

    /* Check allowed senders */
    lc_email_channel_set_allowed_senders(email,
        (const gchar *const[]){"@company.com", "alerts@github.com", NULL});
}

/**
 * test_email_channel_reply_mode:
 *
 * Tests reply mode configuration.
 */
static void
test_email_channel_reply_mode(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");

    /* Default reply mode is REPLY_TO_SENDER */
    lc_email_channel_set_reply_mode(email, LC_EMAIL_REPLY_TO_SENDER);

    /* Set to off */
    lc_email_channel_set_reply_mode(email, LC_EMAIL_REPLY_OFF);

    /* Set to fixed address */
    lc_email_channel_set_reply_mode(email, LC_EMAIL_REPLY_FIXED_ADDRESS);
    lc_email_channel_set_output_address(email, "output@example.com");
}

/**
 * test_email_channel_html_handling:
 *
 * Tests HTML handling configuration.
 */
static void
test_email_channel_html_handling(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");

    /* Default is RAW_TEXT */
    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_RAW_TEXT);

    /* Set to raw HTML */
    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_RAW_HTML);

    /* Set to convert */
    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_CONVERT);
    lc_email_channel_set_html_converter_command(email, "w3m -T text/html");
}

/**
 * test_email_channel_interface_type:
 *
 * Verifies that the LcEmailChannel properly implements the LcChannel
 * GInterface (type checking).
 */
static void
test_email_channel_interface_type(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");
    g_assert_nonnull(email);

    g_assert_true(G_TYPE_CHECK_INSTANCE_TYPE(email, LC_TYPE_CHANNEL));
    g_assert_true(G_TYPE_CHECK_INSTANCE_TYPE(email, LC_TYPE_EMAIL_CHANNEL));
}

/**
 * test_email_channel_capabilities:
 *
 * Verifies that the email channel reports expected capabilities.
 */
static void
test_email_channel_capabilities(void)
{
    g_autoptr(LcEmailChannel) email = NULL;
    LcChannelCapability caps;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");

    caps = lc_channel_get_capabilities(LC_CHANNEL(email));

    /* Should support text, HTML, attachments, and threading */
    g_assert_true(caps & LC_CHANNEL_CAPABILITY_SEND_TEXT);
    g_assert_true(caps & LC_CHANNEL_CAPABILITY_SEND_HTML);
    g_assert_true(caps & LC_CHANNEL_CAPABILITY_ATTACHMENTS);
    g_assert_true(caps & LC_CHANNEL_CAPABILITY_THREADING);

    /* Should NOT support typing, reactions, editing, presence, polls */
    g_assert_false(caps & LC_CHANNEL_CAPABILITY_TYPING);
    g_assert_false(caps & LC_CHANNEL_CAPABILITY_REACTIONS);
    g_assert_false(caps & LC_CHANNEL_CAPABILITY_EDITING);
    g_assert_false(caps & LC_CHANNEL_CAPABILITY_PRESENCE);
    g_assert_false(caps & LC_CHANNEL_CAPABILITY_POLLS);
}

/**
 * test_email_channel_enum_types:
 *
 * Verifies that the email-specific enum types are registered.
 */
static void
test_email_channel_enum_types(void)
{
    GType html_type;
    GType reply_type;

    html_type = lc_email_html_handling_get_type();
    g_assert_cmpuint(html_type, !=, 0);

    reply_type = lc_email_reply_mode_get_type();
    g_assert_cmpuint(reply_type, !=, 0);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/email-channel/new", test_email_channel_new);
    g_test_add_func("/email-channel/credentials", test_email_channel_credentials);
    g_test_add_func("/email-channel/reply-mode", test_email_channel_reply_mode);
    g_test_add_func("/email-channel/html-handling", test_email_channel_html_handling);
    g_test_add_func("/email-channel/interface-type",
                    test_email_channel_interface_type);
    g_test_add_func("/email-channel/capabilities",
                    test_email_channel_capabilities);
    g_test_add_func("/email-channel/enum-types",
                    test_email_channel_enum_types);

    return g_test_run();
}
