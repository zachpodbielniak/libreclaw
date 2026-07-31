/*
 * lc-dashboard-render.h - Server-side HTML rendering for the dashboard
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Private header: the dashboard's markup lives here rather than in a
 * single escaped C string literal (lc-dashboard-html.h, retired in
 * 0.24.0).  Pages are rendered server-side and refreshed as HTMX
 * fragments, so adding a page is a function rather than an edit to a
 * 291-line string.
 *
 * Every helper here returns a newly-allocated UTF-8 HTML string and
 * escapes any value that came from outside the process.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/**
 * lc_dash_escape:
 * @text: (nullable): untrusted text
 *
 * HTML-escapes @text for interpolation into element content or a
 * double-quoted attribute.
 *
 * Room IDs, sender IDs, skill names, model names and job output all
 * reach the dashboard from outside, so nothing is interpolated raw.
 *
 * Returns: (transfer full): escaped text; "" when @text is %NULL
 */
gchar *
lc_dash_escape(const gchar *text);

/**
 * lc_dash_page:
 * @active: the nav item to mark current (e.g. "overview")
 * @title: page heading
 * @body_html: (transfer none): the page's inner HTML
 * @api_port: the configured API server port, passed to the visualizer
 *   so its SSE stream reaches the right service.  The visualizer is
 *   served by the dashboard but /api/v1/events lives on the API
 *   server, on a different port, so it cannot infer this from its own
 *   origin.  0 omits the parameter.
 *
 * Wraps @body_html in the shared chrome: document, stylesheet, nav, and
 * the HTMX runtime.
 *
 * Returns: (transfer full): a complete HTML document
 */
gchar *
lc_dash_page(const gchar *active,
             const gchar *title,
             const gchar *body_html,
             guint        api_port);

/**
 * lc_dash_table_open:
 * @headers: (array zero-terminated=1): column headings
 *
 * Returns: (transfer full): the opening markup for a data table
 */
gchar *
lc_dash_table_open(const gchar * const *headers);

/**
 * lc_dash_empty_state:
 * @message: what to show when a table has no rows
 *
 * Returns: (transfer full): an empty-state block
 */
gchar *
lc_dash_empty_state(const gchar *message);

G_END_DECLS
