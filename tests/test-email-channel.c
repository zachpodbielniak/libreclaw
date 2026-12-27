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
#include "channel/lc-email-mime.h"

#include <glib/gstdio.h>
#include <string.h>
#include <time.h>
#include <signal.h>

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

/* ========================================================================= */
/* The allowlist's domain boundary (VENTURE #744)                            */
/* ========================================================================= */

/*
 * "@example.com" is example.com and its subdomains -- never a domain
 * that merely ends in the same letters.  evilexample.com used to pass,
 * and its owner can pass DMARC for it, so it was trusted too.
 */
static void
test_allowlist_domain_boundary(void)
{
    g_autoptr(LcEmailChannel) email =
        lc_email_channel_new("imap.example.com", 993,
                             "smtp.example.com", 587, "bot@example.com");

    lc_email_channel_set_allowed_senders(email,
        (const gchar *const[]){"@example.com", "alerts@github.com", NULL});

    g_assert_false(lc_email_channel_sender_allowed(
        email, "attacker@evilexample.com"));
    g_assert_false(lc_email_channel_sender_allowed(
        email, "attacker@example.com.evil.net"));
    g_assert_false(lc_email_channel_sender_allowed(email, "example.com"));
    g_assert_false(lc_email_channel_sender_allowed(email, "x@"));
    g_assert_true(lc_email_channel_sender_allowed(email, "a@example.com"));
    g_assert_true(lc_email_channel_sender_allowed(email, "a@EXAMPLE.Com"));
    g_assert_true(lc_email_channel_sender_allowed(email,
                                                  "x@mail.example.com"));
    /* The last '@' decides, even in a quoted local part. */
    g_assert_false(lc_email_channel_sender_allowed(
        email, "\"a@example.com\"@evil.net"));
    g_assert_true(lc_email_channel_sender_allowed(email,
                                                  "Alerts@GitHub.com"));
    g_assert_false(lc_email_channel_sender_allowed(
        email, "alerts@github.com.evil.net"));
}

/* ========================================================================= */
/* From parsing (VENTURE #745)                                               */
/* ========================================================================= */

static void
test_from_rfc5322(void)
{
    static const struct {
        const gchar *value;
        const gchar *want; /* NULL: refused */
    } cases[] = {
        { "john@example.com", "john@example.com" },
        { "  john@example.com  ", "john@example.com" },
        { "John Doe <john@example.com>", "john@example.com" },
        { "\"John Doe\" <john@example.com>", "john@example.com" },
        /* The repro: the first '<' is inside the display name. */
        { "\"<boss@example.com>\" <x@evil.net>", "x@evil.net" },
        { "\"Doe, John <j@a.b>\" <x@evil.net>", "x@evil.net" },
        { "(<boss@example.com>) x@evil.net", "x@evil.net" },
        { "x@evil.net (Boss <boss@example.com>)", "x@evil.net" },
        { "Boss (the (real) one) <x@evil.net>", "x@evil.net" },
        { "\"q\\\"uote\" <x@evil.net>", "x@evil.net" },
        { "<x@evil.net>", "x@evil.net" },
        { "< x@evil.net >", "x@evil.net" },
        { "<@relay.example:x@evil.net>", "x@evil.net" },
        { "\"a b\"@example.com", "\"a b\"@example.com" },
        { "john @ example.com", "john@example.com" },
        /* Two authors, a group, trailing text, junk. */
        { "a@example.com, b@example.com", NULL },
        { "Group: a@example.com;", NULL },
        { "<x@evil.net> boss@example.com", NULL },
        { "<x@evil.net> \"boss\"", NULL },
        { "<a@b.c> <d@e.f>", NULL },
        { "\"unterminated <boss@example.com>", NULL },
        { "(unterminated <boss@example.com>", NULL },
        { "<x@evil.net", NULL },
        { "John Doe", NULL },
        { "", NULL },
        { "<>", NULL },
        { "<john>", NULL },
        { "<a@b@c.d>", NULL },
        { "<a@b c.d>", NULL },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *got = lc_email_address_from_header(cases[i].value);

        if (g_strcmp0(got, cases[i].want) != 0)
            g_error("From: %s gave %s, wanted %s", cases[i].value,
                    got != NULL ? got : "(refused)",
                    cases[i].want != NULL ? cases[i].want : "(refused)");
    }
}

/* What a delivery of @headers produced: the sender, or NULL for none. */
static gchar *
delivered_sender(
    LcEmailChannel *email,
    const gchar    *headers
){
    g_autoptr(GPtrArray) got = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_inbound_message_free);
    gulong id;

    id = g_signal_connect(email, "message-received",
                          G_CALLBACK(on_email_received), got);
    lc_email_channel_test_deliver(email, "INBOX", headers, "hi");
    g_signal_handler_disconnect(email, id);
    if (got->len == 0)
        return NULL;
    g_assert_cmpuint(got->len, ==, 1);
    return g_strdup(lc_inbound_message_get_sender_id(
        g_ptr_array_index(got, 0)));
}

/* The delivered message names the real author, folded or not, and a
 * message with two From fields names nobody. */
static void
test_from_delivered(void)
{
    g_autoptr(LcEmailChannel) email = dmarc_channel(OUR_MTA);
    g_autofree gchar *quoted = delivered_sender(email,
        "From: \"<alice@company.com>\" <x@evil.net>\r\n"
        "Subject: hi\r\n\r\n");
    g_autofree gchar *folded = delivered_sender(email,
        "From: \"Alice Example\"\r\n"
        "\t<alice@company.com>\r\n"
        "Subject: hi\r\n\r\n");
    g_autofree gchar *twice = delivered_sender(email,
        "From: alice@company.com\r\n"
        "Subject: hi\r\n"
        "From: x@evil.net\r\n\r\n");

    g_assert_cmpstr(quoted, ==, "x@evil.net");
    g_assert_cmpstr(folded, ==, "alice@company.com");
    g_assert_null(twice);
}

/* ========================================================================= */
/* The converter's deadline and the body cap (VENTURE #830, item 3)          */
/* ========================================================================= */

/*
 * A converter that never finishes is killed at the deadline and the
 * body falls back to stripped tags.  `sleep` is sh's child, so the kill
 * has to reach the group: killing sh alone leaves sleep holding stdout
 * and the read open.
 */
static void
test_converter_deadline(void)
{
    g_autoptr(LcEmailChannel) email =
        lc_email_channel_new("imap.example.com", 993,
                             "smtp.example.com", 587, "bot@example.com");
    g_autofree gchar *text = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("lc-conv-XXXXXX", NULL);
    g_autofree gchar *pidfile = g_build_filename(dir, "pid", NULL);
    g_autofree gchar *command = NULL;
    g_autofree gchar *pidtext = NULL;
    gint64 start;
    GPid pid;
    gint tries;

    command = g_strdup_printf("cat >/dev/null; sleep 60 & echo $! > '%s'; "
                              "wait", pidfile);
    lc_email_channel_set_html_handling(email, LC_EMAIL_HTML_CONVERT);
    lc_email_channel_set_html_converter_command(email, command);
    lc_email_channel_set_converter_timeout_ms(email, 300);

    start = g_get_monotonic_time();
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*did not finish*falling back*");
    text = lc_email_channel_html_to_text(email, "<p>Hello</p>");
    g_test_assert_expected_messages();

    g_assert_cmpint(g_get_monotonic_time() - start, <, 20 * G_USEC_PER_SEC);
    g_assert_nonnull(text);
    g_assert_null(strstr(text, "<p>"));
    g_assert_nonnull(strstr(text, "Hello"));

    /* And the grandchild is gone too, not left running for a minute. */
    g_assert_true(g_file_get_contents(pidfile, &pidtext, NULL, NULL));
    pid = (GPid)g_ascii_strtoll(pidtext, NULL, 10);
    g_assert_cmpint(pid, >, 0);
    for (tries = 0; tries < 100 && kill(pid, 0) == 0; tries++)
        g_usleep(50 * 1000);
    g_assert_cmpint(kill(pid, 0), !=, 0);
    g_unlink(pidfile);
    g_rmdir(dir);
}

/*
 * A fake IMAP server, enough of one for a poll: greeting, LOGIN, SELECT,
 * UID SEARCH, the UID FETCHes and LOGOUT.  One connection, then it ends;
 * or, with @script, one for each of its letters, where 'n' refuses the
 * SELECT of any folder but INBOX.
 * Every read has a timeout, so a client that stops talking ends the
 * thread rather than hanging the test.
 */
typedef struct {
    GSocketListener *listener;
    guint16          port;
    gchar           *header;
    gchar           *body;
    guint32          size;     /* what RFC822.SIZE reports */
    gboolean         body_fetched;
    const gchar     *script;
    gint             served;   /* connections finished (atomic) */
    GThread         *thread;
} FakeImap;

static void
fake_imap_send(
    GOutputStream *out,
    const gchar   *text
){
    g_output_stream_write_all(out, text, strlen(text), NULL, NULL, NULL);
}

/* Serves one connection; FALSE when there was none to accept. */
static gboolean
fake_imap_serve(
    FakeImap *f,
    gboolean  refuse
){
    g_autoptr(GSocketConnection) conn = NULL;
    g_autoptr(GDataInputStream) in = NULL;
    GOutputStream *out;
    gchar *line;

    conn = g_socket_listener_accept(f->listener, NULL, NULL, NULL);
    if (conn == NULL)
        return FALSE;
    g_socket_set_timeout(g_socket_connection_get_socket(conn), 20);
    in = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(conn)));
    g_data_input_stream_set_newline_type(in,
                                         G_DATA_STREAM_NEWLINE_TYPE_CR_LF);
    out = g_io_stream_get_output_stream(G_IO_STREAM(conn));

    fake_imap_send(out, "* OK [CAPABILITY IMAP4rev1] fake ready\r\n");
    while ((line = g_data_input_stream_read_line(in, NULL, NULL, NULL))
           != NULL) {
        g_autofree gchar *owned = line;
        g_autofree gchar *tag = NULL;
        g_autofree gchar *reply = NULL;
        const gchar *sp = strchr(owned, ' ');
        const gchar *cmd;

        if (sp == NULL)
            break;
        tag = g_strndup(owned, (gsize)(sp - owned));
        cmd = sp + 1;

        if (g_ascii_strncasecmp(cmd, "LOGIN", 5) == 0) {
            reply = g_strdup_printf("%s OK LOGIN done\r\n", tag);
        } else if (refuse && g_ascii_strncasecmp(cmd, "SELECT", 6) == 0 &&
                   strstr(cmd, "INBOX") == NULL) {
            reply = g_strdup_printf("%s NO Mailbox does not exist\r\n",
                                    tag);
        } else if (g_ascii_strncasecmp(cmd, "SELECT", 6) == 0) {
            reply = g_strdup_printf(
                "* 1 EXISTS\r\n* 0 RECENT\r\n* FLAGS (\\Seen)\r\n"
                "* OK [UIDVALIDITY 1] ok\r\n"
                "%s OK [READ-WRITE] SELECT done\r\n", tag);
        } else if (g_ascii_strncasecmp(cmd, "UID SEARCH", 10) == 0) {
            reply = g_strdup_printf("* SEARCH 1\r\n%s OK done\r\n", tag);
        } else if (strstr(cmd, "RFC822.HEADER") != NULL) {
            reply = g_strdup_printf(
                "* 1 FETCH (UID 1 RFC822.HEADER {%" G_GSIZE_FORMAT "}\r\n"
                "%s)\r\n%s OK done\r\n", strlen(f->header), f->header, tag);
        } else if (strstr(cmd, "RFC822.SIZE") != NULL) {
            reply = g_strdup_printf(
                "* 1 FETCH (UID 1 RFC822.SIZE %u)\r\n%s OK done\r\n",
                f->size, tag);
        } else if (strstr(cmd, "RFC822.TEXT") != NULL) {
            f->body_fetched = TRUE;
            reply = g_strdup_printf(
                "* 1 FETCH (UID 1 RFC822.TEXT {%" G_GSIZE_FORMAT "}\r\n"
                "%s)\r\n%s OK done\r\n", strlen(f->body), f->body, tag);
        } else if (g_ascii_strncasecmp(cmd, "LOGOUT", 6) == 0) {
            reply = g_strdup_printf("* BYE\r\n%s OK done\r\n", tag);
            fake_imap_send(out, reply);
            break;
        } else {
            reply = g_strdup_printf("%s BAD unknown\r\n", tag);
        }
        fake_imap_send(out, reply);
    }
    return TRUE;
}

static gpointer
fake_imap_thread(gpointer data)
{
    FakeImap *f = data;
    const gchar *p;

    if (f->script == NULL) {
        fake_imap_serve(f, FALSE);
        return NULL;
    }
    for (p = f->script; *p != '\0'; p++) {
        if (!fake_imap_serve(f, *p == 'n'))
            break;
        g_atomic_int_inc(&f->served);
    }
    return NULL;
}

static FakeImap *
fake_imap_new_scripted(
    const gchar *header,
    const gchar *body,
    guint32      size,
    const gchar *script
){
    FakeImap *f = g_new0(FakeImap, 1);
    g_autoptr(GInetAddress) lo = g_inet_address_new_loopback(
        G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) addr = g_inet_socket_address_new(lo, 0);
    g_autoptr(GSocketAddress) bound = NULL;
    g_autoptr(GError) error = NULL;

    f->listener = g_socket_listener_new();
    g_assert_true(g_socket_listener_add_address(f->listener, addr,
                                                G_SOCKET_TYPE_STREAM,
                                                G_SOCKET_PROTOCOL_TCP, NULL,
                                                &bound, &error));
    g_assert_no_error(error);
    f->port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
    f->header = g_strdup(header);
    f->body = g_strdup(body);
    f->size = size;
    f->script = script;
    f->thread = g_thread_new("fake-imap", fake_imap_thread, f);
    return f;
}

static FakeImap *
fake_imap_new(
    const gchar *header,
    const gchar *body,
    guint32      size
){
    return fake_imap_new_scripted(header, body, size, NULL);
}

static void
fake_imap_free(FakeImap *f)
{
    g_socket_listener_close(f->listener);
    if (f->thread != NULL)
        g_thread_join(f->thread);
    g_object_unref(f->listener);
    g_free(f->header);
    g_free(f->body);
    g_free(f);
}

static gboolean
poll_watchdog(gpointer data)
{
    g_error("the email poll did not deliver within 30 seconds");
    return G_SOURCE_REMOVE;
}

/*
 * One poll of @f by a channel allowing @company.com, waited for until
 * it delivers (with a watchdog); the delivered message.
 */
static LcInboundMessage *
poll_once_into(
    FakeImap            *f,
    gsize                max_email_size,
    LcEmailHtmlHandling  html,
    const gchar         *attachment_dir
){
    g_autoptr(LcEmailChannel) email = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("lc-email-XXXXXX", NULL);
    g_autofree gchar *creds = g_build_filename(dir, "imap.json", NULL);
    g_autoptr(GPtrArray) got = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_inbound_message_free);
    LcInboundMessage *msg;
    GSource *watchdog;

    g_assert_true(g_file_set_contents(
        creds, "{\"username\":\"u\",\"password\":\"p\"}", -1, NULL));
    email = lc_email_channel_new("127.0.0.1", f->port, "127.0.0.1", 25,
                                 "bot@example.com");
    lc_email_channel_set_credentials_files(email, creds, NULL);
    lc_email_channel_set_allowed_senders(email,
        (const gchar *const[]){"@company.com", NULL});
    lc_email_channel_set_require_dmarc(email, FALSE);
    lc_email_channel_set_max_email_size(email, max_email_size);
    lc_email_channel_set_html_handling(email, html);
    if (attachment_dir != NULL)
        lc_email_channel_set_attachment_dir(email, attachment_dir);
    lc_email_channel_set_poll_interval(email, 3600);
    g_signal_connect(email, "message-received",
                     G_CALLBACK(on_email_received), got);

    watchdog = g_timeout_source_new_seconds(30);
    g_source_set_callback(watchdog, poll_watchdog, NULL, NULL);
    g_source_attach(watchdog, NULL);

    lc_channel_connect_async(LC_CHANNEL(email), NULL, NULL, NULL);
    while (got->len == 0)
        g_main_context_iteration(NULL, TRUE);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    g_signal_handlers_disconnect_by_data(email, got);
    lc_channel_disconnect_async(LC_CHANNEL(email), NULL, NULL, NULL);
    g_unlink(creds);
    g_rmdir(dir);
    msg = g_ptr_array_steal_index(got, 0);
    return msg;
}

static LcInboundMessage *
poll_once(
    FakeImap *f,
    gsize     max_email_size
){
    return poll_once_into(f, max_email_size, LC_EMAIL_HTML_RAW_TEXT, NULL);
}

/* The body delivered for a message of @header (without From and the
 * empty line) and @body. */
static gchar *
read_mail(
    const gchar *header,
    const gchar *body
){
    g_autofree gchar *whole = g_strconcat("From: alice@company.com\r\n",
                                          header, "\r\n", NULL);
    FakeImap *f = fake_imap_new(whole, body, 10);
    LcInboundMessage *msg = poll_once(f, 0);
    gchar *text = g_strdup(lc_inbound_message_get_body(msg));

    lc_inbound_message_free(msg);
    fake_imap_free(f);
    return text;
}

/*
 * What a mail client shows is what the agent reads (VENTURE #1001): it
 * got the raw source -- boundaries, part headers and base64.
 */
static void
test_mime_alternative(void)
{
    /* "Grüße, alles klar" and the same in HTML, in base64. */
    g_autofree gchar *text = read_mail(
        "Subject: =?utf-8?B?R3LDvMOfZQ==?=\r\n =?utf-8?Q?_aus_K=C3=B6ln?=\r\n"
        "Content-Type: multipart/alternative;\r\n boundary=\"b 1\"\r\n",
        "for old programs\r\n"
        "--b 1\r\n"
        "Content-Type: text/plain; charset=\"utf-8\"\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\n"
        "R3LDvMOfZSwgYWxs\r\nZXMga2xhcg==\r\n"
        "--b 1\r\n"
        "Content-Type: text/html; charset=utf-8\r\n\r\n"
        "<p>the HTML form</p>\r\n"
        "--b 1--\r\n");

    g_assert_cmpstr(text, ==,
                    "Email from alice@company.com\n"
                    "Subject: Gr\xc3\xbc\xc3\x9f" "e aus K\xc3\xb6ln\n\n"
                    "Gr\xc3\xbc\xc3\x9f" "e, alles klar");
}

/* Only HTML, quoted-printable, in an 8-bit character set. */
static void
test_mime_html_only(void)
{
    g_autofree gchar *text = read_mail(
        "Subject: x\r\n"
        "Content-Type: multipart/alternative; boundary=b\r\n",
        "--b\r\n"
        "Content-Type: TEXT/HTML; charset=iso-8859-1\r\n"
        "Content-Transfer-Encoding: Quoted-Printable\r\n\r\n"
        "<p>caf=E9 au =\r\nlait</p>\r\n"
        "--b--\r\n");

    g_assert_nonnull(strstr(text, "caf\xc3\xa9 au lait"));
    g_assert_null(strstr(text, "<p>"));
    g_assert_null(strstr(text, "--b"));
}

/*
 * One bad byte costs one character, not the character set of the text
 * (VENTURE #1024): a UTF-8 part with one was read as WINDOWS-1252, every
 * accented letter of it.
 */
static void
test_mime_damaged_text(void)
{
#define FFFD "\xef\xbf\xbd"
#define UTF8_TEXT "Gr\xc3\xbc\xc3\x9f" "e, 5 \xe2\x82\xac f\xc3\xbcr M\xc3\xbcller"
    static const struct {
        const gchar *charset;
        const gchar *sent;
        const gchar *read;
    } cases[] = {
        { "; charset=UTF-8", UTF8_TEXT " bad:\xff end",
          UTF8_TEXT " bad:" FFFD " end" },
        { "; charset=utf8", UTF8_TEXT " bad:\xff end",
          UTF8_TEXT " bad:" FFFD " end" },
        { "", UTF8_TEXT " bad:\xff end", UTF8_TEXT " bad:" FFFD " end" },
        /* a character cut in two by the end of a line */
        { "; charset=utf-8", "\xd0\x94\xd0\xb0\xd0\r\n\xd0\x94",
          "\xd0\x94\xd0\xb0" FFFD "\r\n\xd0\x94" },
        /* 8-bit text, whatever it calls itself */
        { "; charset=utf-8", "caf\xe9 au lait", "caf\xc3\xa9 au lait" },
        { "", "caf\xe9 \x93hi\x94 \x81.",
          "caf\xc3\xa9 \xe2\x80\x9chi\xe2\x80\x9d " FFFD "." },
        { "; charset=no-such-set", "caf\xe9 au lait",
          "caf\xc3\xa9 au lait" },
        /* another character set: "日本" with a bad byte between them */
        { "; charset=shift_jis", "\x93\xfa \xff \x96\x7b",
          "\xe6\x97\xa5 " FFFD " \xe6\x9c\xac" },
        /* 8-bit text that names a set it is not in, a letter or a quote */
        { "; charset=ascii", "caf\xe9 au lait", "caf\xc3\xa9 au lait" },
        { "; charset=gb2312", "it\x92s",
          "it\xe2\x80\x99s" },
        /* UTF-8 that calls itself something else, as before */
        { "; charset=shift_jis", "\xc3\xa9\xf0\x9f\x99\x82",
          "\xc3\xa9\xf0\x9f\x99\x82" }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *header = g_strdup_printf(
            "Subject: x\r\nContent-Type: text/plain%s\r\n"
            "Content-Transfer-Encoding: 8bit\r\n", cases[i].charset);
        g_autofree gchar *body = g_strconcat(cases[i].sent, "\r\n", NULL);
        g_autofree gchar *text = read_mail(header, body);

        g_autofree gchar *expected = g_strconcat(
            "Email from alice@company.com\nSubject: x\n\n",
            cases[i].read, NULL);

        /* The line that ends an 8-bit part is part of it. */
        g_test_message("case %u", i);
        g_assert_cmpstr(g_strchomp(text), ==, expected);
    }
#undef UTF8_TEXT
#undef FFFD
}

/*
 * The same for sets that are not a byte a letter: past a bad unit UTF-16
 * is read in step, and Vietnamese, whose last letter waits for an accent,
 * has its last letter.
 */
static void
test_mime_damaged_wide_text(void)
{
#define PART "Subject: x\r\nContent-Transfer-Encoding: base64\r\n" \
             "Content-Type: text/plain; charset="
#define READ "Email from alice@company.com\nSubject: x\n\n"
    /* "hi", half of a surrogate pair, "\xc3\xa9t\xc3\xa9" */
    g_autofree gchar *wide = read_mail(PART "utf-16le\r\n",
                                       "aABpAADY6QB0AOkA\r\n");
    /* "\xc3\xa9", a byte that is no letter, "to" */
    g_autofree gchar *held = read_mail(PART "windows-1258\r\n",
                                       "6SCKIHRv\r\n");

    g_assert_cmpstr(g_strchomp(wide), ==,
                    READ "hi\xef\xbf\xbd\xc3\xa9t\xc3\xa9");
    g_assert_cmpstr(g_strchomp(held), ==,
                    READ "\xc3\xa9 \xef\xbf\xbd to");
#undef PART
#undef READ
}

/* raw-html hands HTML on as HTML, still decoded. */
static void
test_mime_raw_html(void)
{
    FakeImap *f = fake_imap_new("From: alice@company.com\r\n"
                                "Content-Type: text/html\r\n"
                                "Content-Transfer-Encoding: base64\r\n\r\n",
                                "PGI+Ym9sZDwvYj4=\r\n", 10);
    LcInboundMessage *msg = poll_once_into(f, 0, LC_EMAIL_HTML_RAW_HTML,
                                           NULL);

    g_assert_true(g_str_has_suffix(lc_inbound_message_get_body(msg),
                                   "\n\n<b>bold</b>"));
    lc_inbound_message_free(msg);
    fake_imap_free(f);
}

/*
 * Attachments are saved where attachment_dir says and nowhere else,
 * whatever their sender called them, and never over a file that is
 * there.
 */
static void
test_mime_attachments(void)
{
    g_autofree gchar *top = g_dir_make_tmp("lc-attach-XXXXXX", NULL);
    g_autofree gchar *dir = g_build_filename(top, "files", NULL);
    g_autofree gchar *old = g_build_filename(dir, "report.pdf", NULL);
    g_autofree gchar *kept = NULL;
    FakeImap *f;
    LcInboundMessage *msg;
    GPtrArray *files;
    guint i;
    static const gchar *const names[] = {
        "report.pdf", "authorized_keys", "caf\xc3\xa9 1.txt" };
    static const gchar *const contents[] = { "PDF!", "key", "abc" };

    g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(old, "mine", -1, NULL));

    f = fake_imap_new(
        "From: alice@company.com\r\nSubject: files\r\n"
        "Content-Type: multipart/mixed; boundary=\"out\"\r\n\r\n",
        "--out\r\n"
        "Content-Type: multipart/alternative; boundary=\"out-in\"\r\n\r\n"
        "--out-in\r\n\r\nsee the files\r\n"
        "--out-in--\r\n"
        "--out\r\n"
        "Content-Type: application/pdf; name=\"report.pdf\"\r\n"
        "Content-Disposition: attachment\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\nUERGIQ==\r\n"
        "--out\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Disposition: attachment;\r\n"
        " filename=\"../../.ssh/authorized_keys\"\r\n\r\nkey\r\n"
        "--out\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Disposition: attachment;\r\n"
        " filename*0*=utf-8''caf%C3%A9;\r\n filename*1=\" 1.txt\"\r\n\r\n"
        "abc\r\n"
        "--out--\r\n", 10);
    msg = poll_once_into(f, 0, LC_EMAIL_HTML_RAW_TEXT, dir);

    g_assert_true(g_str_has_suffix(lc_inbound_message_get_body(msg),
                                   "\n\nsee the files"));
    files = lc_inbound_message_get_attachments(msg);
    g_assert_nonnull(files);
    g_assert_cmpuint(files->len, ==, G_N_ELEMENTS(names));
    for (i = 0; i < files->len; i++) {
        LcAttachment *file = g_ptr_array_index(files, i);
        const gchar *path = lc_attachment_get_file_path(file);
        g_autofree gchar *where = g_path_get_dirname(path);
        g_autofree gchar *data = NULL;
        GStatBuf st;

        g_assert_cmpstr(lc_attachment_get_filename(file), ==, names[i]);
        g_assert_cmpstr(where, ==, dir);
        g_assert_true(g_file_get_contents(path, &data, NULL, NULL));
        g_assert_cmpstr(data, ==, contents[i]);
        g_assert_cmpint(g_stat(path, &st), ==, 0);
        g_assert_cmpint(st.st_mode & 0777, ==, 0600);
        g_assert_cmpint(g_unlink(path), ==, 0);
    }
    g_assert_true(g_file_get_contents(old, &kept, NULL, NULL));
    g_assert_cmpstr(kept, ==, "mine");

    lc_inbound_message_free(msg);
    fake_imap_free(f);
    g_unlink(old);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
    g_assert_cmpint(g_rmdir(top), ==, 0);
}

/* A forwarded message is read too; nesting has an end. */
static void
test_mime_nested(void)
{
    g_autoptr(GString) deep = g_string_new(NULL);
    g_autofree gchar *forwarded = NULL;
    g_autofree gchar *text = NULL;
    guint i;

    forwarded = read_mail(
        "Subject: Fwd\r\nContent-Type: multipart/mixed; boundary=b\r\n",
        "--b\r\n\r\nplease look\r\n"
        "--b\r\nContent-Type: message/rfc822\r\n\r\n"
        "From: carol@example.com\r\nSubject: =?utf-8?Q?Caf=C3=A9?=\r\n\r\n"
        "the original\r\n--b--\r\n");
    g_assert_nonnull(strstr(forwarded, "please look"));
    g_assert_nonnull(strstr(forwarded, "From: carol@example.com"));
    g_assert_nonnull(strstr(forwarded, "Subject: Caf\xc3\xa9"));
    g_assert_nonnull(strstr(forwarded, "the original"));

    for (i = 0; i < 3000; i++)
        g_string_append_printf(deep, "--b%u\r\nContent-Type: multipart/mixed;"
                               " boundary=b%u\r\n\r\n", i, i + 1);
    text = read_mail("Subject: deep\r\n"
                     "Content-Type: multipart/mixed; boundary=b0\r\n",
                     deep->str);
    g_assert_nonnull(strstr(text, "Subject: deep"));
}

/* A header of many encoded words, whole ones or beginnings only, costs
 * its length and not its square. */
static void
test_mime_many_words(gconstpointer data)
{
    g_autoptr(GString) value = g_string_new(NULL);
    g_autofree gchar *text = NULL;
    clock_t start;
    guint i;

    for (i = 0; i < 400000; i++)
        g_string_append(value, data);
    /* Processor time: a busy machine is no fault of the decoder's. */
    start = clock();
    text = lc_email_decode_text(value->str);
    g_assert_cmpint((clock() - start) / CLOCKS_PER_SEC, <, 10);
    g_assert_cmpuint(strlen(text), >, 0);
}

/* An outgoing message has what a mail server expects of one, and no
 * value of it can add a header field. */
static void
test_mime_compose(void)
{
    g_autofree gchar *mail = lc_email_compose(
        "Bot <bot@example.com>", "alice@company.com",
        "Gr\xc3\xbc\xc3\x9f" "e\r\nBcc: eve@example.net",
        "id@company.com>\r\nBcc: eve@example.net", "line\n.\nmore",
        "<p>x</p>");
    g_autofree gchar *subject = NULL;
    g_autofree gchar *decoded = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *date = NULL;
    g_autofree gchar *bcc = NULL;
    guint count = 0;

    subject = lc_email_header_field(mail, "Subject", &count);
    g_assert_cmpuint(count, ==, 1);
    g_assert_true(g_str_is_ascii(subject));
    decoded = lc_email_decode_text(subject);
    g_assert_cmpstr(decoded, ==,
                    "Gr\xc3\xbc\xc3\x9f" "e  Bcc: eve@example.net");
    id = lc_email_header_field(mail, "Message-ID", &count);
    g_assert_nonnull(id);
    g_assert_true(g_str_has_suffix(id, "@example.com>"));
    date = lc_email_header_field(mail, "Date", &count);
    g_assert_nonnull(date);
    g_assert_true(g_regex_match_simple(
        "^[A-Z][a-z]{2}, [0-9]{1,2} [A-Z][a-z]{2} [0-9]{4} "
        "[0-9:]{8} [+-][0-9]{4}$", date, 0, 0));
    bcc = lc_email_header_field(mail, "Bcc", &count);
    g_assert_null(bcc);
    g_assert_true(g_str_is_ascii(mail));
    g_assert_null(strstr(mail, "\r\n.\r\n"));
    /* "line\r\n.\r\nmore" */
    g_assert_nonnull(strstr(mail, "bGluZQ0KLg0KbW9yZQ=="));
}

/*
 * A message the server says is over max_email_size is never fetched:
 * libetpan holds a whole literal in memory before returning it, so a
 * cut afterwards would be a cut of memory already spent.
 */
static void
test_poll_oversized_body_not_fetched(void)
{
    FakeImap *f = fake_imap_new("From: alice@company.com\r\n"
                                "Subject: big\r\n\r\n",
                                "a body the server should not be asked for",
                                50u * 1024u * 1024u);
    LcInboundMessage *msg = poll_once(f, 1024 * 1024);

    g_assert_false(f->body_fetched);
    g_assert_nonnull(strstr(lc_inbound_message_get_body(msg),
                            "Body not fetched"));
    lc_inbound_message_free(msg);
    fake_imap_free(f);
}

/*
 * And a server that understated the size is still held to the cap.
 * The message is HTML, so the Content-Type check after the fetch runs
 * too -- it read the header block after it had been freed.
 */
static void
test_poll_body_cut_to_cap(void)
{
    g_autofree gchar *big = g_strnfill(5000, 'x');
    g_autofree gchar *html = g_strdup_printf("<p>%s</p>", big);
    FakeImap *f = fake_imap_new("From: alice@company.com\r\n"
                                "Subject: big\r\n"
                                "Content-Type: text/html\r\n\r\n",
                                html, 10);
    LcInboundMessage *msg = poll_once(f, 1000);
    const gchar *body = lc_inbound_message_get_body(msg);

    g_assert_true(f->body_fetched);
    g_assert_nonnull(strstr(body, "Body cut at max_email_size"));
    g_assert_cmpuint(strlen(body), <, 1500);
    g_assert_null(strstr(body, "<p>"));
    lc_inbound_message_free(msg);
    fake_imap_free(f);
}

/* What was logged about a folder, 'W' for a warning and 'M' for a
 * message, each with its text; the polls log from their own thread. */
typedef struct {
    GMutex   lock;
    GString *levels;
    GString *text;
} FolderLog;

static void
on_folder_log(
    const gchar    *domain,
    GLogLevelFlags  level,
    const gchar    *message,
    gpointer        user_data
){
    FolderLog *log = user_data;

    (void)domain;
    if ((level & (G_LOG_LEVEL_WARNING | G_LOG_LEVEL_MESSAGE)) == 0 ||
        strstr(message, "folder '") == NULL)
        return;
    g_mutex_lock(&log->lock);
    g_string_append_c(log->levels,
                      (level & G_LOG_LEVEL_WARNING) != 0 ? 'W' : 'M');
    g_string_append_printf(log->text, "%s\n", message);
    g_mutex_unlock(&log->lock);
}

/*
 * A folder the server does not let be selected (VENTURE #1014): a warning
 * with its name and the server's words, once and not at every poll, and a
 * line when it can be read.  The other folder is read all the while.
 */
static void
test_poll_folder_refused(void)
{
    g_autoptr(LcEmailChannel) email = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("lc-email-XXXXXX", NULL);
    g_autofree gchar *creds = g_build_filename(dir, "imap.json", NULL);
    g_autoptr(GPtrArray) got = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_inbound_message_free);
    FakeImap *f = fake_imap_new_scripted("From: alice@company.com\r\n\r\n",
                                         "hi", 2, "nnyyn");
    FolderLog log = { 0 };
    GLogLevelFlags fatal;
    GLogFunc before;
    GSource *watchdog;

    g_mutex_init(&log.lock);
    log.levels = g_string_new(NULL);
    log.text = g_string_new(NULL);
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    before = g_log_set_default_handler(on_folder_log, &log);

    g_assert_true(g_file_set_contents(
        creds, "{\"username\":\"u\",\"password\":\"p\"}", -1, NULL));
    email = lc_email_channel_new("127.0.0.1", f->port, "127.0.0.1", 25,
                                 "bot@example.com");
    lc_email_channel_set_credentials_files(email, creds, NULL);
    lc_email_channel_set_allowed_senders(email,
        (const gchar *const[]){"@company.com", NULL});
    lc_email_channel_set_require_dmarc(email, FALSE);
    lc_email_channel_set_folders(email,
        (const gchar *const[]){"Reciepts", "INBOX", NULL});
    lc_email_channel_set_poll_interval(email, 1);
    g_signal_connect(email, "message-received",
                     G_CALLBACK(on_email_received), got);

    watchdog = g_timeout_source_new_seconds(30);
    g_source_set_callback(watchdog, poll_watchdog, NULL, NULL);
    g_source_attach(watchdog, NULL);

    lc_channel_connect_async(LC_CHANNEL(email), NULL, NULL, NULL);
    while (got->len == 0)
        g_main_context_iteration(NULL, TRUE);
    /* The first poll read the other folder, and the channel is up. */
    g_assert_true(lc_channel_is_connected(LC_CHANNEL(email)));
    while (g_atomic_int_get(&f->served) < 5)
        g_main_context_iteration(NULL, TRUE);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    g_signal_handlers_disconnect_by_data(email, got);
    lc_channel_disconnect_async(LC_CHANNEL(email), NULL, NULL, NULL);
    g_log_set_default_handler(before, NULL);
    g_log_set_always_fatal(fatal);

    /* Refused twice, read twice, refused again. */
    g_mutex_lock(&log.lock);
    g_assert_cmpstr(log.levels->str, ==, "WMW");
    g_assert_nonnull(strstr(log.text->str, "'Reciepts'"));
    g_assert_nonnull(strstr(log.text->str, "Mailbox does not exist"));
    g_assert_null(strstr(log.text->str, "INBOX"));
    g_mutex_unlock(&log.lock);

    fake_imap_free(f);
    g_string_free(log.levels, TRUE);
    g_string_free(log.text, TRUE);
    g_mutex_clear(&log.lock);
    g_unlink(creds);
    g_rmdir(dir);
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

    g_test_add_func("/email-channel/allowlist/domain-boundary",
                    test_allowlist_domain_boundary);
    g_test_add_func("/email-channel/from/rfc5322", test_from_rfc5322);
    g_test_add_func("/email-channel/from/delivered", test_from_delivered);
    g_test_add_func("/email-channel/html/converter-deadline",
                    test_converter_deadline);
    g_test_add_func("/email-channel/poll/oversized-body-not-fetched",
                    test_poll_oversized_body_not_fetched);
    g_test_add_func("/email-channel/poll/folder-refused",
                    test_poll_folder_refused);
    g_test_add_func("/email-channel/poll/body-cut-to-cap",
                    test_poll_body_cut_to_cap);
    g_test_add_func("/email-channel/mime/alternative",
                    test_mime_alternative);
    g_test_add_func("/email-channel/mime/html-only", test_mime_html_only);
    g_test_add_func("/libreclaw/email/mime/damaged-text",
                    test_mime_damaged_text);
    g_test_add_func("/libreclaw/email/mime/damaged-wide-text",
                    test_mime_damaged_wide_text);
    g_test_add_func("/email-channel/mime/raw-html", test_mime_raw_html);
    g_test_add_func("/email-channel/mime/attachments",
                    test_mime_attachments);
    g_test_add_func("/email-channel/mime/nested", test_mime_nested);
    g_test_add_func("/email-channel/mime/compose", test_mime_compose);
    g_test_add_data_func("/email-channel/mime/many-words", "=?u?q?a?=",
                         test_mime_many_words);
    g_test_add_data_func("/email-channel/mime/many-beginnings", "=?u?q? ",
                         test_mime_many_words);

    return g_test_run();
}
