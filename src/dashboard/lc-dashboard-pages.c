/*
 * lc-dashboard-pages.c - Server-rendered dashboard pages
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Routing runs on htmx-glib's HtmxRouter, dispatched from inside the
 * dashboard's existing SoupServer handler.  The router owns pattern
 * matching (including `:param` segments) and the request/response
 * types; the dashboard keeps ownership of the listening socket, because
 * that is where the visualizer's realpath containment check and the
 * bind-address config already live.
 *
 * Pages are rendered whole, server-side.  Before 0.24.0 the entire UI
 * was one 291-line escaped C string literal, which is why it had three
 * tabs and no room to grow.
 */

#include "libreclaw.h"
#include "lc-dashboard-render.h"
#include "lc-dashboard-pages.h"

#include <htmx-glib.h>

#include <string.h>

/* ------------------------------------------------------------------ */
/* Shared context                                                      */
/* ------------------------------------------------------------------ */

struct _LcDashPages {
    HtmxRouter *router;

    /* All borrowed — LcApp owns them and outlives the dashboard. */
    LcDatabase       *database;
    LcSessionManager *session_manager;
    LcSkillManager   *skill_manager;
    LcSubagent       *subagent;
    LcMessageTracker *message_tracker;
    LcConfig         *config;
    gint64            start_time;
    guint             api_port;   /* for the visualizer's SSE stream */
    gchar            *csrf_token; /* in every form (#762) */
};

/* ------------------------------------------------------------------ */
/* Formatting helpers                                                  */
/* ------------------------------------------------------------------ */

static gchar *
fmt_time(gint64 epoch_secs)
{
    g_autoptr(GDateTime) dt = NULL;

    if (epoch_secs <= 0)
        return g_strdup("—");

    dt = g_date_time_new_from_unix_local(epoch_secs);
    if (dt == NULL)
        return g_strdup("—");

    return g_date_time_format(dt, "%Y-%m-%d %H:%M:%S");
}

static gchar *
fmt_uptime(gint64 seconds)
{
    if (seconds < 60)
        return g_strdup_printf("%" G_GINT64_FORMAT "s", seconds);
    if (seconds < 3600)
        return g_strdup_printf("%" G_GINT64_FORMAT "m", seconds / 60);
    if (seconds < 86400)
        return g_strdup_printf("%" G_GINT64_FORMAT "h %" G_GINT64_FORMAT "m",
                               seconds / 3600, (seconds % 3600) / 60);
    return g_strdup_printf("%" G_GINT64_FORMAT "d %" G_GINT64_FORMAT "h",
                           seconds / 86400, (seconds % 86400) / 3600);
}

/* Cost is stored as integer micro-dollars; render it as dollars. */
static gchar *
fmt_usd(gint64 micros)
{
    return g_strdup_printf("$%.4f", (gdouble)micros / 1e6);
}

static HtmxResponse *
html_response(gchar *html_owned)
{
    HtmxResponse *resp;

    resp = htmx_response_new_with_content(html_owned);
    htmx_response_set_content_type(resp, "text/html; charset=utf-8");
    htmx_response_set_status(resp, 200);
    g_free(html_owned);

    return resp;
}

/* ------------------------------------------------------------------ */
/* Overview                                                            */
/* ------------------------------------------------------------------ */

static HtmxResponse *
page_overview(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages      *self = user_data;
    GString          *body;
    g_autofree gchar *page = NULL;
    g_autofree gchar *uptime = NULL;
    guint             sessions = 0;
    guint             inflight = 0;
    guint             skills = 0;
    gint64            total_cost = 0;
    gint64            total_in = 0;
    gint64            total_out = 0;

    (void)request;
    (void)params;

    if (self->session_manager != NULL)
        sessions = lc_session_manager_get_count(self->session_manager);
    if (self->message_tracker != NULL)
        inflight = lc_message_tracker_get_count(self->message_tracker);
    if (self->skill_manager != NULL)
        skills = lc_skill_manager_get_skill_count(self->skill_manager);

    if (self->database != NULL && lc_database_is_open(self->database)) {
        g_autoptr(GPtrArray) rows = NULL;

        rows = lc_database_query_token_usage(self->database, NULL, NULL,
                                             0, 0, NULL);
        if (rows != NULL) {
            guint i;
            for (i = 0; i < rows->len; i++) {
                LcDbTokenUsage *r = g_ptr_array_index(rows, i);
                total_cost += r->cost_usd_micros;
                total_in   += r->input_tokens;
                total_out  += r->output_tokens;
            }
        }
    }

    uptime = fmt_uptime((g_get_real_time() / G_USEC_PER_SEC)
                        - self->start_time);

    body = g_string_new("<div class=\"cards\">");
    g_string_append_printf(body,
        "<div class=\"card\"><div class=\"label\">Uptime</div>"
        "<div class=\"value\">%s</div></div>", uptime);
    g_string_append_printf(body,
        "<div class=\"card\"><div class=\"label\">Sessions</div>"
        "<div class=\"value\">%u</div></div>", sessions);
    g_string_append_printf(body,
        "<div class=\"card\"><div class=\"label\">In flight</div>"
        "<div class=\"value\">%u</div></div>", inflight);
    g_string_append_printf(body,
        "<div class=\"card\"><div class=\"label\">Skills</div>"
        "<div class=\"value\">%u</div></div>", skills);
    {
        g_autofree gchar *cost = fmt_usd(total_cost);
        g_string_append_printf(body,
            "<div class=\"card\"><div class=\"label\">Total cost</div>"
            "<div class=\"value\">%s</div></div>", cost);
    }
    g_string_append_printf(body,
        "<div class=\"card\"><div class=\"label\">Tokens in/out</div>"
        "<div class=\"value\">%" G_GINT64_FORMAT " / %" G_GINT64_FORMAT
        "</div></div>", total_in, total_out);
    g_string_append(body, "</div>");

    page = lc_dash_page("overview", "Overview", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Sessions                                                            */
/* ------------------------------------------------------------------ */

static HtmxResponse *
page_sessions(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages          *self = user_data;
    GString              *body;
    g_autofree gchar     *page = NULL;
    g_autoptr(GPtrArray)  rows = NULL;

    (void)request;
    (void)params;

    body = g_string_new("<div class=\"panel\">"
                        "<div class=\"panel-head\">Persisted sessions</div>");

    if (self->database != NULL && lc_database_is_open(self->database))
        rows = lc_database_load_sessions(self->database, NULL);

    if (rows == NULL || rows->len == 0) {
        g_autofree gchar *empty = lc_dash_empty_state("No sessions yet.");
        g_string_append(body, empty);
    } else {
        static const gchar * const hdr[] = {
            "Session key", "Channel", "Room", "Sender", "Created", NULL
        };
        g_autofree gchar *open = lc_dash_table_open(hdr);
        guint             i;

        g_string_append(body, open);

        for (i = 0; i < rows->len; i++) {
            LcDbSession      *r = g_ptr_array_index(rows, i);
            g_autofree gchar *key = lc_dash_escape(r->session_key);
            g_autofree gchar *ch = lc_dash_escape(r->channel);
            g_autofree gchar *room = lc_dash_escape(r->room);
            g_autofree gchar *sender = lc_dash_escape(r->sender);
            g_autofree gchar *when = fmt_time(r->created_at);

            g_string_append_printf(body,
                "<tr><td><code>%s</code></td><td>%s</td><td>%s</td>"
                "<td>%s</td><td class=\"muted\">%s</td></tr>",
                key, ch, room, sender, when);
        }

        g_string_append(body, "</tbody></table></div>");
    }

    g_string_append(body, "</div>");

    page = lc_dash_page("sessions", "Sessions", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Skills                                                              */
/* ------------------------------------------------------------------ */

static HtmxResponse *
page_skills(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages           *self = user_data;
    GString               *body;
    g_autofree gchar      *page = NULL;
    g_autoptr(GHashTable)  counts = NULL;
    GPtrArray             *skills = NULL;

    (void)request;
    (void)params;

    /* Per-skill activation counts, so the page shows what actually
     * fires rather than only what exists on disk. */
    if (self->database != NULL && lc_database_is_open(self->database)) {
        g_autoptr(GPtrArray) runs = NULL;

        runs = lc_database_query_skill_runs(self->database, NULL, NULL,
                                            0, 0, NULL);
        if (runs != NULL) {
            guint i;

            counts = g_hash_table_new_full(g_str_hash, g_str_equal,
                                           g_free, NULL);
            for (i = 0; i < runs->len; i++) {
                LcDbSkillRun *r = g_ptr_array_index(runs, i);
                gpointer      prev;

                if (r->skill_name == NULL)
                    continue;

                prev = g_hash_table_lookup(counts, r->skill_name);
                g_hash_table_replace(counts, g_strdup(r->skill_name),
                    GSIZE_TO_POINTER(GPOINTER_TO_SIZE(prev) + 1));
            }
        }
    }

    body = g_string_new("<div class=\"panel\">"
                        "<div class=\"panel-head\">Loaded skills</div>");

    if (self->skill_manager != NULL)
        skills = lc_skill_manager_get_skills(self->skill_manager);

    if (skills == NULL || skills->len == 0) {
        g_autofree gchar *empty = lc_dash_empty_state(
            "No skills loaded. Create one with "
            "\"libreclaw skill new\".");
        g_string_append(body, empty);
    } else {
        static const gchar * const hdr[] = {
            "Name", "Payload", "Runs", "Triggers", "Description", NULL
        };
        g_autofree gchar *open = lc_dash_table_open(hdr);
        guint             i;

        g_string_append(body, open);

        for (i = 0; i < skills->len; i++) {
            const LcSkill    *skill = g_ptr_array_index(skills, i);
            g_autofree gchar *name = NULL;
            g_autofree gchar *desc = NULL;
            g_autofree gchar *trig = NULL;
            g_autofree gchar *joined = NULL;
            GStrv             triggers;
            const gchar      *kind = "none";
            const gchar      *pill = "muted";
            gsize             runs = 0;

            switch (lc_skill_get_payload_kind(skill)) {
            case LC_SKILL_PAYLOAD_SHELL:
                kind = "shell";     pill = "warn"; break;
            case LC_SKILL_PAYLOAD_AI_PROMPT:
                kind = "ai_prompt"; pill = "warn"; break;
            case LC_SKILL_PAYLOAD_NONE:
                break;
            }

            name = lc_dash_escape(lc_skill_get_name(skill));
            desc = lc_dash_escape(lc_skill_get_description(skill));

            triggers = lc_skill_get_triggers(skill);
            joined   = (triggers != NULL) ? g_strjoinv(", ", triggers)
                                          : g_strdup("");
            trig     = lc_dash_escape(joined);

            if (counts != NULL) {
                runs = GPOINTER_TO_SIZE(
                    g_hash_table_lookup(counts, lc_skill_get_name(skill)));
            }

            g_string_append_printf(body,
                "<tr><td><code>%s</code></td>"
                "<td><span class=\"pill %s\">%s</span></td>"
                "<td class=\"right\">%" G_GSIZE_FORMAT "</td>"
                "<td class=\"muted\">%s</td><td>%s</td></tr>",
                name,
                g_strcmp0(kind, "none") == 0 ? "muted" : pill,
                kind, runs, trig, desc);
        }

        g_string_append(body, "</tbody></table></div>");
    }

    g_string_append(body, "</div>");

    /* Recent activations, newest first. */
    if (self->database != NULL && lc_database_is_open(self->database)) {
        g_autoptr(GPtrArray) runs = NULL;

        runs = lc_database_query_skill_runs(self->database, NULL, NULL,
                                            0, 50, NULL);

        g_string_append(body,
            "<div class=\"panel\"><div class=\"panel-head\">"
            "Recent activations</div>");

        if (runs == NULL || runs->len == 0) {
            g_autofree gchar *empty =
                lc_dash_empty_state("No skill has fired yet.");
            g_string_append(body, empty);
        } else {
            static const gchar * const hdr[] = {
                "When", "Skill", "Trigger", "Channel", "Room", NULL
            };
            g_autofree gchar *open = lc_dash_table_open(hdr);
            guint             i;

            g_string_append(body, open);

            for (i = 0; i < runs->len; i++) {
                LcDbSkillRun     *r = g_ptr_array_index(runs, i);
                g_autofree gchar *when = fmt_time(r->recorded_at);
                g_autofree gchar *sn = lc_dash_escape(r->skill_name);
                g_autofree gchar *tg = lc_dash_escape(r->trigger_matched);
                g_autofree gchar *ch = lc_dash_escape(r->channel);
                g_autofree gchar *rm = lc_dash_escape(r->room);

                g_string_append_printf(body,
                    "<tr><td class=\"muted\">%s</td><td><code>%s</code></td>"
                    "<td>%s</td><td>%s</td><td>%s</td></tr>",
                    when, sn, tg, ch, rm);
            }

            g_string_append(body, "</tbody></table></div>");
        }

        g_string_append(body, "</div>");
    }

    page = lc_dash_page("skills", "Skills", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Costs                                                               */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* /inbox actions (Since 0.25.8)                                       */
/* ------------------------------------------------------------------ */

/*
 * Plain HTML forms with POST/redirect/GET, not htmx attributes: the
 * dashboard serves no JavaScript, so hx-post would silently do nothing.
 * A form submit works with no client runtime at all, and the redirect
 * stops a refresh from replaying the action.
 *
 * NOTE: the dashboard has no login.  Each form carries the CSRF token
 * (lc_dash_pages_set_csrf_token()), and lc-dashboard.c refuses a POST
 * without it, cross-origin, or under a foreign Host before it reaches
 * these (#762) -- which stops a web page, not a local process that can
 * read /api/csrf.  Bind it accordingly.
 */

static HtmxResponse *
inbox_redirect(void)
{
    HtmxResponse *resp = htmx_response_new();

    /* 303, not 302: forces the follow-up to be a GET, so a refresh
     * cannot resubmit the POST. */
    htmx_response_set_status(resp, 303);
    htmx_response_add_header(resp, "Location", "/inbox");
    return resp;
}

static HtmxResponse *
inbox_action_error(const gchar *what, const GError *error)
{
    g_autofree gchar *safe = lc_dash_escape(
        error != NULL ? error->message : "unknown error");
    g_autofree gchar *body = NULL;
    g_autofree gchar *page = NULL;

    body = g_strdup_printf(
        "<div class=\"panel\"><div class=\"panel-head\">%s failed</div>"
        "<div class=\"empty\">%s<br><br>"
        "<a href=\"/inbox\">Back to inbox</a></div></div>",
        what, safe);
    page = lc_dash_page("inbox", "Inbox", body, 0);

    {
        HtmxResponse *resp = htmx_response_new_with_content(page);

        htmx_response_set_content_type(resp, "text/html; charset=utf-8");
        htmx_response_set_status(resp, 400);
        return resp;
    }
}

/* Parse the id out of the form. Returns 0 when absent or malformed. */
static gint64
inbox_form_id(HtmxRequest *request)
{
    const gchar *raw = htmx_request_get_form_value(request, "id");
    gchar       *end = NULL;
    gint64       id;

    if (raw == NULL || raw[0] == '\0')
        return 0;

    id = g_ascii_strtoll(raw, &end, 10);
    /* The whole field must be the number, so "3x" is rejected rather
     * than acted on as 3. */
    if (end == NULL || *end != '\0' || id <= 0)
        return 0;

    return id;
}

static HtmxResponse *
action_inbox_state(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
    LcDashPages       *self = user_data;
    g_autoptr(GError)  error = NULL;
    const gchar       *state;
    gint64             id;

    (void)params;

    if (self->database == NULL || !lc_database_is_open(self->database))
        return inbox_action_error("Update", NULL);

    id    = inbox_form_id(request);
    state = htmx_request_get_form_value(request, "state");

    if (id == 0)
        return inbox_action_error("Update", NULL);

    /* Validated against the shared vocabulary, so the page cannot write
     * a state the API would reject. */
    if (!lc_inbox_state_is_valid(state))
        return inbox_action_error("Update", NULL);

    if (!lc_database_update_inbox_item(self->database, id, state, NULL, 0,
                                       &error))
        return inbox_action_error("Update", error);

    return inbox_redirect();
}

static HtmxResponse *
action_inbox_answer(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    LcDashPages       *self = user_data;
    g_autoptr(GError)  error = NULL;
    const gchar       *answer;
    const gchar       *state;
    gint64             id;

    (void)params;

    if (self->database == NULL || !lc_database_is_open(self->database))
        return inbox_action_error("Answer", NULL);

    id     = inbox_form_id(request);
    answer = htmx_request_get_form_value(request, "answer");

    if (id == 0 || answer == NULL || answer[0] == '\0')
        return inbox_action_error("Answer", NULL);

    /*
     * Answering also marks the item done. Recording an answer at the
     * database layer deliberately does NOT advance the state -- but from
     * a human clicking "Answer", replying and leaving it in the queue is
     * not what anyone means.
     */
    state = lc_inbox_state_is_valid(
        htmx_request_get_form_value(request, "state"))
        ? htmx_request_get_form_value(request, "state")
        : LC_INBOX_STATE_DONE;

    if (!lc_database_update_inbox_item(self->database, id, state, answer,
                                       0, &error))
        return inbox_action_error("Answer", error);

    return inbox_redirect();
}

static HtmxResponse *
action_inbox_delete(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
    LcDashPages       *self = user_data;
    g_autoptr(GError)  error = NULL;
    gint64             id;

    (void)params;

    if (self->database == NULL || !lc_database_is_open(self->database))
        return inbox_action_error("Delete", NULL);

    id = inbox_form_id(request);
    if (id == 0)
        return inbox_action_error("Delete", NULL);

    if (!lc_database_delete_inbox_item(self->database, id, &error))
        return inbox_action_error("Delete", error);

    return inbox_redirect();
}

/* ------------------------------------------------------------------ */
/* /inbox (Since 0.25.0)                                               */
/* ------------------------------------------------------------------ */

/* Colour by urgency, so a page full of items still reads at a glance. */
static const gchar *
inbox_state_pill(const gchar *state)
{
    if (g_strcmp0(state, LC_INBOX_STATE_NEW) == 0)       return "warn";
    if (g_strcmp0(state, LC_INBOX_STATE_ACK) == 0)       return "ok";
    if (g_strcmp0(state, LC_INBOX_STATE_DISMISSED) == 0) return "muted";
    return "muted";   /* done */
}

static const gchar *
inbox_priority_pill(const gchar *priority)
{
    if (g_strcmp0(priority, LC_INBOX_PRIORITY_URGENT) == 0) return "err";
    if (g_strcmp0(priority, LC_INBOX_PRIORITY_HIGH) == 0)   return "warn";
    if (g_strcmp0(priority, LC_INBOX_PRIORITY_LOW) == 0)    return "muted";
    return "muted";   /* normal */
}

/*
 * One row per item, each carrying its own controls.
 *
 * Forms rather than links: a GET link that mutates state gets fired by
 * anything that prefetches, and browsers do prefetch. Every action here
 * is a POST.
 */
static void
inbox_append_table(GString *body, GPtrArray *items, gboolean actionable,
                   const gchar *csrf_token)
{
    static const gchar * const hdr[] = {
        "#", "When", "Kind", "Pri", "State", "Title", "From", "Actions",
        NULL
    };
    static const gchar * const hdr_plain[] = {
        "#", "When", "Kind", "Pri", "State", "Title", "From", NULL
    };
    g_autofree gchar *open = lc_dash_table_open(actionable ? hdr
                                                           : hdr_plain);
    guint             i;
    g_autofree gchar *csrf = NULL;

    /* Every form carries the dashboard's CSRF token (#762). */
    csrf = g_strdup_printf("<input type=\"hidden\" name=\"csrf_token\" "
                           "value=\"%s\">",
                           csrf_token != NULL ? csrf_token : "");
    g_string_append(body, open);

    for (i = 0; i < items->len; i++) {
        const LcDbInboxItem *it = g_ptr_array_index(items, i);
        g_autofree gchar    *when  = fmt_time(it->created_at);
        g_autofree gchar    *title = lc_dash_escape(it->title);
        g_autofree gchar    *kind  = lc_dash_escape(it->kind);
        g_autofree gchar    *state = lc_dash_escape(it->state);
        g_autofree gchar    *prio  = lc_dash_escape(it->priority);
        g_autofree gchar    *from  = NULL;
        g_autofree gchar    *bodytext = NULL;
        g_autofree gchar    *answer = NULL;

        from = lc_dash_escape(
            (it->session_key != NULL && it->session_key[0] != '\0')
                ? it->session_key
                : (it->agent != NULL ? it->agent : ""));

        g_string_append_printf(body,
            "<tr><td class=\"right muted\">%" G_GINT64_FORMAT "</td>"
            "<td class=\"muted\">%s</td>"
            "<td><span class=\"pill muted\">%s</span></td>"
            "<td><span class=\"pill %s\">%s</span></td>"
            "<td><span class=\"pill %s\">%s</span></td>"
            "<td>%s</td>"
            "<td class=\"muted\"><code>%s</code></td>",
            it->id, when, kind,
            inbox_priority_pill(it->priority), prio,
            inbox_state_pill(it->state), state,
            title, from);

        if (actionable) {
            g_string_append(body, "<td class=\"actions\">");

            /* Only offer transitions that change something: an "Ack"
             * button on an already-acked item is noise. */
            if (g_strcmp0(it->state, LC_INBOX_STATE_NEW) == 0) {
                g_string_append_printf(body,
                    "<form method=\"post\" action=\"/inbox/state\">%s"
                    "<input type=\"hidden\" name=\"id\" value=\"%"
                    G_GINT64_FORMAT "\">"
                    "<input type=\"hidden\" name=\"state\" value=\"%s\">"
                    "<button type=\"submit\">Ack</button></form>",
                    csrf, it->id, LC_INBOX_STATE_ACK);
            }
            if (g_strcmp0(it->state, LC_INBOX_STATE_DONE) != 0) {
                g_string_append_printf(body,
                    "<form method=\"post\" action=\"/inbox/state\">%s"
                    "<input type=\"hidden\" name=\"id\" value=\"%"
                    G_GINT64_FORMAT "\">"
                    "<input type=\"hidden\" name=\"state\" value=\"%s\">"
                    "<button type=\"submit\">Done</button></form>",
                    csrf, it->id, LC_INBOX_STATE_DONE);
            }
            if (g_strcmp0(it->state, LC_INBOX_STATE_DISMISSED) != 0) {
                g_string_append_printf(body,
                    "<form method=\"post\" action=\"/inbox/state\">%s"
                    "<input type=\"hidden\" name=\"id\" value=\"%"
                    G_GINT64_FORMAT "\">"
                    "<input type=\"hidden\" name=\"state\" value=\"%s\">"
                    "<button type=\"submit\">Dismiss</button></form>",
                    csrf, it->id, LC_INBOX_STATE_DISMISSED);
            }

            /* Delete is destructive and irreversible, so it is styled
             * apart and confirms. Dismiss is the everyday "clear it". */
            g_string_append_printf(body,
                "<form method=\"post\" action=\"/inbox/delete\" "
                "onsubmit=\"return confirm('Delete item %"
                G_GINT64_FORMAT " permanently?')\">%s"
                "<input type=\"hidden\" name=\"id\" value=\"%"
                G_GINT64_FORMAT "\">"
                "<button type=\"submit\" class=\"danger\">Delete</button>"
                "</form>",
                it->id, csrf, it->id);

            g_string_append(body, "</td>");
        }

        g_string_append(body, "</tr>");

        /*
         * Body, answer and the reply box go in a second full-width row.
         * Cramming them into a cell makes the table unreadable, and the
         * operator cannot answer a question without seeing it.
         */
        if (actionable) {
            gboolean has_body = (it->body != NULL && it->body[0] != '\0');
            gboolean answered = (it->answer != NULL && it->answer[0] != '\0');
            gboolean wants_answer =
                (g_strcmp0(it->kind, LC_INBOX_KIND_QUESTION) == 0 ||
                 g_strcmp0(it->kind, LC_INBOX_KIND_DECISION_NEEDED) == 0);

            if (has_body || answered || wants_answer) {
                g_string_append(body,
                    "<tr class=\"detail\"><td colspan=\"8\">");

                if (has_body) {
                    bodytext = lc_dash_escape(it->body);
                    g_string_append_printf(body, "<pre>%s</pre>", bodytext);
                }
                if (answered) {
                    answer = lc_dash_escape(it->answer);
                    g_string_append_printf(body,
                        "<div class=\"muted\">Answer: %s</div>", answer);
                }
                if (wants_answer && !answered) {
                    g_string_append_printf(body,
                        "<form method=\"post\" action=\"/inbox/answer\" "
                        "class=\"answer\">%s"
                        "<input type=\"hidden\" name=\"id\" value=\"%"
                        G_GINT64_FORMAT "\">"
                        "<input type=\"text\" name=\"answer\" "
                        "placeholder=\"Answer this and mark it done\" "
                        "required>"
                        "<button type=\"submit\">Answer</button>"
                        "</form>",
                        csrf, it->id);
                }

                g_string_append(body, "</td></tr>");
            }
        }
    }

    g_string_append(body, "</tbody></table></div>");
}

static HtmxResponse *
page_inbox(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages      *self = user_data;
    GString          *body;
    g_autofree gchar *page = NULL;

    (void)request;
    (void)params;

    body = g_string_new(NULL);

    if (self->database == NULL || !lc_database_is_open(self->database)) {
        g_autofree gchar *empty = lc_dash_empty_state(
            "No database configured, so the inbox has nowhere to live.");
        g_string_append(body,
            "<div class=\"panel\"><div class=\"panel-head\">Inbox</div>");
        g_string_append(body, empty);
        g_string_append(body, "</div>");
    } else {
        g_autoptr(GPtrArray) open_items = NULL;
        g_autoptr(GPtrArray) recent     = NULL;

        /*
         * Two panels rather than one list: an operator opens this page to
         * find what still needs them, and a single mixed list buries that
         * under everything already handled.
         */
        open_items = lc_database_query_inbox_items(self->database,
                                                   LC_INBOX_STATE_NEW,
                                                   NULL, NULL, 0, 100, NULL);

        g_string_append(body,
            "<div class=\"panel\"><div class=\"panel-head\">"
            "Needs attention</div>");
        if (open_items == NULL || open_items->len == 0) {
            g_autofree gchar *empty =
                lc_dash_empty_state("Nothing new. Inbox zero.");
            g_string_append(body, empty);
        } else {
            inbox_append_table(body, open_items, TRUE, self->csrf_token);
        }
        g_string_append(body, "</div>");

        recent = lc_database_query_inbox_items(self->database, NULL, NULL,
                                               NULL, 0, 100, NULL);

        g_string_append(body,
            "<div class=\"panel\"><div class=\"panel-head\">"
            "All items</div>");
        if (recent == NULL || recent->len == 0) {
            g_autofree gchar *empty = lc_dash_empty_state(
                "No items yet. Agents file these with the inbox_create "
                "MCP tool or POST /api/v1/inbox.");
            g_string_append(body, empty);
        } else {
            inbox_append_table(body, recent, TRUE, self->csrf_token);
        }
        g_string_append(body, "</div>");

        /* Questions with answers recorded: the async ask-a-human loop,
         * shown so it is obvious it happened. */
        {
            g_autoptr(GPtrArray) questions = NULL;

            questions = lc_database_query_inbox_items(
                self->database, NULL, LC_INBOX_KIND_QUESTION, NULL, 0, 50,
                NULL);

            if (questions != NULL && questions->len > 0) {
                guint i;
                gboolean any = FALSE;

                g_string_append(body,
                    "<div class=\"panel\"><div class=\"panel-head\">"
                    "Answered questions</div>");

                for (i = 0; i < questions->len; i++) {
                    const LcDbInboxItem *it = g_ptr_array_index(questions, i);
                    g_autofree gchar *q = NULL;
                    g_autofree gchar *a = NULL;

                    if (it->answer == NULL || it->answer[0] == '\0')
                        continue;

                    any = TRUE;
                    q = lc_dash_escape(it->title);
                    a = lc_dash_escape(it->answer);
                    g_string_append_printf(body,
                        "<div class=\"row\"><div><strong>%s</strong></div>"
                        "<div class=\"muted\">%s</div></div>", q, a);
                }

                if (!any) {
                    g_autofree gchar *empty = lc_dash_empty_state(
                        "No questions answered yet.");
                    g_string_append(body, empty);
                }
                g_string_append(body, "</div>");
            }
        }
    }

    page = lc_dash_page("inbox", "Inbox", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

static HtmxResponse *
page_costs(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages          *self = user_data;
    GString              *body;
    g_autofree gchar     *page = NULL;
    g_autoptr(GPtrArray)  rows = NULL;
    g_autoptr(GHashTable) by_model = NULL;
    gint64                total_cost = 0;

    (void)request;
    (void)params;

    body = g_string_new(NULL);

    if (self->database == NULL || !lc_database_is_open(self->database)) {
        g_autofree gchar *empty =
            lc_dash_empty_state("No database configured.");
        g_string_append_printf(body, "<div class=\"panel\">%s</div>", empty);
        page = lc_dash_page("costs", "Costs", body->str, self->api_port);
        g_string_free(body, TRUE);
        return html_response(g_steal_pointer(&page));
    }

    rows = lc_database_query_token_usage(self->database, NULL, NULL,
                                         0, 0, NULL);

    if (rows == NULL || rows->len == 0) {
        g_autofree gchar *empty = lc_dash_empty_state(
            "No usage recorded yet.");
        g_string_append_printf(body, "<div class=\"panel\">%s</div>", empty);
    } else {
        static const gchar * const hdr[] = {
            "Model", "Turns", "Input", "Output", "Cost", NULL
        };
        g_autofree gchar *open = NULL;
        GHashTableIter    iter;
        gpointer          k, v;
        guint             i;

        by_model = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, g_free);

        for (i = 0; i < rows->len; i++) {
            LcDbTokenUsage *r = g_ptr_array_index(rows, i);
            const gchar    *key = r->model != NULL ? r->model : "(unknown)";
            gint64         *agg;

            agg = g_hash_table_lookup(by_model, key);
            if (agg == NULL) {
                agg = g_new0(gint64, 4);
                g_hash_table_insert(by_model, g_strdup(key), agg);
            }
            agg[0] += 1;                   /* turns  */
            agg[1] += r->input_tokens;     /* input  */
            agg[2] += r->output_tokens;    /* output */
            agg[3] += r->cost_usd_micros;  /* cost   */

            total_cost += r->cost_usd_micros;
        }

        g_string_append(body,
            "<div class=\"panel\"><div class=\"panel-head\">"
            "Spend by model</div>");

        open = lc_dash_table_open(hdr);
        g_string_append(body, open);

        g_hash_table_iter_init(&iter, by_model);
        while (g_hash_table_iter_next(&iter, &k, &v)) {
            gint64           *agg = v;
            g_autofree gchar *model = lc_dash_escape((const gchar *)k);
            g_autofree gchar *cost = fmt_usd(agg[3]);

            g_string_append_printf(body,
                "<tr><td><code>%s</code></td>"
                "<td class=\"right\">%" G_GINT64_FORMAT "</td>"
                "<td class=\"right\">%" G_GINT64_FORMAT "</td>"
                "<td class=\"right\">%" G_GINT64_FORMAT "</td>"
                "<td class=\"right\">%s</td></tr>",
                model, agg[0], agg[1], agg[2], cost);
        }

        g_string_append(body, "</tbody></table></div></div>");

        {
            g_autofree gchar *total = fmt_usd(total_cost);

            g_string_append(body, "<div class=\"cards\">");
            g_string_append_printf(body,
                "<div class=\"card\"><div class=\"label\">Total</div>"
                "<div class=\"value\">%s</div></div>", total);
            g_string_append_printf(body,
                "<div class=\"card\"><div class=\"label\">Turns</div>"
                "<div class=\"value\">%u</div></div>", rows->len);
            g_string_append(body, "</div>");

            /* A zero total means one of two very different things. */
            if (total_cost == 0) {
                g_string_append(body,
                    "<p class=\"muted\">Every recorded turn used a model "
                    "with no price in the table, so this is "
                    "&ldquo;nothing priced&rdquo; rather than "
                    "&ldquo;nothing spent&rdquo;. Add a "
                    "<code>pricing:</code> section to config.yaml.</p>");
            }
        }
    }

    page = lc_dash_page("costs", "Costs", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Subagent                                                            */
/* ------------------------------------------------------------------ */

static HtmxResponse *
page_subagent(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages          *self = user_data;
    GString              *body;
    g_autofree gchar     *page = NULL;
    g_autoptr(GPtrArray)  jobs = NULL;

    (void)request;
    (void)params;

    body = g_string_new("<div class=\"panel\">"
                        "<div class=\"panel-head\">Background jobs</div>");

    if (self->subagent == NULL || !lc_subagent_is_enabled(self->subagent)) {
        g_autofree gchar *empty = lc_dash_empty_state(
            "Subagent is disabled. Set ai.subagent.enabled: true "
            "in config.yaml.");
        g_string_append(body, empty);
    } else {
        jobs = lc_subagent_list_jobs(self->subagent, NULL);

        if (jobs == NULL || jobs->len == 0) {
            g_autofree gchar *empty = lc_dash_empty_state("No jobs.");
            g_string_append(body, empty);
        } else {
            static const gchar * const hdr[] = {
                "Job", "Status", "Exit", "Started", "Origin", "Command",
                NULL
            };
            g_autofree gchar *open = lc_dash_table_open(hdr);
            guint             i;

            g_string_append(body, open);

            for (i = 0; i < jobs->len; i++) {
                LcSubagentJob    *job = g_ptr_array_index(jobs, i);
                g_autofree gchar *id = NULL;
                g_autofree gchar *cmd = NULL;
                g_autofree gchar *origin = NULL;
                g_autofree gchar *when = NULL;
                const gchar      *status;
                const gchar      *pill;

                status = lc_subagent_status_to_string(
                    lc_subagent_job_get_status(job));

                switch (lc_subagent_job_get_status(job)) {
                case LC_SUBAGENT_STATUS_DONE:    pill = "ok";   break;
                case LC_SUBAGENT_STATUS_RUNNING: pill = "warn"; break;
                default:                         pill = "bad";  break;
                }

                id  = lc_dash_escape(lc_subagent_job_get_id(job));
                cmd = lc_dash_escape(lc_subagent_job_get_command(job));
                when = fmt_time(lc_subagent_job_get_started_at(job));

                {
                    const gchar *ch = lc_subagent_job_get_origin_channel(job);
                    const gchar *rm = lc_subagent_job_get_origin_room(job);
                    g_autofree gchar *raw = NULL;

                    raw = g_strdup_printf("%s%s%s",
                                          ch != NULL ? ch : "—",
                                          rm != NULL ? " / " : "",
                                          rm != NULL ? rm : "");
                    origin = lc_dash_escape(raw);
                }

                g_string_append_printf(body,
                    "<tr><td><code>%s</code></td>"
                    "<td><span class=\"pill %s\">%s</span></td>"
                    "<td class=\"right\">%d</td>"
                    "<td class=\"muted\">%s</td>"
                    "<td>%s</td><td><pre>%s</pre></td></tr>",
                    id, pill, status,
                    lc_subagent_job_get_exit_code(job),
                    when, origin, cmd);
            }

            g_string_append(body, "</tbody></table></div>");
        }
    }

    g_string_append(body, "</div>");

    page = lc_dash_page("subagent", "Subagent", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Cron                                                                */
/* ------------------------------------------------------------------ */

static HtmxResponse *
page_cron(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages      *self = user_data;
    GString          *body;
    g_autofree gchar *page = NULL;
    GPtrArray        *jobs = NULL;

    (void)request;
    (void)params;

    body = g_string_new("<div class=\"panel\">"
                        "<div class=\"panel-head\">Scheduled jobs</div>");

    if (self->config != NULL)
        jobs = lc_config_get_cron_jobs(self->config);

    if (jobs == NULL || jobs->len == 0) {
        g_autofree gchar *empty =
            lc_dash_empty_state("No cron jobs configured.");
        g_string_append(body, empty);
    } else {
        static const gchar * const hdr[] = {
            "Name", "Enabled", "Schedule", "Interval", NULL
        };
        g_autofree gchar *open = lc_dash_table_open(hdr);
        guint             i;

        g_string_append(body, open);

        for (i = 0; i < jobs->len; i++) {
            const LcCronJob  *j = g_ptr_array_index(jobs, i);
            g_autofree gchar *name = lc_dash_escape(lc_cron_job_get_name(j));
            g_autofree gchar *sched =
                lc_dash_escape(lc_cron_job_get_schedule(j));
            gboolean          on = lc_cron_job_get_enabled(j);

            g_string_append_printf(body,
                "<tr><td><code>%s</code></td>"
                "<td><span class=\"pill %s\">%s</span></td>"
                "<td>%s</td>"
                "<td class=\"right\">%us</td></tr>",
                name,
                on ? "ok" : "muted", on ? "yes" : "no",
                sched[0] != '\0' ? sched : "—",
                lc_cron_job_get_interval_seconds(j));
        }

        g_string_append(body, "</tbody></table></div>");
    }

    g_string_append(body, "</div>");

    page = lc_dash_page("cron", "Cron", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Messages                                                            */
/* ------------------------------------------------------------------ */

static HtmxResponse *
page_messages(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages          *self = user_data;
    GString              *body;
    g_autofree gchar     *page = NULL;
    g_autoptr(GPtrArray)  rows = NULL;

    (void)request;
    (void)params;

    body = g_string_new("<div class=\"panel\">"
                        "<div class=\"panel-head\">In-flight messages"
                        "</div>");

    if (self->database != NULL && lc_database_is_open(self->database))
        rows = lc_database_load_messages(self->database, NULL);

    if (rows == NULL || rows->len == 0) {
        g_autofree gchar *empty =
            lc_dash_empty_state("Nothing in flight.");
        g_string_append(body, empty);
    } else {
        static const gchar * const hdr[] = {
            "ID", "Session", "Channel", "Room", "Sender", "Received", NULL
        };
        g_autofree gchar *open = lc_dash_table_open(hdr);
        guint             i;

        g_string_append(body, open);

        for (i = 0; i < rows->len; i++) {
            LcDbMessage      *m = g_ptr_array_index(rows, i);
            g_autofree gchar *id = lc_dash_escape(m->id);
            g_autofree gchar *sk = lc_dash_escape(m->session_key);
            g_autofree gchar *ch = lc_dash_escape(m->channel);
            g_autofree gchar *rm = lc_dash_escape(m->room);
            g_autofree gchar *sn = lc_dash_escape(m->sender);
            g_autofree gchar *when = fmt_time(m->received_at);

            g_string_append_printf(body,
                "<tr><td><code>%s</code></td><td><code>%s</code></td>"
                "<td>%s</td><td>%s</td><td>%s</td>"
                "<td class=\"muted\">%s</td></tr>",
                id, sk, ch, rm, sn, when);
        }

        g_string_append(body, "</tbody></table></div>");
    }

    g_string_append(body, "</div>");

    page = lc_dash_page("messages", "Messages", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Audit                                                               */
/* ------------------------------------------------------------------ */

static HtmxResponse *
page_audit(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
    LcDashPages          *self = user_data;
    GString              *body;
    g_autofree gchar     *page = NULL;
    g_autoptr(GPtrArray)  rows = NULL;

    (void)request;
    (void)params;

    body = g_string_new("<div class=\"panel\">"
                        "<div class=\"panel-head\">Recent activity</div>");

    if (self->database != NULL && lc_database_is_open(self->database))
        rows = lc_database_query_audit(self->database, NULL, NULL, NULL,
                                       0, 100, NULL);

    if (rows == NULL || rows->len == 0) {
        g_autofree gchar *empty =
            lc_dash_empty_state("No audit entries.");
        g_string_append(body, empty);
    } else {
        static const gchar * const hdr[] = {
            "When", "Action", "Channel", "Room", "Sender", "Detail", NULL
        };
        g_autofree gchar *open = lc_dash_table_open(hdr);
        guint             i;

        g_string_append(body, open);

        for (i = 0; i < rows->len; i++) {
            LcDbAuditEntry   *e = g_ptr_array_index(rows, i);
            g_autofree gchar *when = fmt_time(e->timestamp);
            g_autofree gchar *act = lc_dash_escape(e->action);
            g_autofree gchar *ch = lc_dash_escape(e->channel);
            g_autofree gchar *rm = lc_dash_escape(e->room);
            g_autofree gchar *sn = lc_dash_escape(e->sender);
            g_autofree gchar *dt = lc_dash_escape(e->detail);

            g_string_append_printf(body,
                "<tr><td class=\"muted\">%s</td><td><code>%s</code></td>"
                "<td>%s</td><td>%s</td><td>%s</td>"
                "<td><pre>%s</pre></td></tr>",
                when, act, ch, rm, sn, dt);
        }

        g_string_append(body, "</tbody></table></div>");
    }

    g_string_append(body, "</div>");

    page = lc_dash_page("audit", "Audit", body->str, self->api_port);
    g_string_free(body, TRUE);

    return html_response(g_steal_pointer(&page));
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcDashPages *
lc_dash_pages_new(gpointer database,
                  gpointer session_manager,
                  gpointer skill_manager,
                  gpointer subagent,
                  gpointer message_tracker,
                  gpointer config,
                  gint64   start_time)
{
    LcDashPages *self;

    self = g_new0(LcDashPages, 1);
    self->router          = htmx_router_new();
    self->database        = database;
    self->session_manager = session_manager;
    self->skill_manager   = skill_manager;
    self->subagent        = subagent;
    self->message_tracker = message_tracker;
    self->config          = config;
    self->start_time      = start_time;

    /* Read once at construction: the visualizer link needs the API
     * server's port, which differs from ours and is configurable. */
    self->api_port = (config != NULL)
        ? lc_config_get_api_port(config)
        : 0;

    htmx_router_get(self->router, "/",          page_overview, self);
    htmx_router_get(self->router, "/sessions",  page_sessions, self);
    htmx_router_get(self->router, "/skills",    page_skills,   self);
    htmx_router_get(self->router, "/inbox",     page_inbox,    self);
    htmx_router_post(self->router, "/inbox/state",  action_inbox_state,  self);
    htmx_router_post(self->router, "/inbox/answer", action_inbox_answer, self);
    htmx_router_post(self->router, "/inbox/delete", action_inbox_delete, self);
    htmx_router_get(self->router, "/costs",     page_costs,    self);
    htmx_router_get(self->router, "/subagent",  page_subagent, self);
    htmx_router_get(self->router, "/cron",      page_cron,     self);
    htmx_router_get(self->router, "/messages",  page_messages, self);
    htmx_router_get(self->router, "/audit",     page_audit,    self);

    return self;
}

void
lc_dash_pages_free(LcDashPages *self)
{
    if (self == NULL)
        return;

    g_clear_object(&self->router);
    g_free(self->csrf_token);
    g_free(self);
}

void
lc_dash_pages_set_late_subsystems(LcDashPages *self,
                                  gpointer     skill_manager,
                                  gpointer     subagent,
                                  gpointer     message_tracker)
{
    g_return_if_fail(self != NULL);

    self->skill_manager   = skill_manager;
    self->subagent        = subagent;
    self->message_tracker = message_tracker;
}

void
lc_dash_pages_set_csrf_token(LcDashPages *self,
                             const gchar *token)
{
    g_return_if_fail(self != NULL);

    g_free(self->csrf_token);
    self->csrf_token = g_strdup(token);
}

gboolean
lc_dash_pages_dispatch(LcDashPages       *self,
                       SoupServerMessage *msg)
{
    g_autoptr(HtmxRequest)  request = NULL;
    g_autoptr(HtmxResponse) response = NULL;
    GHashTable             *route_params = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(msg != NULL, FALSE);

    request = htmx_request_new_from_message(msg);
    if (request == NULL)
        return FALSE;

    response = htmx_router_match(self->router, request, &route_params);
    g_clear_pointer(&route_params, g_hash_table_unref);

    if (response == NULL)
        return FALSE;

    htmx_response_apply(response, msg);
    return TRUE;
}
