/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-email-transport.c - Whom the email channel gives its password to,
 * and what waits while it talks to a mail server
 *
 * The servers are threads of this process on 127.0.0.1.  A client that
 * must not be exempt as loopback connects to 0.0.0.0, which is not a
 * loopback address by name and reaches the same listener.  Nothing here
 * takes a connection off the machine.
 */

#include "libreclaw.h"
#include "channel/lc-email-channel-private.h"

#include <glib/gstdio.h>
#include <string.h>

/* Not loopback as written, and still this machine. */
#define FAR_HOST "0.0.0.0"

/* A CA made for this test, one certificate of its for 0.0.0.0 and one
 * for mail.example.com, sharing a key.  They secure nothing. */
static const gchar ca_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBbzCCARSgAwIBAgIUEcxXBszwrm2GXFV38BCRfih9IqUwCgYIKoZIzj0EAwIw\n"
    "HDEaMBgGA1UEAwwRbGlicmVjbGF3IHRlc3QgQ0EwIBcNMjYxMjIzMjM1MDM1WhgP\n"
    "MjEyNjExMjkyMzUwMzVaMBwxGjAYBgNVBAMMEWxpYnJlY2xhdyB0ZXN0IENBMFkw\n"
    "EwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEtaJ1ILv8OhHTnZ2L/RgiDhG6EdyzFbog\n"
    "UC4gTBCTYZ7FcFBd2niiOR5Rc5auV6rNx+sGwGEBWvtyNx4t0izJfKMyMDAwHQYD\n"
    "VR0OBBYEFMuJTjLqJYgsFzLfSqDmSGDvwd4JMA8GA1UdEwEB/wQFMAMBAf8wCgYI\n"
    "KoZIzj0EAwIDSQAwRgIhAPV6PuOxCyz/i5Rb2t3Yu/zfaq6CMCMEP7k+v5lHWZmw\n"
    "AiEApe1QDUcKL673Y3ISYirOMjMrvkm1ktQPGeauFDpLJUc=\n"
    "-----END CERTIFICATE-----\n";
static const gchar server_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBaDCCAQ6gAwIBAgIUdBrl+9guZi/0dWXVbAr6G4wKwRgwCgYIKoZIzj0EAwIw\n"
    "HDEaMBgGA1UEAwwRbGlicmVjbGF3IHRlc3QgQ0EwIBcNMjYxMjIzMjM1MDM1WhgP\n"
    "MjEyNjExMjkyMzUwMzVaMCAxHjAcBgNVBAMMFWxpYnJlY2xhdyB0ZXN0IHNlcnZl\n"
    "cjBZMBMGByqGSM49AgEGCCqGSM49AwEHA0IABO5pcL9XuUji2ZDVEB0gBWd/x+Gf\n"
    "02Kl2BPanzG2+/VqpsGxSwRbc7OtyHDbEVnqLUTOV9fpJ3AFXuHMkLuxceGjKDAm\n"
    "MA8GA1UdEQQIMAaHBAAAAAAwEwYDVR0lBAwwCgYIKwYBBQUHAwEwCgYIKoZIzj0E\n"
    "AwIDSAAwRQIgNz+/gPzlJdWC+i8bPrCMn45MZ2B6yM4oG+X3fCI8FzwCIQC4zzee\n"
    "+u8HJ1BAjIXVG47iZMWzWKqMvL4vd/vXo9wotQ==\n"
    "-----END CERTIFICATE-----\n";
static const gchar other_name_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBZDCCAQqgAwIBAgIUdBrl+9guZi/0dWXVbAr6G4wKwRkwCgYIKoZIzj0EAwIw\n"
    "HDEaMBgGA1UEAwwRbGlicmVjbGF3IHRlc3QgQ0EwIBcNMjYxMjIzMjM1MDM1WhgP\n"
    "MjEyNjExMjkyMzUwMzVaMBAxDjAMBgNVBAMMBW90aGVyMFkwEwYHKoZIzj0CAQYI\n"
    "KoZIzj0DAQcDQgAE7mlwv1e5SOLZkNUQHSAFZ3/H4Z/TYqXYE9qfMbb79WqmwbFL\n"
    "BFtzs63IcNsRWeotRM5X1+kncAVe4cyQu7Fx4aM0MDIwGwYDVR0RBBQwEoIQbWFp\n"
    "bC5leGFtcGxlLmNvbTATBgNVHSUEDDAKBggrBgEFBQcDATAKBggqhkjOPQQDAgNI\n"
    "ADBFAiAoSqSOlEksfHIesiAZgaH6QdHVor2IDUftzOlWiq664AIhAKaQJFlRn6jM\n"
    "1WFQ5ufApGp/gM2Gym/+LUijcCv+IuUG\n"
    "-----END CERTIFICATE-----\n";
static const gchar key_pem[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgRnBAGLgfQpJ6/Oe9\n"
    "z5NXO/9fte+vm1dFi/95yDXlrOehRANCAATuaXC/V7lI4tmQ1RAdIAVnf8fhn9Ni\n"
    "pdgT2p8xtvv1aqbBsUsEW3Ozrchw2xFZ6i1EzlfX6SdwBV7hzJC7sXHh\n"
    "-----END PRIVATE KEY-----\n";

typedef enum {
    TLS_REFUSED,    /* STARTTLS is an unknown command */
    TLS_STARTTLS,
    TLS_AT_ONCE
} FakeTls;

/*
 * One fake server, IMAP or SMTP.  Serves connections one after another
 * until closed, and keeps every line it is sent.
 */
typedef struct {
    gboolean         smtp;
    FakeTls          tls;
    gboolean         silent;    /* accepts and never greets */
    const gchar     *certificate;
    const gchar     *password;  /* the one LOGIN accepts */
    GSocketListener *listener;
    guint16          port;
    GCancellable    *stop;
    GThread         *thread;
    GMutex           lock;
    GString         *seen;      /* under @lock */
} FakeMail;

static void
say(
    GIOStream   *stream,
    const gchar *text
){
    g_output_stream_write_all(g_io_stream_get_output_stream(stream), text,
                              strlen(text), NULL, NULL, NULL);
}

/* One line without its CRLF, a byte at a time: a buffered reader would
 * take the client's TLS hello with the line before it. */
static gchar *
hear(
    FakeMail  *f,
    GIOStream *stream
){
    GInputStream *in = g_io_stream_get_input_stream(stream);
    GString *line = g_string_new(NULL);
    gchar c;

    while (g_input_stream_read(in, &c, 1, f->stop, NULL) == 1) {
        if (c == '\n') {
            if (line->len > 0 && line->str[line->len - 1] == '\r')
                g_string_truncate(line, line->len - 1);
            g_mutex_lock(&f->lock);
            g_string_append_printf(f->seen, "%s\n", line->str);
            g_mutex_unlock(&f->lock);
            return g_string_free(line, FALSE);
        }
        g_string_append_c(line, c);
    }
    g_string_free(line, TRUE);
    return NULL;
}

static GIOStream *
secure(
    FakeMail  *f,
    GIOStream *plain
){
    g_autofree gchar *pem = g_strconcat(f->certificate, key_pem, NULL);
    g_autoptr(GTlsCertificate) certificate = NULL;
    g_autoptr(GIOStream) tls = NULL;
    g_autoptr(GError) error = NULL;

    certificate = g_tls_certificate_new_from_pem(pem, -1, &error);
    g_assert_no_error(error);
    tls = g_tls_server_connection_new(plain, certificate, &error);
    g_assert_no_error(error);
    if (!g_tls_connection_handshake(G_TLS_CONNECTION(tls), f->stop, NULL))
        return NULL;
    return g_steal_pointer(&tls);
}

static void
serve_imap(
    FakeMail  *f,
    GIOStream *stream
){
    gchar *line;

    while ((line = hear(f, stream)) != NULL) {
        g_auto(GStrv) words = g_strsplit(line, " ", 3);
        g_autofree gchar *reply = NULL;
        const gchar *command = words[0] != NULL && words[1] != NULL
            ? words[1] : "";

        g_free(line);
        if (g_ascii_strcasecmp(command, "STARTTLS") == 0 &&
            f->tls == TLS_STARTTLS)
        {
            g_autoptr(GIOStream) tls = NULL;

            reply = g_strdup_printf("%s OK go\r\n", words[0]);
            say(stream, reply);
            tls = secure(f, stream);
            if (tls != NULL)
                serve_imap(f, tls);
            return;
        }
        if (g_ascii_strcasecmp(command, "LOGIN") == 0) {
            gboolean good = words[2] != NULL &&
                            strstr(words[2], f->password) != NULL;

            reply = g_strdup_printf("%s %s\r\n", words[0],
                                    good ? "OK in" : "NO wrong password");
        } else if (g_ascii_strcasecmp(command, "SELECT") == 0) {
            reply = g_strdup_printf("* 0 EXISTS\r\n* 0 RECENT\r\n"
                                    "%s OK [READ-WRITE] done\r\n",
                                    words[0]);
        } else if (g_ascii_strcasecmp(command, "UID") == 0) {
            reply = g_strdup_printf("* SEARCH\r\n%s OK done\r\n",
                                    words[0]);
        } else if (g_ascii_strcasecmp(command, "LOGOUT") == 0) {
            reply = g_strdup_printf("* BYE\r\n%s OK done\r\n", words[0]);
            say(stream, reply);
            return;
        } else {
            reply = g_strdup_printf("%s BAD unknown\r\n", words[0]);
        }
        say(stream, reply);
    }
}

static void
serve_smtp(
    FakeMail  *f,
    GIOStream *stream,
    gboolean   secured
){
    gboolean data = FALSE;
    gchar *line;

    while ((line = hear(f, stream)) != NULL) {
        g_autofree gchar *owned = line;

        if (data) {
            if (strcmp(owned, ".") == 0) {
                data = FALSE;
                say(stream, "250 taken\r\n");
            }
        } else if (g_str_has_prefix(owned, "EHLO")) {
            say(stream, !secured && f->tls == TLS_STARTTLS
                ? "250-fake\r\n250 STARTTLS\r\n"
                : "250-fake\r\n250 AUTH PLAIN\r\n");
        } else if (g_str_has_prefix(owned, "STARTTLS") &&
                   f->tls == TLS_STARTTLS) {
            g_autoptr(GIOStream) tls = NULL;

            say(stream, "220 go\r\n");
            tls = secure(f, stream);
            if (tls != NULL)
                serve_smtp(f, tls, TRUE);
            return;
        } else if (g_str_has_prefix(owned, "AUTH PLAIN")) {
            /* With the response in the line, or asked for. */
            if (strcmp(g_strchomp(owned), "AUTH PLAIN") == 0) {
                say(stream, "334 \r\n");
                g_free(hear(f, stream));
            }
            say(stream, "235 in\r\n");
        } else if (g_str_has_prefix(owned, "MAIL") ||
                   g_str_has_prefix(owned, "RCPT")) {
            say(stream, "250 ok\r\n");
        } else if (strcmp(owned, "DATA") == 0) {
            data = TRUE;
            say(stream, "354 go on\r\n");
        } else if (strcmp(owned, "QUIT") == 0) {
            say(stream, "221 bye\r\n");
            return;
        } else {
            say(stream, "502 unknown\r\n");
        }
    }
}

static gpointer
fake_mail_thread(gpointer data)
{
    FakeMail *f = data;

    while (TRUE) {
        g_autoptr(GSocketConnection) plain = NULL;
        g_autoptr(GIOStream) stream = NULL;

        plain = g_socket_listener_accept(f->listener, NULL, f->stop, NULL);
        if (plain == NULL)
            return NULL;
        if (f->silent) {
            g_free(hear(f, G_IO_STREAM(plain)));
            continue;
        }
        stream = f->tls == TLS_AT_ONCE
            ? secure(f, G_IO_STREAM(plain))
            : g_object_ref(G_IO_STREAM(plain));
        if (stream == NULL)
            continue;
        say(stream, f->smtp ? "220 fake\r\n"
                            : "* OK [CAPABILITY IMAP4rev1] fake\r\n");
        if (f->smtp)
            serve_smtp(f, stream, f->tls == TLS_AT_ONCE);
        else
            serve_imap(f, stream);
    }
}

/* %NULL when @port may not be bound (0 is any). */
static FakeMail *
fake_mail_new(
    gboolean     smtp,
    FakeTls      tls,
    const gchar *certificate,
    guint16      port
){
    FakeMail *f = g_new0(FakeMail, 1);
    g_autoptr(GInetAddress) lo = g_inet_address_new_loopback(
        G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) address = g_inet_socket_address_new(lo, port);
    g_autoptr(GSocketAddress) bound = NULL;

    f->listener = g_socket_listener_new();
    if (!g_socket_listener_add_address(f->listener, address,
                                       G_SOCKET_TYPE_STREAM,
                                       G_SOCKET_PROTOCOL_TCP, NULL, &bound,
                                       NULL))
    {
        g_object_unref(f->listener);
        g_free(f);
        return NULL;
    }
    f->port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
    f->smtp = smtp;
    f->tls = tls;
    f->certificate = certificate;
    f->password = "made-up-pw";
    f->stop = g_cancellable_new();
    f->seen = g_string_new(NULL);
    g_mutex_init(&f->lock);
    return f;
}

static void
fake_mail_start(FakeMail *f)
{
    f->thread = g_thread_new("fake-mail", fake_mail_thread, f);
}

static gchar *
fake_mail_seen(FakeMail *f)
{
    gchar *seen;

    g_mutex_lock(&f->lock);
    seen = g_strdup(f->seen->str);
    g_mutex_unlock(&f->lock);
    return seen;
}

static void
fake_mail_free(FakeMail *f)
{
    g_cancellable_cancel(f->stop);
    g_thread_join(f->thread);
    g_socket_listener_close(f->listener);
    g_object_unref(f->listener);
    g_object_unref(f->stop);
    g_string_free(f->seen, TRUE);
    g_mutex_clear(&f->lock);
    g_free(f);
}

/* ------------------------------------------------------------------ */

/* Warnings that say no mail is read.  Not g_test_expect_message(): the
 * channel's info lines before one would fail it. */
static guint warned = 0;

static void
on_warning(
    const gchar    *domain,
    GLogLevelFlags  level,
    const gchar    *message,
    gpointer        user_data
){
    (void)user_data;
    if (strstr(message, "no mail is read") != NULL) {
        warned++;
        return;
    }
    g_log_default_handler(domain, level, message, NULL);
    g_error("an unexpected warning");
}

typedef struct {
    gchar          *dir;
    gchar          *credentials;
    LcEmailChannel *email;
} Fixture;

static void
write_credentials(
    Fixture     *fx,
    const gchar *password
){
    g_autofree gchar *json = g_strdup_printf(
        "{\"username\":\"bob\",\"password\":\"%s\"}", password);

    g_assert_true(g_file_set_contents(fx->credentials, json, -1, NULL));
}

/* A channel for @host, reading on @imap_port and sending on @smtp_port. */
static void
fixture_open(
    Fixture     *fx,
    const gchar *host,
    guint        imap_port,
    guint        smtp_port,
    const gchar *trusted_pem
){
    warned = 0;
    fx->dir = g_dir_make_tmp("lc-email-tls-XXXXXX", NULL);
    fx->credentials = g_build_filename(fx->dir, "login.json", NULL);
    write_credentials(fx, "made-up-pw");
    fx->email = lc_email_channel_new(imap_port != 0 ? host : NULL, imap_port,
                                     host, smtp_port, "bot@example.com");
    lc_email_channel_set_credentials_files(fx->email, fx->credentials,
                                           fx->credentials);
    lc_email_channel_set_allowed_senders(fx->email,
        (const gchar *const[]){"@company.com", NULL});
    lc_email_channel_set_require_dmarc(fx->email, FALSE);
    lc_email_channel_set_poll_interval(fx->email, 3600);

    if (trusted_pem != NULL) {
        g_autofree gchar *path = g_build_filename(fx->dir, "ca.pem", NULL);
        g_autoptr(GTlsDatabase) trust = NULL;
        g_autoptr(GError) error = NULL;

        g_assert_true(g_file_set_contents(path, trusted_pem, -1, NULL));
        trust = g_tls_file_database_new(path, &error);
        g_assert_no_error(error);
        lc_email_channel_set_tls_database(fx->email, trust);
        g_unlink(path);
    }
}

static void
fixture_close(Fixture *fx)
{
    lc_channel_disconnect_async(LC_CHANNEL(fx->email), NULL, NULL, NULL);
    g_clear_object(&fx->email);
    g_unlink(fx->credentials);
    g_rmdir(fx->dir);
    g_free(fx->credentials);
    g_free(fx->dir);
}

static gboolean
on_watchdog(gpointer data)
{
    (void)data;
    g_error("nothing happened for 20 seconds");
    return G_SOURCE_REMOVE;
}

static void
on_result(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    (void)source;
    *(GAsyncResult **)user_data = g_object_ref(result);
}

static void
wait_for(GAsyncResult **result)
{
    guint watchdog = g_timeout_add_seconds(20, on_watchdog, NULL);

    while (*result == NULL)
        g_main_context_iteration(NULL, TRUE);
    g_source_remove(watchdog);
}

/* Connects and says whether the login worked. */
static gboolean
connect_channel(
    Fixture  *fx,
    GError  **error
){
    g_autoptr(GAsyncResult) result = NULL;

    lc_channel_connect_async(LC_CHANNEL(fx->email), NULL, on_result,
                             &result);
    wait_for(&result);
    return lc_channel_connect_finish(LC_CHANNEL(fx->email), result, error);
}

static void
send_async(
    Fixture       *fx,
    const gchar   *body,
    GAsyncResult **result
){
    g_autoptr(LcOutboundMessage) msg = lc_outbound_message_new(
        "email", "INBOX", "alice@company.com", body, NULL, NULL);

    lc_channel_send_message_async(LC_CHANNEL(fx->email), msg, NULL,
                                  on_result, result);
}

static gboolean
send_wait(
    Fixture  *fx,
    GError  **error
){
    g_autoptr(GAsyncResult) result = NULL;

    send_async(fx, "hello", &result);
    wait_for(&result);
    return lc_channel_send_message_finish(LC_CHANNEL(fx->email), result,
                                          error);
}

typedef struct {
    FakeTls      tls;
    const gchar *certificate;
    const gchar *trusted;
    gboolean     good;
} TlsCase;

static const TlsCase tls_good = {
    TLS_STARTTLS, server_pem, ca_pem, TRUE };
static const TlsCase tls_untrusted = {
    TLS_STARTTLS, server_pem, NULL, FALSE };
static const TlsCase tls_wrong_name = {
    TLS_STARTTLS, other_name_pem, ca_pem, FALSE };
static const TlsCase tls_none = {
    TLS_REFUSED, server_pem, ca_pem, FALSE };

/* The IMAP password goes to a server that proved its name, and only
 * then (VENTURE #997). */
static void
test_imap_password(gconstpointer data)
{
    const TlsCase *c = data;
    FakeMail *f = fake_mail_new(FALSE, c->tls, c->certificate, 0);
    Fixture fx = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *seen = NULL;

    fake_mail_start(f);
    fixture_open(&fx, FAR_HOST, f->port, 1, c->trusted);
    g_assert_cmpint(connect_channel(&fx, &error), ==, c->good);
    g_assert_cmpuint(warned, ==, c->good ? 0 : 1);
    g_assert_cmpint(lc_channel_is_connected(LC_CHANNEL(fx.email)), ==,
                    c->good);
    fixture_close(&fx);
    seen = fake_mail_seen(f);
    fake_mail_free(f);
    if (c->good) {
        g_assert_no_error(error);
        g_assert_nonnull(strstr(seen, "made-up-pw"));
    } else {
        g_assert_nonnull(error);
        g_assert_null(strstr(seen, "LOGIN"));
        g_assert_null(strstr(seen, "made-up-pw"));
    }
}

/* The same on the port that is TLS from the first byte.  Only root may
 * bind it; `unshare -rn` is root enough. */
static void
test_imap_password_993(gconstpointer data)
{
    const TlsCase *c = data;
    FakeMail *f = fake_mail_new(FALSE, TLS_AT_ONCE, c->certificate, 993);
    Fixture fx = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *seen = NULL;

    if (f == NULL) {
        g_test_skip("port 993 may not be bound");
        return;
    }
    fake_mail_start(f);
    fixture_open(&fx, FAR_HOST, 993, 1, c->trusted);
    g_assert_cmpint(connect_channel(&fx, &error), ==, c->good);
    g_assert_cmpuint(warned, ==, c->good ? 0 : 1);
    fixture_close(&fx);
    seen = fake_mail_seen(f);
    fake_mail_free(f);
    g_assert_cmpint(strstr(seen, "LOGIN") != NULL, ==, c->good);
}

static void
test_smtp_password(gconstpointer data)
{
    const TlsCase *c = data;
    FakeMail *f = fake_mail_new(TRUE, c->tls, c->certificate, 0);
    Fixture fx = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *seen = NULL;

    fake_mail_start(f);
    fixture_open(&fx, FAR_HOST, 0, f->port, c->trusted);
    g_assert_cmpint(send_wait(&fx, &error), ==, c->good);
    fixture_close(&fx);
    seen = fake_mail_seen(f);
    fake_mail_free(f);
    if (c->good)
        g_assert_no_error(error);
    else
        g_assert_nonnull(error);
    g_assert_cmpint(strstr(seen, "AUTH") != NULL, ==, c->good);
    g_assert_cmpint(strstr(seen, "alice@company.com") != NULL, ==, c->good);
}

/*
 * A refused login is not a connection (VENTURE #1001): connect fails,
 * the channel says it is not connected, the log says why, and the
 * corrected credentials file is enough to come up.
 */
static void
test_refused_login(void)
{
    FakeMail *f = fake_mail_new(FALSE, TLS_REFUSED, server_pem, 0);
    Fixture fx = { 0 };
    g_autoptr(GError) error = NULL;

    fake_mail_start(f);
    fixture_open(&fx, "127.0.0.1", f->port, 1, NULL);
    write_credentials(&fx, "mistyped");
    g_assert_false(connect_channel(&fx, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_CHANNEL_CONNECTION);
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(fx.email)));
    g_clear_error(&error);

    /* The same failure is not warned about again. */
    g_assert_false(connect_channel(&fx, &error));
    g_assert_cmpuint(warned, ==, 1);
    g_clear_error(&error);

    write_credentials(&fx, "made-up-pw");
    g_assert_true(connect_channel(&fx, &error));
    g_assert_no_error(error);
    g_assert_true(lc_channel_is_connected(LC_CHANNEL(fx.email)));
    fixture_close(&fx);
    fake_mail_free(f);
}

static gboolean
on_tick(gpointer data)
{
    (*(guint *)data)++;
    return G_SOURCE_CONTINUE;
}

/*
 * A mail server that accepts and says nothing holds up its own message
 * and nothing else (VENTURE #1000): it held the main loop, for five
 * minutes.
 */
static void
test_silent_server_does_not_hold_the_loop(void)
{
    FakeMail *f = fake_mail_new(TRUE, TLS_REFUSED, server_pem, 0);
    Fixture fx = { 0 };
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GError) error = NULL;
    guint ticks = 0;
    guint timer;

    f->silent = TRUE;
    fake_mail_start(f);
    fixture_open(&fx, "127.0.0.1", 0, f->port, NULL);
    timer = g_timeout_add(10, on_tick, &ticks);
    send_async(&fx, "hello", &result);
    while (ticks < 20)
        g_main_context_iteration(NULL, TRUE);
    g_assert_null(result);
    g_source_remove(timer);

    /* The server going away ends the wait. */
    fake_mail_free(f);
    wait_for(&result);
    g_assert_false(lc_channel_send_message_finish(LC_CHANNEL(fx.email),
                                                  result, &error));
    g_assert_nonnull(error);
    fixture_close(&fx);
}

/* Messages go out in the order they were handed over, and a disconnect
 * waits for them: the caller may exit once it completes. */
static void
test_sends_in_order_before_the_disconnect(void)
{
    FakeMail *f = fake_mail_new(TRUE, TLS_REFUSED, server_pem, 0);
    Fixture fx = { 0 };
    g_autoptr(GAsyncResult) first = NULL;
    g_autoptr(GAsyncResult) second = NULL;
    g_autoptr(GAsyncResult) gone = NULL;
    g_autofree gchar *seen = NULL;
    const gchar *a;
    const gchar *b;

    fake_mail_start(f);
    fixture_open(&fx, "127.0.0.1", 0, f->port, NULL);
    send_async(&fx, "part one", &first);
    send_async(&fx, "part two", &second);
    lc_channel_disconnect_async(LC_CHANNEL(fx.email), NULL, on_result,
                                &gone);
    wait_for(&gone);
    g_assert_true(lc_channel_disconnect_finish(LC_CHANNEL(fx.email), gone,
                                               NULL));
    seen = fake_mail_seen(f);
    a = strstr(seen, "Subject: part one");
    b = strstr(seen, "Subject: part two");
    g_assert_nonnull(a);
    g_assert_nonnull(b);
    g_assert_true(a < b);
    wait_for(&first);
    wait_for(&second);
    g_assert_true(lc_channel_send_message_finish(LC_CHANNEL(fx.email),
                                                 first, NULL));
    g_assert_true(lc_channel_send_message_finish(LC_CHANNEL(fx.email),
                                                 second, NULL));
    fixture_close(&fx);
    fake_mail_free(f);
}

int
main(
    int   argc,
    char *argv[]
){
    g_test_init(&argc, &argv, NULL);
    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    g_log_set_handler("LibreClaw", G_LOG_LEVEL_WARNING, on_warning, NULL);

    g_test_add_data_func("/email-transport/imap/trusted", &tls_good,
                         test_imap_password);
    g_test_add_data_func("/email-transport/imap/untrusted", &tls_untrusted,
                         test_imap_password);
    g_test_add_data_func("/email-transport/imap/wrong-name",
                         &tls_wrong_name, test_imap_password);
    g_test_add_data_func("/email-transport/imap/no-tls", &tls_none,
                         test_imap_password);
    g_test_add_data_func("/email-transport/imap/993-trusted", &tls_good,
                         test_imap_password_993);
    g_test_add_data_func("/email-transport/imap/993-untrusted",
                         &tls_untrusted, test_imap_password_993);
    g_test_add_data_func("/email-transport/smtp/trusted", &tls_good,
                         test_smtp_password);
    g_test_add_data_func("/email-transport/smtp/untrusted", &tls_untrusted,
                         test_smtp_password);
    g_test_add_data_func("/email-transport/smtp/wrong-name",
                         &tls_wrong_name, test_smtp_password);
    g_test_add_data_func("/email-transport/smtp/no-tls", &tls_none,
                         test_smtp_password);
    g_test_add_func("/email-transport/connect/refused-login",
                    test_refused_login);
    g_test_add_func("/email-transport/send/silent-server",
                    test_silent_server_does_not_hold_the_loop);
    g_test_add_func("/email-transport/send/in-order-before-disconnect",
                    test_sends_in_order_before_the_disconnect);

    return g_test_run();
}
