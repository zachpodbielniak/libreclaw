/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-http.h - Outbound HTTP requests, and where they may be redirected.
 *
 * libsoup follows a 3xx by default and keeps every request header it was
 * given -- `Authorization` and `xi-api-key` included -- and on a 307 or
 * 308 it sends the body again too.  So a Matrix access token, a bridge
 * bearer, an STT/TTS API key or an API-server key went to whatever host
 * the first server named in its `Location`.
 *
 * Every SoupMessage libreclaw builds is made here, so that decision is
 * taken once rather than at each call site, and each caller has to say
 * whether its request carries a credential -- there is no default.
 * tests/test-http-constructors.sh fails the build on a bare
 * soup_message_new*() anywhere else in src/ or clients/.
 *
 * Private.  Not in <libreclaw.h>, not in PUBLIC_HEADERS, not installed
 * and not scanned into the GIR.  It depends on GLib, GIO and libsoup
 * only, because the same source is compiled into three link units:
 * liblc-1.0 itself, liblc-client-1.0 (clients/client) and the
 * libreclaw-bridge-mcp shim, none of which link the others.
 *
 * Errors are %G_IO_ERROR / %G_IO_ERROR_PERMISSION_DENIED for the same
 * reason: liblc-client has its own error domain and the shim has none,
 * so a domain of liblc's would not reach either of them.
 */

#pragma once

#include <glib.h>
#include <gio/gio.h>
#include <libsoup/soup.h>

G_BEGIN_DECLS

/**
 * LcHttpCredentials:
 * @LC_HTTP_CARRIES_CREDENTIALS: the request carries a credential -- an
 *   `Authorization` header, an API key header, a password or token in
 *   its body -- so it is never redirected
 * @LC_HTTP_NO_CREDENTIALS: the request carries nothing secret, so a
 *   redirect is followed as libsoup would by default
 *
 * What a request carries, which decides whether it may follow a
 * redirect.  Zero is the safe value on purpose, so a zeroed struct
 * member or a forgotten argument refuses rather than follows.
 *
 * (skip)
 */
typedef enum {
    LC_HTTP_CARRIES_CREDENTIALS = 0,
    LC_HTTP_NO_CREDENTIALS
} LcHttpCredentials;

/**
 * lc_http_message_new: (skip)
 * @method: the HTTP method
 * @url: the URL to send it to
 * @credentials: whether the request will carry a credential
 *
 * Creates a #SoupMessage, as soup_message_new() does, with
 * %SOUP_MESSAGE_NO_REDIRECT set when @credentials is
 * %LC_HTTP_CARRIES_CREDENTIALS.
 *
 * The flag is set before the message is returned, so no caller can add
 * the credential first and the flag later -- or forget it.
 *
 * A refused redirect comes back from libsoup as an ordinary 3xx reply.
 * Finish with lc_http_send_finish(), lc_http_send(),
 * lc_http_send_and_read_finish() or lc_http_send_and_read(), or call
 * lc_http_check_redirect() yourself, to turn it into an error naming
 * where the server tried to send it.
 *
 * Returns: (transfer full) (nullable): the message, or %NULL when @url
 *   is not one libsoup can parse
 */
G_GNUC_INTERNAL
SoupMessage *
lc_http_message_new(
    const gchar       *method,
    const gchar       *url,
    LcHttpCredentials  credentials
);

/**
 * lc_http_redirect_refusal: (skip)
 * @requested_url: (nullable): the URL the request was sent to
 * @status: the status the server answered with
 * @location: (nullable): the reply's `Location` header
 *
 * Decides whether a reply is a redirect a credentialed request must not
 * follow and, when it is, says so in words that name where it pointed.
 *
 * Pure: no message and no network, so the decision is testable as data.
 * Only the statuses libsoup would follow count (301, 302, 303, 307 and
 * 308); a 304 or a 300 is the caller's to judge.  A relative @location
 * is resolved against @requested_url.  Only *origins* are named --
 * scheme, host and port -- never a path or query, which can carry a
 * token of their own (a Matrix media URL, a signed download link), and
 * this message reaches logs and an agent's transcript.  The one
 * exception is a same-origin redirect, whose path is named because it
 * is the path to configure on a host the operator already configured.
 *
 * Returns: (transfer full) (nullable): a %G_IO_ERROR_PERMISSION_DENIED
 *   error when the reply is such a redirect, %NULL when it is not
 */
G_GNUC_INTERNAL
GError *
lc_http_redirect_refusal(
    const gchar *requested_url,
    guint        status,
    const gchar *location
);

/**
 * lc_http_check_redirect: (skip)
 * @message: a message whose reply headers have arrived
 * @error: (out) (optional): return location for a #GError
 *
 * Fails when @message refused redirects and the server sent one.
 *
 * A message without %SOUP_MESSAGE_NO_REDIRECT has already followed its
 * redirects by the time this is called, so it always passes.
 *
 * Returns: %TRUE when the reply is not a refused redirect
 */
G_GNUC_INTERNAL
gboolean
lc_http_check_redirect(
    SoupMessage  *message,
    GError      **error
);

/**
 * lc_http_redirect_target: (skip)
 * @message: a message whose reply headers have arrived
 *
 * The absolute URL a refused redirect pointed at, for the one kind of
 * caller that may still go there: one whose follow-up request carries
 * no credential at all.
 *
 * A Matrix media download is that case.  The spec lets a homeserver
 * answer `/download` with a 307 to a CDN or object store holding a
 * signed URL; the credentialed request must not follow it, but a fresh
 * request built with %LC_HTTP_NO_CREDENTIALS and no `Authorization` may
 * -- which is what a browser does across origins.
 *
 * Returns: (transfer full) (nullable): the resolved target, or %NULL
 *   when the reply is not a redirect or names nowhere usable
 */
G_GNUC_INTERNAL
gchar *
lc_http_redirect_target(
    SoupMessage *message
);

/**
 * lc_http_send_finish: (skip)
 * @session: the session the request was sent on
 * @result: the result passed to the soup_session_send_async() callback
 * @error: (out) (optional): return location for a #GError
 *
 * soup_session_send_finish(), then lc_http_check_redirect() on the
 * message the result belongs to.
 *
 * A refused redirect is an error here rather than a body, because every
 * caller reads a body as the answer -- a 302 from a homeserver parsed
 * into "invalid JSON", which sends the reader after the server instead
 * of after the URL that is wrong.
 *
 * Returns: (transfer full) (nullable): the response stream, or %NULL
 */
G_GNUC_INTERNAL
GInputStream *
lc_http_send_finish(
    SoupSession   *session,
    GAsyncResult  *result,
    GError       **error
);

/**
 * lc_http_send_ok_finish: (skip)
 * @session: the session the request was sent on
 * @result: the result passed to the soup_session_send_async() callback
 * @error: (out) (optional): return location for a #GError
 *
 * lc_http_send_finish(), and then only a 2xx answer counts.  For a
 * caller whose body is the thing it asked for -- synthesised audio, a
 * transcript -- so that a server's error page is never taken for it.
 * The error names the status and its phrase, nothing from the body.
 *
 * Returns: (transfer full) (nullable): the response stream, or %NULL
 */
G_GNUC_INTERNAL
GInputStream *
lc_http_send_ok_finish(
    SoupSession   *session,
    GAsyncResult  *result,
    GError       **error
);

/**
 * lc_http_send: (skip)
 * @session: the session to send on
 * @message: the message to send
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * The synchronous form of lc_http_send_finish().
 *
 * Returns: (transfer full) (nullable): the response stream, or %NULL
 */
G_GNUC_INTERNAL
GInputStream *
lc_http_send(
    SoupSession   *session,
    SoupMessage   *message,
    GCancellable  *cancellable,
    GError       **error
);

/**
 * lc_http_send_and_read_finish: (skip)
 * @session: the session the request was sent on
 * @result: the result passed to the
 *   soup_session_send_and_read_async() callback
 * @error: (out) (optional): return location for a #GError
 *
 * soup_session_send_and_read_finish(), then lc_http_check_redirect().
 *
 * Returns: (transfer full) (nullable): the body, or %NULL on error
 */
G_GNUC_INTERNAL
GBytes *
lc_http_send_and_read_finish(
    SoupSession   *session,
    GAsyncResult  *result,
    GError       **error
);

/**
 * lc_http_send_and_read: (skip)
 * @session: the session to send on
 * @message: the message to send
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * The synchronous form of lc_http_send_and_read_finish().
 *
 * Returns: (transfer full) (nullable): the body, or %NULL on error
 */
G_GNUC_INTERNAL
GBytes *
lc_http_send_and_read(
    SoupSession   *session,
    SoupMessage   *message,
    GCancellable  *cancellable,
    GError       **error
);

/**
 * lc_http_host_name: (skip)
 * @host: (nullable): a Host header's value
 *
 * Returns: (transfer full) (nullable): its host part, lowercased and
 *   without an IPv6 address's brackets, or %NULL when it is malformed
 */
G_GNUC_INTERNAL
gchar *
lc_http_host_name(const gchar *host);

/**
 * lc_http_host_is_literal: (skip)
 * @host: (nullable): a Host header's value
 *
 * Whether a request's Host is an IP address or "localhost".  A page on a
 * site whose name was made to resolve to this machine (DNS rebinding) is
 * same-origin with a server here and sends no Origin on a GET, but its
 * browser still names the site in Host.
 *
 * Returns: %TRUE when no DNS name is involved
 */
G_GNUC_INTERNAL
gboolean
lc_http_host_is_literal(const gchar *host);

/**
 * lc_http_bind_address_new: (skip)
 * @bind_address: (nullable): a configured bind address
 * @error: (out) (optional): return location for a #GError
 *
 * The address a listener binds: the IPv4 loopback for %NULL and for
 * "localhost", an IP address as it is written.  Any other name is an error
 * and never another address: a listener that is not where it was told to
 * be is running somewhere nobody knows about.
 *
 * Returns: (transfer full) (nullable): the address, or %NULL with @error
 */
G_GNUC_INTERNAL
GInetAddress *
lc_http_bind_address_new(const gchar *bind_address, GError **error);

G_END_DECLS
