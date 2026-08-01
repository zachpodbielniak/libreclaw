/*
 * lc-dashboard-render.c - Server-side HTML rendering for the dashboard
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-dashboard-render.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Escaping                                                            */
/* ------------------------------------------------------------------ */

gchar *
lc_dash_escape(const gchar *text)
{
    GString *out;

    if (text == NULL)
        return g_strdup("");

    out = g_string_new(NULL);

    for (; *text != '\0'; text++) {
        switch (*text) {
        case '&':  g_string_append(out, "&amp;");  break;
        case '<':  g_string_append(out, "&lt;");   break;
        case '>':  g_string_append(out, "&gt;");   break;
        case '"':  g_string_append(out, "&quot;"); break;
        case '\'': g_string_append(out, "&#39;");  break;
        default:   g_string_append_c(out, *text);  break;
        }
    }

    return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------ */
/* Chrome                                                              */
/* ------------------------------------------------------------------ */

/*
 * The HTMX runtime is served from our own origin rather than a CDN:
 * the dashboard binds to a Tailscale address on a private network and
 * must work with no outbound internet access.
 */
static const gchar *DASH_CSS =
    "*{box-sizing:border-box}"
    "body{margin:0;font:14px/1.5 -apple-system,BlinkMacSystemFont,"
    "'Segoe UI',Roboto,sans-serif;background:#0d1117;color:#c9d1d9}"
    "header{background:#161b22;border-bottom:1px solid #30363d;"
    "padding:0 1.5rem;display:flex;align-items:center;gap:1.5rem}"
    "header h1{font-size:1rem;margin:0;padding:1rem 0;color:#58a6ff;"
    "font-weight:600;white-space:nowrap}"
    "nav{display:flex;gap:.25rem;flex-wrap:wrap}"
    "nav a{color:#8b949e;text-decoration:none;padding:1rem .75rem;"
    "border-bottom:2px solid transparent;font-size:.875rem}"
    "nav a:hover{color:#c9d1d9}"
    "nav a.active{color:#c9d1d9;border-bottom-color:#f78166}"
    "main{padding:1.5rem;max-width:1400px;margin:0 auto}"
    "h2{font-size:1.25rem;margin:0 0 1rem;font-weight:600}"
    ".cards{display:grid;grid-template-columns:repeat(auto-fill,"
    "minmax(180px,1fr));gap:1rem;margin-bottom:1.5rem}"
    ".card{background:#161b22;border:1px solid #30363d;border-radius:6px;"
    "padding:1rem}"
    ".card .label{color:#8b949e;font-size:.75rem;text-transform:uppercase;"
    "letter-spacing:.05em}"
    ".card .value{font-size:1.5rem;font-weight:600;margin-top:.25rem;"
    "word-break:break-all}"
    ".panel{background:#161b22;border:1px solid #30363d;border-radius:6px;"
    "overflow:hidden;margin-bottom:1.5rem}"
    ".panel-head{padding:.75rem 1rem;border-bottom:1px solid #30363d;"
    "font-weight:600;font-size:.875rem;display:flex;"
    "justify-content:space-between;align-items:center}"
    ".scroll{overflow-x:auto}"
    "table{width:100%;border-collapse:collapse;font-size:.8125rem}"
    "th{text-align:left;padding:.5rem 1rem;color:#8b949e;font-weight:600;"
    "border-bottom:1px solid #30363d;white-space:nowrap}"
    "td{padding:.5rem 1rem;border-bottom:1px solid #21262d;"
    "vertical-align:top}"
    "tr:last-child td{border-bottom:none}"
    "code{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;"
    "font-size:.8125rem;background:#21262d;padding:.1rem .35rem;"
    "border-radius:3px}"
    "pre{margin:0;white-space:pre-wrap;word-break:break-word;"
    "font-family:ui-monospace,SFMono-Regular,Menlo,monospace;"
    "font-size:.75rem;color:#8b949e}"
    ".empty{padding:2rem;text-align:center;color:#8b949e}"
    /* Inbox action controls (0.25.8). Forms are inline-block so the
     * buttons sit in a row rather than stacking as block elements. */
    ".actions{white-space:nowrap}"
    ".actions form{display:inline-block;margin:0 .15rem 0 0}"
    ".actions button,.answer button{background:#21262d;color:#c9d1d9;"
    "border:1px solid #30363d;border-radius:4px;padding:.15rem .5rem;"
    "font-size:.75rem;cursor:pointer;font-family:inherit}"
    ".actions button:hover,.answer button:hover{background:#30363d}"
    ".actions button.danger{border-color:#a40e26;color:#ff7b72}"
    ".actions button.danger:hover{background:#a40e26;color:#fff}"
    "tr.detail td{padding-top:0;border-bottom:1px solid #21262d}"
    "tr.detail pre{margin:.25rem 0 .5rem 0;color:#c9d1d9}"
    ".answer{display:flex;gap:.4rem;margin:.25rem 0 .25rem 0}"
    ".answer input[type=text]{flex:1;background:#0d1117;color:#c9d1d9;"
    "border:1px solid #30363d;border-radius:4px;padding:.25rem .5rem;"
    "font-size:.8125rem;font-family:inherit}"
    ".pill{display:inline-block;padding:.1rem .5rem;border-radius:10px;"
    "font-size:.75rem;font-weight:600}"
    ".ok{background:#1a7f37;color:#fff}"
    ".warn{background:#9e6a03;color:#fff}"
    ".bad{background:#a40e26;color:#fff}"
    ".muted{color:#8b949e}"
    ".right{text-align:right}"
    "a{color:#58a6ff}";

typedef struct {
    const gchar *slug;
    const gchar *path;
    const gchar *label;
} NavItem;

static const NavItem NAV[] = {
    { "overview", "/",          "Overview" },
    { "sessions", "/sessions",  "Sessions" },
    { "skills",   "/skills",    "Skills"   },
    { "inbox",    "/inbox",     "Inbox"    },
    { "costs",    "/costs",     "Costs"    },
    { "subagent", "/subagent",  "Subagent" },
    { "cron",     "/cron",      "Cron"     },
    { "messages", "/messages",  "Messages" },
    { "audit",    "/audit",     "Audit"    },
};

gchar *
lc_dash_page(const gchar *active,
             const gchar *title,
             const gchar *body_html,
             guint        api_port)
{
    GString          *out;
    g_autofree gchar *safe_title = NULL;
    gsize             i;

    safe_title = lc_dash_escape(title);

    out = g_string_new(NULL);
    g_string_append(out,
        "<!DOCTYPE html><html lang=\"en\"><head>"
        "<meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,"
        "initial-scale=1\">");
    g_string_append_printf(out, "<title>%s &middot; LibreClaw</title>",
                           safe_title);
    g_string_append_printf(out, "<style>%s</style>", DASH_CSS);
    /* Browsers request /favicon.ico unprompted on every page load.
     * Without this each one logged a 404, which buries real errors in
     * the console. An inline data URI means the request never leaves
     * the page. */
    g_string_append(out,
        "<link rel=\"icon\" href=\"data:image/svg+xml,"
        "%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 16 16'"
        "%3E%3Crect width='16' height='16' rx='3' fill='%230d1117'/"
        "%3E%3Ctext x='8' y='12' font-size='11' text-anchor='middle'"
        " fill='%2358a6ff'%3EL%3C/text%3E%3C/svg%3E\">");
    g_string_append(out, "</head><body>");

    g_string_append(out, "<header><h1>LibreClaw</h1><nav>");
    for (i = 0; i < G_N_ELEMENTS(NAV); i++) {
        g_string_append_printf(out,
            "<a href=\"%s\"%s>%s</a>",
            NAV[i].path,
            g_strcmp0(NAV[i].slug, active) == 0 ? " class=\"active\"" : "",
            NAV[i].label);
    }
    /*
     * Two things matter in this link.
     *
     * The trailing slash is load-bearing: index.html references its
     * assets relatively, so at "/visualizer" they resolve to "/js/..."
     * and 404, rendering a blank page.  The server also redirects the
     * bare path, but linking correctly avoids the extra round trip.
     *
     * The SSE stream lives on the API server, not here, so hand it the
     * real port rather than letting it guess from window.location.
     * Defaults differ (dashboard 8484, API 8081) and either may be
     * overridden in config.
     */
    if (api_port > 0) {
        g_string_append_printf(out,
            "<a href=\"/visualizer/?apiPort=%u\" target=\"_blank\">"
            "Visualizer</a>", api_port);
    } else {
        g_string_append(out,
            "<a href=\"/visualizer/\" target=\"_blank\">Visualizer</a>");
    }
    g_string_append(out, "</nav></header>");

    g_string_append_printf(out, "<main><h2>%s</h2>%s</main>",
                           safe_title,
                           body_html != NULL ? body_html : "");

    g_string_append(out, "</body></html>");

    return g_string_free(out, FALSE);
}

gchar *
lc_dash_table_open(const gchar * const *headers)
{
    GString *out;
    gsize    i;

    out = g_string_new("<div class=\"scroll\"><table><thead><tr>");

    for (i = 0; headers != NULL && headers[i] != NULL; i++) {
        g_autofree gchar *safe = lc_dash_escape(headers[i]);
        g_string_append_printf(out, "<th>%s</th>", safe);
    }

    g_string_append(out, "</tr></thead><tbody>");

    return g_string_free(out, FALSE);
}

gchar *
lc_dash_empty_state(const gchar *message)
{
    g_autofree gchar *safe = lc_dash_escape(message);

    return g_strdup_printf("<div class=\"empty\">%s</div>", safe);
}
