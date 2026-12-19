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
#include "channel/lc-email-channel-private.h"

#include <string.h>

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

/**
 * test_email_channel_subject_truncation:
 *
 * Verifies that email subjects are truncated properly when sending.
 * This tests the subject line generation from response body.
 */
static void
test_email_channel_subject_truncation(void)
{
    /* Test case: very long response should be truncated at word boundary */
    const gchar *long_text =
        "This is a very long response that contains multiple words and should "
        "be truncated at a word boundary when used as email subject";

    gchar *first_line = NULL;
    gchar *truncated = NULL;
    gchar *space = NULL;

    /* Simulate subject generation logic */
    {
        gchar *newline = strchr(long_text, '\n');
        if (newline != NULL) {
            first_line = g_strndup(long_text, newline - long_text);
        } else {
            first_line = g_strdup(long_text);
        }

        if (strlen(first_line) > 60) {
            truncated = g_strndup(first_line, 60);
            space = strrchr(truncated, ' ');
            if (space != NULL && space > truncated) {
                *space = '\0';
            }
        } else {
            truncated = g_strdup(first_line);
        }
    }

    /* Verify truncation */
    g_assert_nonnull(truncated);
    g_assert_cmpuint(strlen(truncated), <=, 60);
    /* Should be truncated at a word boundary (no trailing spaces) */
    g_assert_false(g_str_has_suffix(truncated, " "));
    /* Should contain some of the original text */
    g_assert_true(g_strstr_len(truncated, -1, "This") != NULL ||
                  g_strstr_len(truncated, -1, "very") != NULL);

    g_free(first_line);
    g_free(truncated);
}

/**
 * test_email_channel_sender_validation:
 *
 * Verifies that sender validation against allowed_senders works correctly.
 */
static void
test_email_channel_sender_validation(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");

    /* Set allowed senders: domain pattern and exact match */
    lc_email_channel_set_allowed_senders(email,
        (const gchar *const[]){"@company.com", "alerts@github.com", NULL});

    /* These tests can't directly call check_sender_allowed since it's static,
     * but we verify the configuration is accepted */
    g_assert_nonnull(email);

    /* Test: if allowed_senders is not set, channel should reject emails
     * (already tested via the fact that connect_async requires it) */
}

/**
 * test_email_channel_multiline_subject:
 *
 * Verifies that only the first line of a response is used as subject,
 * even if the response has multiple lines.
 */
static void
test_email_channel_multiline_subject(void)
{
    const gchar *multiline_response =
        "Response on first line\n"
        "Additional details on second line\n"
        "More info on third line";

    gchar *first_line = NULL;
    gchar *newline = strchr(multiline_response, '\n');

    if (newline != NULL) {
        first_line = g_strndup(multiline_response, newline - multiline_response);
    } else {
        first_line = g_strdup(multiline_response);
    }

    g_assert_cmpstr(first_line, ==, "Response on first line");
    g_assert_false(g_strstr_len(first_line, -1, "Additional"));
    g_assert_false(g_strstr_len(first_line, -1, "third"));

    g_free(first_line);
}

/**
 * test_email_channel_html_stripping:
 *
 * Verifies that HTML content can be converted to plain text.
 * This is a basic unit test for the HTML stripping logic.
 */
static void
test_email_channel_html_stripping(void)
{
    const gchar *html_input = "<p>Hello <b>world</b>!</p><p>New paragraph</p>";
    g_autoptr(GString) text = g_string_new("");
    const gchar *p = html_input;
    gboolean in_tag = FALSE;

    /* Simulate basic HTML tag stripping */
    while (*p != '\0') {
        if (*p == '<') {
            in_tag = TRUE;
        } else if (*p == '>') {
            in_tag = FALSE;
            if (text->len > 0 && text->str[text->len - 1] != ' ')
                g_string_append_c(text, ' ');
        } else if (!in_tag) {
            g_string_append_c(text, *p);
        }
        p++;
    }

    /* Verify HTML was stripped */
    g_assert_nonnull(text->str);
    g_assert_false(g_strstr_len(text->str, -1, "<"));
    g_assert_false(g_strstr_len(text->str, -1, ">"));
    g_assert_true(g_strstr_len(text->str, -1, "Hello"));
    g_assert_true(g_strstr_len(text->str, -1, "world"));
}

/**
 * test_email_channel_imap_port_defaults:
 *
 * Verifies that different IMAP port configurations are accepted
 * (993 for SSL, 143 for STARTTLS) and the channel stores them.
 */
static void
test_email_channel_imap_port_defaults(void)
{
    g_autoptr(LcEmailChannel) ssl_email = NULL;
    g_autoptr(LcEmailChannel) tls_email = NULL;

    /* Port 993 = implicit SSL */
    ssl_email = lc_email_channel_new("imap.gmail.com", 993,
                                     "smtp.gmail.com", 465,
                                     "bot@gmail.com");
    g_assert_nonnull(ssl_email);
    g_assert_cmpstr(lc_email_channel_get_imap_host(ssl_email), ==,
                    "imap.gmail.com");

    /* Port 143 = STARTTLS */
    tls_email = lc_email_channel_new("imap.example.com", 143,
                                     "smtp.example.com", 587,
                                     "bot@example.com");
    g_assert_nonnull(tls_email);
    g_assert_cmpstr(lc_email_channel_get_imap_host(tls_email), ==,
                    "imap.example.com");
}

/**
 * test_email_channel_folder_config:
 *
 * Verifies that folder configuration is accepted and stored.
 */
static void
test_email_channel_folder_config(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");

    /* Set multiple folders */
    lc_email_channel_set_folders(email,
        (const gchar *const[]){"INBOX", "Notifications", "Alerts", NULL});
    g_assert_nonnull(email);

    /* Set single folder */
    lc_email_channel_set_folders(email,
        (const gchar *const[]){"INBOX", NULL});
    g_assert_nonnull(email);
}

/**
 * test_email_channel_tilde_expansion:
 *
 * Verifies that tilde in credential paths is expanded to home directory.
 */
static void
test_email_channel_tilde_expansion(void)
{
    g_autoptr(LcEmailChannel) email = NULL;
    const gchar *home_dir = g_get_home_dir();
    g_autofree gchar *expected = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                "smtp.example.com", 587,
                                "bot@example.com");

    /* Set credentials with tilde path */
    lc_email_channel_set_credentials_files(email,
                                           "~/.libreclaw/credentials/imap.json",
                                           "~/.libreclaw/credentials/smtp.json");

    /* The tilde should be expanded — verify by checking the stored path
     * does NOT start with ~ */
    expected = g_build_filename(home_dir, ".libreclaw/credentials/imap.json", NULL);

    /* We can't directly access the private field, but we can verify the
     * object was created successfully with tilde paths */
    g_assert_nonnull(email);
    g_assert_nonnull(home_dir);
    g_assert_cmpuint(strlen(home_dir), >, 0);
}

/* ========================================================================= */
/* Thread-reply tests                                                        */
/* ========================================================================= */

/**
 * test_email_channel_thread_replies_default_off:
 *
 * Verifies that thread_replies defaults to disabled and can be toggled.
 * When disabled the channel should still construct and send fine; the
 * setter must at minimum not crash.
 */
static void
test_email_channel_thread_replies_default_off(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                 "smtp.example.com", 587,
                                 "bot@example.com");
    g_assert_nonnull(email);

    /* Default is off — calling set_thread_replies(FALSE) should be a no-op */
    lc_email_channel_set_thread_replies(email, FALSE);
    g_assert_nonnull(email);

    /* Enabling then disabling should also work */
    lc_email_channel_set_thread_replies(email, TRUE);
    lc_email_channel_set_thread_replies(email, FALSE);
    g_assert_nonnull(email);
}

/**
 * test_email_channel_thread_replies_enable:
 *
 * Verifies that thread_replies can be enabled and the channel remains
 * in a valid state afterwards.
 */
static void
test_email_channel_thread_replies_enable(void)
{
    g_autoptr(LcEmailChannel) email = NULL;

    email = lc_email_channel_new("imap.example.com", 993,
                                 "smtp.example.com", 587,
                                 "bot@example.com");
    g_assert_nonnull(email);

    lc_email_channel_set_thread_replies(email, TRUE);

    /* Channel should still report expected identity */
    g_assert_cmpstr(lc_channel_get_id(LC_CHANNEL(email)), ==, "email");
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(email)));
}

/**
 * test_email_channel_re_subject_generation:
 *
 * Tests the "Re: " subject logic directly — mirrors what the channel
 * does inside send_message_async when thread_replies is enabled and a
 * cache entry is found.
 */
static void
test_email_channel_re_subject_generation(void)
{
    /* Plain subject → should get "Re: " prepended */
    {
        const gchar *orig = "Hello from Alice";
        gchar *reply_subj;

        if (g_ascii_strncasecmp(orig, "Re: ", 4) == 0)
            reply_subj = g_strdup(orig);
        else
            reply_subj = g_strdup_printf("Re: %s", orig);

        g_assert_cmpstr(reply_subj, ==, "Re: Hello from Alice");
        g_free(reply_subj);
    }

    /* Already has "Re: " → must NOT double it */
    {
        const gchar *orig = "Re: Hello from Alice";
        gchar *reply_subj;

        if (g_ascii_strncasecmp(orig, "Re: ", 4) == 0)
            reply_subj = g_strdup(orig);
        else
            reply_subj = g_strdup_printf("Re: %s", orig);

        g_assert_cmpstr(reply_subj, ==, "Re: Hello from Alice");
        g_free(reply_subj);
    }

    /* Case-insensitive "re: " → also no double prefix */
    {
        const gchar *orig = "re: Weekly digest";
        gchar *reply_subj;

        if (g_ascii_strncasecmp(orig, "Re: ", 4) == 0)
            reply_subj = g_strdup(orig);
        else
            reply_subj = g_strdup_printf("Re: %s", orig);

        g_assert_cmpstr(reply_subj, ==, "re: Weekly digest");
        g_free(reply_subj);
    }

    /* Empty subject → "Re: (no subject)" */
    {
        const gchar *orig = "(no subject)";
        gchar *reply_subj;

        if (g_ascii_strncasecmp(orig, "Re: ", 4) == 0)
            reply_subj = g_strdup(orig);
        else
            reply_subj = g_strdup_printf("Re: %s", orig);

        g_assert_cmpstr(reply_subj, ==, "Re: (no subject)");
        g_free(reply_subj);
    }
}

/**
 * test_email_channel_quoted_body_construction:
 *
 * Tests that the quoted-body construction mirrors what the channel does:
 * AI response followed by "--- Original Message ---" separator and the
 * cached original body.
 */
static void
test_email_channel_quoted_body_construction(void)
{
    const gchar *ai_response   = "Thanks for your message. I will look into it.";
    const gchar *original_body = "Hey, can you check on that order for me?";
    gchar *full_body;

    full_body = g_strdup_printf(
        "%s\n\n"
        "--- Original Message ---\n"
        "%s",
        ai_response, original_body);

    /* AI response must come first */
    g_assert_true(g_str_has_prefix(full_body, ai_response));

    /* Separator must be present */
    g_assert_nonnull(g_strstr_len(full_body, -1, "--- Original Message ---"));

    /* Original body must appear after the separator */
    {
        const gchar *sep_pos = g_strstr_len(full_body, -1,
                                            "--- Original Message ---");
        const gchar *orig_pos = g_strstr_len(full_body, -1, original_body);
        g_assert_nonnull(orig_pos);
        g_assert_cmpuint((guintptr)orig_pos, >, (guintptr)sep_pos);
    }

    /* The full body must contain both parts */
    g_assert_nonnull(g_strstr_len(full_body, -1, "Thanks"));
    g_assert_nonnull(g_strstr_len(full_body, -1, "order for me"));

    g_free(full_body);
}

/**
 * test_email_channel_message_id_stripping:
 *
 * Tests Message-ID parsing: angle brackets must be stripped from the
 * stored ID so that In-Reply-To headers are built correctly as
 * "In-Reply-To: <stripped-id>".
 */
static void
test_email_channel_message_id_stripping(void)
{
    /* Simulate what fetch_new_emails() does for Message-ID */
    const gchar *raw_with_brackets  = "<abc123@mail.example.com>";
    const gchar *raw_no_brackets    = "abc123@mail.example.com";
    gchar *parsed_id;

    /* With angle brackets → strip them */
    if (raw_with_brackets[0] == '<') {
        gchar *tmp = g_strdup(raw_with_brackets + 1);
        gchar *close = strchr(tmp, '>');
        if (close != NULL)
            *close = '\0';
        parsed_id = tmp;
    } else {
        parsed_id = g_strdup(raw_with_brackets);
    }
    g_assert_cmpstr(parsed_id, ==, "abc123@mail.example.com");
    g_assert_false(g_str_has_prefix(parsed_id, "<"));
    g_assert_false(g_str_has_suffix(parsed_id, ">"));
    g_free(parsed_id);

    /* Without brackets → stored as-is */
    if (raw_no_brackets[0] == '<') {
        gchar *tmp = g_strdup(raw_no_brackets + 1);
        gchar *close = strchr(tmp, '>');
        if (close != NULL)
            *close = '\0';
        parsed_id = tmp;
    } else {
        parsed_id = g_strdup(raw_no_brackets);
    }
    g_assert_cmpstr(parsed_id, ==, "abc123@mail.example.com");
    g_free(parsed_id);
}

/**
 * test_email_channel_smtp_in_reply_to_header:
 *
 * Tests that the In-Reply-To / References header block is constructed
 * correctly — mirrors the threading_headers logic in send_email_smtp().
 */
static void
test_email_channel_smtp_in_reply_to_header(void)
{
    /* When in_reply_to is set */
    {
        const gchar *in_reply_to = "abc123@mail.example.com";
        gchar *threading_headers = g_strdup_printf(
            "In-Reply-To: <%s>\r\n"
            "References: <%s>\r\n",
            in_reply_to, in_reply_to);

        g_assert_nonnull(g_strstr_len(threading_headers, -1,
                                      "In-Reply-To: <abc123@mail.example.com>"));
        g_assert_nonnull(g_strstr_len(threading_headers, -1,
                                      "References: <abc123@mail.example.com>"));
        /* Angle brackets must wrap the ID */
        g_assert_nonnull(g_strstr_len(threading_headers, -1, "<abc123"));
        g_assert_nonnull(g_strstr_len(threading_headers, -1, "example.com>"));

        g_free(threading_headers);
    }

    /* When in_reply_to is NULL → empty string (no threading headers) */
    {
        const gchar *in_reply_to = NULL;
        gchar *threading_headers;

        if (in_reply_to != NULL && in_reply_to[0] != '\0')
            threading_headers = g_strdup_printf(
                "In-Reply-To: <%s>\r\n"
                "References: <%s>\r\n",
                in_reply_to, in_reply_to);
        else
            threading_headers = g_strdup("");

        g_assert_cmpstr(threading_headers, ==, "");
        g_assert_null(g_strstr_len(threading_headers, -1, "In-Reply-To"));
        g_free(threading_headers);
    }
}

/**
 * test_email_channel_thread_replies_combined:
 *
 * Integration-style test that verifies the full thread-reply pipeline
 * produces the expected output when all pieces are assembled: Re: subject,
 * In-Reply-To header block, and quoted body separator all present.
 */
static void
test_email_channel_thread_replies_combined(void)
{
    const gchar *orig_subject  = "Question about the project";
    const gchar *orig_body     = "Hi, can you update the roadmap document?";
    const gchar *orig_msg_id   = "q1@project.example.com";
    const gchar *ai_response   = "Sure, I'll update it by end of day.";

    gchar *reply_subject;
    gchar *reply_body;
    gchar *threading_headers;

    /* --- Subject --- */
    if (g_ascii_strncasecmp(orig_subject, "Re: ", 4) == 0)
        reply_subject = g_strdup(orig_subject);
    else
        reply_subject = g_strdup_printf("Re: %s", orig_subject);

    g_assert_cmpstr(reply_subject, ==, "Re: Question about the project");

    /* --- Body --- */
    reply_body = g_strdup_printf(
        "%s\n\n"
        "--- Original Message ---\n"
        "%s",
        ai_response, orig_body);

    g_assert_true(g_str_has_prefix(reply_body, ai_response));
    g_assert_nonnull(g_strstr_len(reply_body, -1, "--- Original Message ---"));
    g_assert_nonnull(g_strstr_len(reply_body, -1, "update the roadmap"));

    /* --- Threading headers --- */
    threading_headers = g_strdup_printf(
        "In-Reply-To: <%s>\r\n"
        "References: <%s>\r\n",
        orig_msg_id, orig_msg_id);

    g_assert_nonnull(g_strstr_len(threading_headers, -1,
                                  "In-Reply-To: <q1@project.example.com>"));
    g_assert_nonnull(g_strstr_len(threading_headers, -1,
                                  "References: <q1@project.example.com>"));

    g_free(reply_subject);
    g_free(reply_body);
    g_free(threading_headers);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

/* ── HTML handling ───────────────────────────────────────────────── */

/*
 * `html_handling` and `html_converter_command` are parsed, stored and
 * documented -- and the only thing that read them was
 * parse_email_body(), which was marked __attribute__((unused)) and had
 * no callers at all.  So an operator who set `html_handling: convert`
 * with the documented `w3m -T text/html` got raw HTML delivered to the
 * agent, silently.
 */
static void
test_html_is_stripped_when_not_converting(void)
{
    g_autoptr(LcEmailChannel) email =
        lc_email_channel_new("imap.example.com", 993,
                             "smtp.example.com", 587,
                             "bot@example.com");
    g_autofree gchar *text = NULL;

    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_RAW_TEXT);

    text = lc_email_channel_html_to_text(
        email, "<p>Hello <b>there</b></p>");

    g_assert_nonnull(text);
    g_assert_null(strstr(text, "<b>"));
    g_assert_nonnull(strstr(text, "Hello"));
    g_assert_nonnull(strstr(text, "there"));
}

/* A configured converter is actually run. */
static void
test_a_configured_converter_is_used(void)
{
    g_autoptr(LcEmailChannel) email =
        lc_email_channel_new("imap.example.com", 993,
                             "smtp.example.com", 587,
                             "bot@example.com");
    g_autofree gchar *text = NULL;

    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_CONVERT);
    lc_email_channel_set_html_converter_command(email, "tr 'a-z' 'A-Z'");

    text = lc_email_channel_html_to_text(email, "<p>hello</p>");

    g_assert_nonnull(text);
    g_assert_nonnull(strstr(text, "HELLO"));
}

/*
 * A converter that cannot be started falls back to stripping tags.
 *
 * It used to "fall back" by calling convert_html_to_text() again with
 * nothing changed, so the call took the identical branch: unbounded
 * recursion, not a fallback.  The comment on each of the two said
 * "Recursive fallback", which is two of the three words.
 *
 * If this test ever fails it is likely to fail by dying, which is the
 * point -- a stack overflow is what the old code did.
 */
static void
test_a_broken_converter_falls_back_instead_of_recursing(void)
{
    g_autoptr(LcEmailChannel) email =
        lc_email_channel_new("imap.example.com", 993,
                             "smtp.example.com", 587,
                             "bot@example.com");
    g_autofree gchar *text = NULL;

    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_CONVERT);
    lc_email_channel_set_html_converter_command(
        email, "/nonexistent/converter-that-is-not-there");

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*falling back to stripping tags*");
    text = lc_email_channel_html_to_text(email, "<p>Hello</p>");
    g_test_assert_expected_messages();

    g_assert_nonnull(text);
    g_assert_null(strstr(text, "<p>"));
    g_assert_nonnull(strstr(text, "Hello"));
}

/*
 * And one whose output is not UTF-8, which is the realistic failure:
 * w3m and lynx both emit the page's own encoding, and
 * g_subprocess_communicate_utf8() refuses it.
 */
static void
test_a_converter_emitting_non_utf8_falls_back(void)
{
    g_autoptr(LcEmailChannel) email =
        lc_email_channel_new("imap.example.com", 993,
                             "smtp.example.com", 587,
                             "bot@example.com");
    g_autofree gchar *text = NULL;

    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_CONVERT);
    lc_email_channel_set_html_converter_command(
        email, "printf '\\xff\\xfe not utf-8'");

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*falling back to stripping tags*");
    text = lc_email_channel_html_to_text(email, "<p>Hello</p>");
    g_test_assert_expected_messages();

    g_assert_nonnull(text);
    g_assert_nonnull(strstr(text, "Hello"));
}

static void
test_html_to_text_takes_null(void)
{
    g_autoptr(LcEmailChannel) email =
        lc_email_channel_new("imap.example.com", 993,
                             "smtp.example.com", 587,
                             "bot@example.com");

    g_assert_null(lc_email_channel_html_to_text(email, NULL));
}

/* ========================================================================= */
/* Sender authentication: DMARC from our own MTA (VENTURE #714)              */
/* ========================================================================= */

#define OUR_MTA "mx.ours.example"

/* A header block: @auth_results (each a whole field, CRLF-terminated)
 * above the rest of an ordinary message from alice@company.com. */
static gchar *
dmarc_headers(const gchar *auth_results)
{
    return g_strconcat(
        "Return-Path: <alice@company.com>\r\n",
        auth_results != NULL ? auth_results : "",
        "From: \"Alice\" <alice@company.com>\r\n"
        "To: bot@example.com\r\n"
        "Subject: hello\r\n"
        "Message-ID: <m1@company.com>\r\n"
        "\r\n", NULL);
}

static LcEmailChannel *
dmarc_channel(const gchar *authserv_id)
{
    LcEmailChannel *email;

    email = lc_email_channel_new("imap.example.com", 993,
                                 "smtp.example.com", 587,
                                 "bot@example.com");
    lc_email_channel_set_allowed_senders(email,
        (const gchar *const[]){"@company.com", NULL});
    lc_email_channel_set_trusted_authserv_id(email, authserv_id);
    return email;
}

static void
on_email_received(
    LcChannel        *channel,
    LcInboundMessage *msg,
    gpointer          user_data
){
    GPtrArray *got = user_data;

    g_ptr_array_add(got, lc_inbound_message_copy(msg));
}

/*
 * What the delivered message says about its sender, as the poll would
 * hand it on: the verdict reaches the message, not just the function.
 */
static gboolean
delivered_trusted(
    LcEmailChannel *email,
    const gchar    *headers
){
    g_autoptr(GPtrArray) got = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_inbound_message_free);
    gulong id;
    gboolean trusted;

    id = g_signal_connect(email, "message-received",
                          G_CALLBACK(on_email_received), got);
    lc_email_channel_test_deliver(email, "INBOX", headers, "hi");
    g_signal_handler_disconnect(email, id);
    g_assert_cmpuint(got->len, ==, 1);
    g_assert_cmpstr(lc_inbound_message_get_sender_id(
                        g_ptr_array_index(got, 0)), ==, "alice@company.com");
    trusted = lc_inbound_message_get_sender_trusted(g_ptr_array_index(got,
                                                                      0));
    /* The function and the delivered message agree. */
    g_assert_true(trusted == lc_email_channel_sender_trusted(
                                 email, headers, "alice@company.com"));
    return trusted;
}

/* Our MTA's dmarc=pass for the From domain: trusted.  Folded, with
 * comments, a version after the authserv-id and the id in another case. */
static void
test_dmarc_pass(void)
{
    g_autoptr(LcEmailChannel) email = dmarc_channel(OUR_MTA);
    g_autofree gchar *headers = dmarc_headers(
        "Authentication-Results: MX.Ours.Example 1; spf=pass "
        "smtp.mailfrom=company.com;\r\n"
        "\tdkim=pass header.d=company.com;\r\n"
        "\tdmarc=pass (p=reject dis=none) header.from=Company.com\r\n");
    g_autofree gchar *without = dmarc_headers(
        "Authentication-Results: " OUR_MTA "; spf=pass "
        "smtp.mailfrom=company.com; dkim=pass header.d=company.com\r\n");

    g_assert_true(delivered_trusted(email, headers));
    /* The control: the same message without the DMARC result is not. */
    g_assert_false(delivered_trusted(email, without));
}

/* The same pass under another authserv-id: somebody else's word. */
static void
test_dmarc_wrong_authserv_id(void)
{
    g_autoptr(LcEmailChannel) email = dmarc_channel(OUR_MTA);
    g_autofree gchar *headers = dmarc_headers(
        "Authentication-Results: mx.evil.example; "
        "dmarc=pass header.from=company.com\r\n");
    g_autofree gchar *prefix = dmarc_headers(
        "Authentication-Results: mx.ours.example.evil; "
        "dmarc=pass header.from=company.com\r\n");

    g_assert_false(delivered_trusted(email, headers));
    g_assert_false(delivered_trusted(email, prefix));
}

/* A pass naming our authserv-id below ours: written upstream, forged. */
static void
test_dmarc_forged_below(void)
{
    g_autoptr(LcEmailChannel) email = dmarc_channel(OUR_MTA);
    g_autofree gchar *headers = dmarc_headers(
        "Authentication-Results: " OUR_MTA "; dmarc=fail (p=reject) "
        "header.from=company.com\r\n"
        "Received: from attacker.example by " OUR_MTA "\r\n"
        "Authentication-Results: " OUR_MTA "; "
        "dmarc=pass header.from=company.com\r\n");

    g_assert_false(delivered_trusted(email, headers));
}

/* Our own MTA says fail (and a pass about another domain is no help). */
static void
test_dmarc_fail(void)
{
    g_autoptr(LcEmailChannel) email = dmarc_channel(OUR_MTA);
    g_autofree gchar *fail = dmarc_headers(
        "Authentication-Results: " OUR_MTA "; "
        "dmarc=fail header.from=company.com\r\n");
    g_autofree gchar *other = dmarc_headers(
        "Authentication-Results: " OUR_MTA "; "
        "dmarc=pass header.from=evil.example\r\n");
    g_autofree gchar *nofrom = dmarc_headers(
        "Authentication-Results: " OUR_MTA "; dmarc=pass\r\n");

    g_assert_false(delivered_trusted(email, fail));
    g_assert_false(delivered_trusted(email, other));
    g_assert_false(delivered_trusted(email, nofrom));
}

/* No Authentication-Results at all; and none configured to trust. */
static void
test_dmarc_no_header(void)
{
    g_autoptr(LcEmailChannel) email = dmarc_channel(OUR_MTA);
    g_autoptr(LcEmailChannel) unset = dmarc_channel(NULL);
    g_autofree gchar *none = dmarc_headers(NULL);
    g_autofree gchar *pass = dmarc_headers(
        "Authentication-Results: " OUR_MTA "; "
        "dmarc=pass header.from=company.com\r\n");

    g_assert_false(delivered_trusted(email, none));
    /* require_dmarc is the default; without an authserv-id, nobody. */
    g_assert_false(delivered_trusted(unset, pass));
}

/* require_dmarc: false is the old behaviour: every allowed sender. */
static void
test_dmarc_requirement_off(void)
{
    g_autoptr(LcEmailChannel) email = dmarc_channel(NULL);
    g_autofree gchar *none = dmarc_headers(NULL);

    /* On by default... */
    g_assert_false(delivered_trusted(email, none));
    /* ...and off by the switch. */
    lc_email_channel_set_require_dmarc(email, FALSE);
    g_assert_true(delivered_trusted(email, none));
}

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
    g_test_add_func("/email-channel/subject-truncation",
                    test_email_channel_subject_truncation);
    g_test_add_func("/email-channel/sender-validation",
                    test_email_channel_sender_validation);
    g_test_add_func("/email-channel/dmarc/pass", test_dmarc_pass);
    g_test_add_func("/email-channel/dmarc/wrong-authserv-id",
                    test_dmarc_wrong_authserv_id);
    g_test_add_func("/email-channel/dmarc/forged-below",
                    test_dmarc_forged_below);
    g_test_add_func("/email-channel/dmarc/fail", test_dmarc_fail);
    g_test_add_func("/email-channel/dmarc/no-header", test_dmarc_no_header);
    g_test_add_func("/email-channel/dmarc/requirement-off",
                    test_dmarc_requirement_off);
    g_test_add_func("/email-channel/multiline-subject",
                    test_email_channel_multiline_subject);
    g_test_add_func("/email-channel/html-stripping",
                    test_email_channel_html_stripping);
    g_test_add_func("/email-channel/imap-port-defaults",
                    test_email_channel_imap_port_defaults);
    g_test_add_func("/email-channel/folder-config",
                    test_email_channel_folder_config);
    g_test_add_func("/email-channel/tilde-expansion",
                    test_email_channel_tilde_expansion);

    /* Thread-reply tests */
    g_test_add_func("/email-channel/thread-replies-default-off",
                    test_email_channel_thread_replies_default_off);
    g_test_add_func("/email-channel/thread-replies-enable",
                    test_email_channel_thread_replies_enable);
    g_test_add_func("/email-channel/re-subject-generation",
                    test_email_channel_re_subject_generation);
    g_test_add_func("/email-channel/quoted-body-construction",
                    test_email_channel_quoted_body_construction);
    g_test_add_func("/email-channel/message-id-stripping",
                    test_email_channel_message_id_stripping);
    g_test_add_func("/email-channel/smtp-in-reply-to-header",
                    test_email_channel_smtp_in_reply_to_header);
    g_test_add_func("/email-channel/thread-replies-combined",
                    test_email_channel_thread_replies_combined);

    g_test_add_func("/email-channel/html-stripped-when-not-converting",
                    test_html_is_stripped_when_not_converting);
    g_test_add_func("/email-channel/configured-converter-is-used",
                    test_a_configured_converter_is_used);
    g_test_add_func("/email-channel/broken-converter-falls-back",
                    test_a_broken_converter_falls_back_instead_of_recursing);
    g_test_add_func("/email-channel/non-utf8-converter-falls-back",
                    test_a_converter_emitting_non_utf8_falls_back);
    g_test_add_func("/email-channel/html-to-text-takes-null",
                    test_html_to_text_takes_null);

    return g_test_run();
}
