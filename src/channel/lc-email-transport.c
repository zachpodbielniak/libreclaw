/*
 * lc-email-transport.c - The email channel's IMAP and SMTP connections
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * libetpan speaks the protocols.  The connection is opened here, because
 * two things its own connect helpers do were wrong for us: the greeting
 * was read with no timeout anybody had set (300 seconds against a server
 * that never spoke), and TLS accepted any certificate at all.
 */

#include "libreclaw.h"
#include "channel/lc-email-transport.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

/*
 * host_is_loopback:
 *
 * Whether @host names this machine's loopback, decided on the name as
 * configured: what a name resolves to is the resolver's word.
 */
static gboolean
host_is_loopback(const gchar *host)
{
    g_autoptr(GInetAddress) address = NULL;

    if (g_ascii_strcasecmp(host, "localhost") == 0)
        return TRUE;
    address = g_inet_address_new_from_string(host);
    return address != NULL && g_inet_address_get_is_loopback(address);
}

/* Tells the server which name we came for (SNI), unless it is an address. */
static void
set_server_name(
    struct mailstream_ssl_context *context,
    void                          *data
){
    const gchar *host = data;

    if (!g_hostname_is_ip_address(host))
        mailstream_ssl_set_server_name(context, (char *)host);
}

/*
 * peer_chain:
 *
 * The certificates the server presented on @stream, its own first and
 * each holding the next as its issuer.  %NULL when there are none, or
 * one cannot be read.
 */
static GTlsCertificate *
peer_chain(
    mailstream  *stream,
    GError     **error
){
    GType type = g_tls_backend_get_certificate_type(
        g_tls_backend_get_default());
    GTlsCertificate *issuer = NULL;
    carray *chain;
    guint i;

    chain = mailstream_get_certificate_chain(stream);
    if (chain == NULL || carray_count(chain) == 0) {
        if (chain != NULL)
            mailstream_certificate_chain_free(chain);
        g_set_error(error, G_TLS_ERROR, G_TLS_ERROR_BAD_CERTIFICATE,
                    "the server presented no certificate");
        return NULL;
    }

    /* From the root end, since each one names its issuer when made. */
    for (i = carray_count(chain); i > 0; i--) {
        MMAPString *der = carray_get(chain, i - 1);
        g_autoptr(GByteArray) bytes = g_byte_array_new();
        GTlsCertificate *certificate;

        g_byte_array_append(bytes, (const guint8 *)der->str,
                            (guint)der->len);
        certificate = g_initable_new(type, NULL, error,
                                     "certificate", bytes,
                                     "issuer", issuer, NULL);
        g_clear_object(&issuer);
        if (certificate == NULL)
            break;
        issuer = certificate;
    }
    mailstream_certificate_chain_free(chain);
    return issuer;
}

/*
 * check_server:
 *
 * Whether the server at the other end of @stream proved to be @host:
 * its certificate leads to one that @database (the system's when %NULL)
 * trusts, is in date, and names @host.  libetpan completes a handshake
 * with any certificate, so this runs before a password is sent.
 */
static gboolean
check_server(
    mailstream    *stream,
    const gchar   *host,
    guint          port,
    GTlsDatabase  *database,
    GError       **error
){
    g_autoptr(GTlsCertificate) certificate = NULL;
    g_autoptr(GTlsDatabase) trust = NULL;
    g_autoptr(GSocketConnectable) identity = NULL;
    g_autofree gchar *what = NULL;
    GTlsCertificateFlags flags;

    if (host_is_loopback(host))
        return TRUE;

    certificate = peer_chain(stream, error);
    if (certificate == NULL)
        return FALSE;

    trust = database != NULL
        ? g_object_ref(database)
        : g_tls_backend_get_default_database(g_tls_backend_get_default());
    identity = g_network_address_new(host, (guint16)port);
    flags = g_tls_database_verify_chain(
        trust, certificate, G_TLS_DATABASE_PURPOSE_AUTHENTICATE_SERVER,
        identity, NULL, G_TLS_DATABASE_VERIFY_NONE, NULL, error);
    if (flags == G_TLS_CERTIFICATE_NO_FLAGS)
        return TRUE;

    /* What was wrong is worth saying: a private CA and a wrong name have
     * different remedies.  @error is set only when the check itself
     * failed. */
    g_clear_error(error);
    what = g_flags_to_string(G_TYPE_TLS_CERTIFICATE_FLAGS, flags);
    g_set_error(error, G_TLS_ERROR, G_TLS_ERROR_BAD_CERTIFICATE,
                "its certificate is not valid for '%s' (%s)", host, what);
    return FALSE;
}

/*
 * open_stream:
 *
 * A connection to @host, with TLS from the first byte when @tls.  Each
 * read and write on it has the timeout, the greeting's included.
 */
static mailstream *
open_stream(
    const gchar  *host,
    guint         port,
    gboolean      tls,
    GError      **error
){
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketConnectable) address = NULL;
    g_autoptr(GSocketConnection) connection = NULL;
    mailstream *stream;
    gint fd;

    g_socket_client_set_timeout(client, LC_EMAIL_TIMEOUT_SECONDS);
    g_socket_client_set_enable_proxy(client, FALSE);
    address = g_network_address_new(host, (guint16)port);
    connection = g_socket_client_connect(client, address, NULL, error);
    if (connection == NULL)
        return NULL;

    /* libetpan closes the descriptor it is given; GSocket closes its. */
    fd = dup(g_socket_get_fd(g_socket_connection_get_socket(connection)));
    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "%s", g_strerror(errno));
        return NULL;
    }
    stream = tls
        ? mailstream_ssl_open_with_callback_timeout(
              fd, LC_EMAIL_TIMEOUT_SECONDS, set_server_name, (void *)host)
        : mailstream_socket_open_timeout(fd, LC_EMAIL_TIMEOUT_SECONDS);
    if (stream == NULL) {
        close(fd);
        g_set_error(error, G_TLS_ERROR, G_TLS_ERROR_HANDSHAKE,
                    "the TLS handshake failed");
    }
    return stream;
}

/* ========================================================================= */
/* IMAP                                                                      */
/* ========================================================================= */

static gboolean
imap_ok(int r)
{
    return r == MAILIMAP_NO_ERROR ||
           r == MAILIMAP_NO_ERROR_AUTHENTICATED ||
           r == MAILIMAP_NO_ERROR_NON_AUTHENTICATED;
}

/* The steps of lc_email_imap_open() on a connected @imap. */
static gboolean
imap_login(
    mailimap      *imap,
    mailstream    *stream,
    const gchar   *host,
    guint          port,
    const gchar   *username,
    const gchar   *password,
    GTlsDatabase  *database,
    GError       **error
){
    gboolean tls = port == 993;
    int r;

    r = mailimap_connect(imap, stream);
    if (!imap_ok(r)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_CONNECTION,
                    "no IMAP greeting (code %d)", r);
        return FALSE;
    }

    if (!tls && (port == 143 || !host_is_loopback(host))) {
        r = mailimap_socket_starttls_with_callback(imap, set_server_name,
                                                   (void *)host);
        if (!imap_ok(r)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_CONNECTION,
                        "the server did not start TLS (code %d); the "
                        "password is not sent without it", r);
            return FALSE;
        }
        tls = TRUE;
    }
    if (tls && !check_server(imap->imap_stream, host, port, database, error))
        return FALSE;

    r = mailimap_login(imap, username, password);
    if (r != MAILIMAP_NO_ERROR) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_CONNECTION,
                    "login failed for %s (code %d)", username, r);
        return FALSE;
    }
    return TRUE;
}

mailimap *
lc_email_imap_open(
    const gchar   *host,
    guint          port,
    const gchar   *username,
    const gchar   *password,
    GTlsDatabase  *database,
    GError       **error
){
    mailstream *stream;
    mailimap *imap;

    stream = open_stream(host, port, port == 993, error);
    if (stream == NULL) {
        g_prefix_error(error, "IMAP %s:%u: ", host, port);
        return NULL;
    }
    imap = mailimap_new(0, NULL);
    mailimap_set_timeout(imap, LC_EMAIL_TIMEOUT_SECONDS);
    if (imap_login(imap, stream, host, port, username, password, database,
                   error))
        return imap;

    /* Closed, not logged out of: LOGOUT waits for an answer, and this may
     * be a server that gives none. */
    if (imap->imap_stream != NULL) {
        mailstream_close(imap->imap_stream);
        imap->imap_stream = NULL;
    }
    mailimap_free(imap);
    g_prefix_error(error, "IMAP %s:%u: ", host, port);
    return NULL;
}

void
lc_email_imap_close(mailimap *imap)
{
    if (imap == NULL)
        return;
    mailimap_logout(imap);
    mailimap_free(imap);
}

/* ========================================================================= */
/* SMTP                                                                      */
/* ========================================================================= */

/* Reports a failed step of an SMTP session. */
static gboolean
smtp_failed(
    const gchar  *step,
    int           r,
    GError      **error
){
    g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND, "%s failed: %s "
                "(code %d)", step, mailsmtp_strerror(r), r);
    return FALSE;
}

/* The steps of lc_email_smtp_send() on a connected @smtp. */
static gboolean
smtp_session(
    mailsmtp      *smtp,
    mailstream    *stream,
    const gchar   *host,
    guint          port,
    const gchar   *username,
    const gchar   *password,
    GTlsDatabase  *database,
    const gchar   *from,
    const gchar   *to,
    const gchar   *message,
    GError       **error
){
    gboolean tls = port == 465;
    clist *recipients;
    int r;

    r = mailsmtp_connect(smtp, stream);
    if (r != MAILSMTP_NO_ERROR)
        return smtp_failed("SMTP greeting", r, error);
    r = mailesmtp_ehlo(smtp);
    if (r != MAILSMTP_NO_ERROR)
        r = mailsmtp_helo(smtp);
    if (r != MAILSMTP_NO_ERROR)
        return smtp_failed("SMTP EHLO", r, error);

    if (!tls && (port == 587 || !host_is_loopback(host))) {
        r = mailsmtp_socket_starttls_with_callback(smtp, set_server_name,
                                                   (void *)host);
        if (r != MAILSMTP_NO_ERROR)
            return smtp_failed("SMTP STARTTLS", r, error);
        tls = TRUE;
    }
    if (tls && !check_server(smtp->stream, host, port, database, error))
        return FALSE;
    if (tls && port != 465) {
        /* What the server offered before TLS does not count (RFC 3207). */
        r = mailesmtp_ehlo(smtp);
        if (r != MAILSMTP_NO_ERROR)
            return smtp_failed("SMTP EHLO after STARTTLS", r, error);
    }

    r = mailsmtp_auth(smtp, username, password);
    if (r != MAILSMTP_NO_ERROR)
        return smtp_failed("SMTP auth", r, error);

    recipients = smtp_address_list_new();
    smtp_address_list_add(recipients, (char *)to);
    r = mailsmtp_send(smtp, from, recipients, message, strlen(message));
    smtp_address_list_free(recipients);
    if (r != MAILSMTP_NO_ERROR)
        return smtp_failed("SMTP send", r, error);
    return TRUE;
}

gboolean
lc_email_smtp_send(
    const gchar   *host,
    guint          port,
    const gchar   *username,
    const gchar   *password,
    GTlsDatabase  *database,
    const gchar   *from,
    const gchar   *to,
    const gchar   *message,
    GError       **error
){
    mailstream *stream;
    mailsmtp *smtp;
    gboolean ok;

    stream = open_stream(host, port, port == 465, error);
    if (stream == NULL) {
        g_prefix_error(error, "SMTP %s:%u: ", host, port);
        return FALSE;
    }
    smtp = mailsmtp_new(0, NULL);
    mailsmtp_set_timeout(smtp, LC_EMAIL_TIMEOUT_SECONDS);
    ok = smtp_session(smtp, stream, host, port, username, password,
                      database, from, to, message, error);
    if (ok) {
        mailsmtp_quit(smtp);
    } else {
        /* No QUIT: it would wait on a server that may not answer. */
        if (smtp->stream != NULL) {
            mailstream_close(smtp->stream);
            smtp->stream = NULL;
        }
        g_prefix_error(error, "SMTP %s:%u: ", host, port);
    }
    mailsmtp_free(smtp);
    return ok;
}
