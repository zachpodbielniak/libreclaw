/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-http.c - Outbound HTTP requests, and where they may be redirected.
 *
 * See lc-http.h for why this exists.  Deliberately free of anything of
 * liblc's own (no LC_ERROR, no libreclaw.h): the same file is compiled
 * into liblc-client and the bridge-mcp shim too.
 */

#include "lc-http.h"

/*
 * The origin of a parsed URI -- scheme://host[:port] -- and nothing
 * after it.
 *
 * The path is left out on purpose: a Matrix media download URL, a
 * signed object-store link or an OAuth callback can all carry a
 * capability in the path or query, and this string goes into a GError
 * that reaches the daemon log and, through a tool reply, an agent.
 */
static gchar *
uri_origin(
    GUri *uri
){
    const gchar *scheme;
    const gchar *host;

    scheme = g_uri_get_scheme(uri);
    host   = g_uri_get_host(uri);

    /* g_uri_join() brackets an IPv6 literal, which a printf would not. */
    return g_uri_join(G_URI_FLAGS_NONE,
                      scheme != NULL ? scheme : "http",
                      NULL,
                      host != NULL ? host : "",
                      g_uri_get_port(uri),
                      "",
                      NULL,
                      NULL);
}

SoupMessage *
lc_http_message_new(
    const gchar       *method,
    const gchar       *url,
    LcHttpCredentials  credentials
){
    g_autoptr(SoupMessage) message = NULL;

    g_return_val_if_fail(method != NULL, NULL);
    g_return_val_if_fail(url != NULL, NULL);

    message = soup_message_new(method, url);
    if (message == NULL)
        return NULL;

    /*
     * Set before anything else can touch the message, so no caller can
     * add the credential first and the flag later -- or forget it.
     */
    if (credentials == LC_HTTP_CARRIES_CREDENTIALS)
        soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);

    return (SoupMessage *)g_steal_pointer(&message);
}

GError *
lc_http_redirect_refusal(
    const gchar *requested_url,
    guint        status,
    const gchar *location
){
    g_autoptr(GUri) requested = NULL;
    g_autoptr(GUri) target = NULL;
    g_autofree gchar *from = NULL;
    g_autofree gchar *to = NULL;

    /*
     * Exactly the set libsoup's own redirect handling follows.  A 304 is
     * a cache answer and a 300 is never followed automatically, so
     * neither is a redirect anybody's credential could ride.
     */
    switch (status) {
    case SOUP_STATUS_MOVED_PERMANENTLY:
    case SOUP_STATUS_FOUND:
    case SOUP_STATUS_SEE_OTHER:
    case SOUP_STATUS_TEMPORARY_REDIRECT:
    case SOUP_STATUS_PERMANENT_REDIRECT:
        break;
    default:
        return NULL;
    }

    requested = (requested_url != NULL)
        ? g_uri_parse(requested_url, G_URI_FLAGS_NONE, NULL)
        : NULL;
    from = (requested != NULL) ? uri_origin(requested)
                               : g_strdup("the server");

    /* A relative Location is legal (RFC 9110) and common. */
    if (location != NULL && location[0] != '\0') {
        if (requested != NULL)
            target = g_uri_parse_relative(requested, location,
                                          G_URI_FLAGS_NONE, NULL);
        else
            target = g_uri_parse(location, G_URI_FLAGS_NONE, NULL);
    }

    if (target == NULL) {
        return g_error_new(G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                           "%s answered %u, a redirect to %s; libreclaw "
                           "never sends a credential across a redirect, "
                           "so the request was not repeated -- check the "
                           "URL configured for it",
                           from, status,
                           (location != NULL && location[0] != '\0')
                               ? "an address that does not parse"
                               : "nowhere (no Location header)");
    }

    to = uri_origin(target);

    /*
     * Same origin still refuses: a trailing slash or a moved endpoint is
     * the usual cause, and the fix -- the path it names -- is the same.
     * Naming the path is safe here: it is the path the operator should
     * configure, on a host they already configured.
     */
    if (g_strcmp0(from, to) == 0) {
        return g_error_new(G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                           "%s answered %u, a redirect to %s on the same "
                           "server; libreclaw never sends a credential "
                           "across a redirect, so the request was not "
                           "repeated -- configure that path instead",
                           from, status, g_uri_get_path(target));
    }

    return g_error_new(G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                       "%s answered %u, a redirect to %s; libreclaw never "
                       "sends a credential across a redirect, so the "
                       "request was not repeated -- if %s is where it "
                       "should go, configure that address instead",
                       from, status, to, to);
}

gboolean
lc_http_check_redirect(
    SoupMessage  *message,
    GError      **error
){
    g_autofree gchar *requested_url = NULL;
    GUri *uri;
    GError *refusal;

    g_return_val_if_fail(SOUP_IS_MESSAGE(message), FALSE);

    /*
     * A message that may follow redirects already has; one that reached
     * here with a 3xx anyway (past libsoup's own limit) is not this
     * function's business.
     */
    if ((soup_message_get_flags(message) & SOUP_MESSAGE_NO_REDIRECT) == 0)
        return TRUE;

    uri = soup_message_get_uri(message);
    requested_url = (uri != NULL) ? g_uri_to_string(uri) : NULL;

    refusal = lc_http_redirect_refusal(
        requested_url,
        soup_message_get_status(message),
        soup_message_headers_get_one(
            soup_message_get_response_headers(message), "Location"));

    if (refusal == NULL)
        return TRUE;

    g_propagate_error(error, refusal);
    return FALSE;
}

gchar *
lc_http_redirect_target(
    SoupMessage *message
){
    g_autoptr(GUri) target = NULL;
    const gchar *location;
    GUri *base;

    g_return_val_if_fail(SOUP_IS_MESSAGE(message), NULL);

    /* Same status set as the refusal, so the two never disagree. */
    switch (soup_message_get_status(message)) {
    case SOUP_STATUS_MOVED_PERMANENTLY:
    case SOUP_STATUS_FOUND:
    case SOUP_STATUS_SEE_OTHER:
    case SOUP_STATUS_TEMPORARY_REDIRECT:
    case SOUP_STATUS_PERMANENT_REDIRECT:
        break;
    default:
        return NULL;
    }

    location = soup_message_headers_get_one(
        soup_message_get_response_headers(message), "Location");
    if (location == NULL || location[0] == '\0')
        return NULL;

    base = soup_message_get_uri(message);
    target = (base != NULL)
        ? g_uri_parse_relative(base, location, G_URI_FLAGS_NONE, NULL)
        : g_uri_parse(location, G_URI_FLAGS_NONE, NULL);
    if (target == NULL)
        return NULL;

    /* Only somewhere libsoup would send a request to. */
    if (g_strcmp0(g_uri_get_scheme(target), "http") != 0 &&
        g_strcmp0(g_uri_get_scheme(target), "https") != 0)
        return NULL;

    return g_uri_to_string(target);
}

GInputStream *
lc_http_send_finish(
    SoupSession   *session,
    GAsyncResult  *result,
    GError       **error
){
    g_autoptr(GInputStream) stream = NULL;
    SoupMessage *message;

    g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);

    /* The message the result belongs to, which callbacks are not handed. */
    message = soup_session_get_async_result_message(session, result);
    stream  = soup_session_send_finish(session, result, error);
    if (stream == NULL)
        return NULL;

    if (message != NULL && !lc_http_check_redirect(message, error))
        return NULL;

    return (GInputStream *)g_steal_pointer(&stream);
}

GInputStream *
lc_http_send_ok_finish(
    SoupSession   *session,
    GAsyncResult  *result,
    GError       **error
){
    g_autoptr(GInputStream) stream = NULL;
    SoupMessage *message;
    guint        status;

    stream = lc_http_send_finish(session, result, error);
    if (stream == NULL)
        return NULL;

    message = soup_session_get_async_result_message(session, result);
    if (message == NULL)
        return (GInputStream *)g_steal_pointer(&stream);

    status = soup_message_get_status(message);
    if (!SOUP_STATUS_IS_SUCCESSFUL(status)) {
        const gchar *phrase = soup_message_get_reason_phrase(message);

        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "the server answered HTTP %u%s%s", status,
                    phrase != NULL && phrase[0] != '\0' ? " " : "",
                    phrase != NULL ? phrase : "");
        return NULL;
    }

    return (GInputStream *)g_steal_pointer(&stream);
}

GInputStream *
lc_http_send(
    SoupSession   *session,
    SoupMessage   *message,
    GCancellable  *cancellable,
    GError       **error
){
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);
    g_return_val_if_fail(SOUP_IS_MESSAGE(message), NULL);

    stream = soup_session_send(session, message, cancellable, error);
    if (stream == NULL)
        return NULL;

    if (!lc_http_check_redirect(message, error))
        return NULL;

    return (GInputStream *)g_steal_pointer(&stream);
}

GBytes *
lc_http_send_and_read_finish(
    SoupSession   *session,
    GAsyncResult  *result,
    GError       **error
){
    g_autoptr(GBytes) body = NULL;
    SoupMessage *message;

    g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);

    message = soup_session_get_async_result_message(session, result);
    body    = soup_session_send_and_read_finish(session, result, error);
    if (body == NULL)
        return NULL;

    if (message != NULL && !lc_http_check_redirect(message, error))
        return NULL;

    return (GBytes *)g_steal_pointer(&body);
}

GBytes *
lc_http_send_and_read(
    SoupSession   *session,
    SoupMessage   *message,
    GCancellable  *cancellable,
    GError       **error
){
    g_autoptr(GBytes) body = NULL;

    g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);
    g_return_val_if_fail(SOUP_IS_MESSAGE(message), NULL);

    body = soup_session_send_and_read(session, message, cancellable, error);
    if (body == NULL)
        return NULL;

    if (!lc_http_check_redirect(message, error))
        return NULL;

    return (GBytes *)g_steal_pointer(&body);
}

gchar *
lc_http_host_name(const gchar *host)
{
    const gchar *end;

    if (host == NULL || *host == '\0')
        return NULL;
    if (host[0] == '[') {
        end = strchr(host, ']');
        if (end == NULL || (end[1] != '\0' && end[1] != ':'))
            return NULL;
        return g_ascii_strdown(host + 1, end - host - 1);
    }
    end = strchr(host, ':');
    /* More than one colon without brackets is not a Host value. */
    if (end != NULL && strchr(end + 1, ':') != NULL)
        return NULL;
    return g_ascii_strdown(host, end != NULL ? end - host : -1);
}

gboolean
lc_http_host_is_literal(const gchar *host)
{
    g_autofree gchar *name = lc_http_host_name(host);

    return name != NULL && (g_hostname_is_ip_address(name) ||
                            g_strcmp0(name, "localhost") == 0);
}

GInetAddress *
lc_http_bind_address_new(const gchar *bind_address, GError **error)
{
    GInetAddress *address;

    if (bind_address == NULL ||
        g_ascii_strcasecmp(bind_address, "localhost") == 0)
        return g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);

    address = g_inet_address_new_from_string(bind_address);
    if (address == NULL)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "bind_address '%s' is neither an IP address nor "
                    "\"localhost\" (\"0.0.0.0\" is every interface)",
                    bind_address);
    return address;
}
