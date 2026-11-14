/*
 * lc-clawtilla-channel.h - Channel that dials out to a clawtilla daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * #LcClawtillaChannel connects this agent to a clawtilla daemon, which
 * orchestrates a fleet of libreclaw agents: it routes messages between
 * them, holds each one's mailbox, and serves them the tools they use to
 * delegate work to each other.
 *
 * It dials OUT rather than listening.  #LcBridgeServer already handles the
 * other direction, and inbound would be the wrong way round here: an agent
 * running inside a container, a VM, or on another host has no reachable
 * port, and giving every agent one means allocating and tracking a port per
 * agent for no benefit.  Dialling out needs nothing but the socket path.
 *
 * The wire format is the existing bridge protocol -- the same envelopes,
 * the same control/chat/mcp planes -- so this is a transport, not a second
 * protocol to keep in step.
 *
 * Configuration:
 *
 *   channels:
 *     clawtilla:
 *       enabled: true
 *       socket: "/run/user/1000/clawtilla/agents.sock"
 *       agent_id: "chief-of-staff"
 *       token_file: "~/.clawtilla/agents/chief-of-staff/token"
 *       reconnect_backoff_seconds: 5
 *
 * Since: 0.26.0
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

#define LC_TYPE_CLAWTILLA_CHANNEL (lc_clawtilla_channel_get_type())

G_DECLARE_FINAL_TYPE(LcClawtillaChannel, lc_clawtilla_channel,
                     LC, CLAWTILLA_CHANNEL, GObject)

/**
 * lc_clawtilla_channel_new:
 * @socket_path: path to the clawtilla daemon's agent socket
 * @agent_id: this agent's id, as clawtilla knows it
 *
 * Creates a channel that will connect to a clawtilla daemon.
 *
 * Nothing is contacted until lc_channel_connect_async() runs.
 *
 * Returns: (transfer full): a new #LcClawtillaChannel
 *
 * Since: 0.26.0
 */
LcClawtillaChannel *
lc_clawtilla_channel_new(const gchar *socket_path,
                         const gchar *agent_id);

/**
 * lc_clawtilla_channel_set_token:
 * @self: an #LcClawtillaChannel
 * @token: (nullable): shared secret presented in the handshake
 *
 * Sets the token proving this agent is the one it says it is.
 *
 * The socket is already restricted by file permissions, so the token is a
 * second line rather than the only one: it stops one agent on the same
 * machine claiming another's identity and reading its mail.
 *
 * Since: 0.26.0
 */
void
lc_clawtilla_channel_set_token(LcClawtillaChannel *self,
                               const gchar        *token);

/**
 * lc_clawtilla_channel_set_agent_name:
 * @self: an #LcClawtillaChannel
 * @agent_name: (nullable): the friendly name from `agent.name`
 *
 * Sets the display name used for outbound messages, so replies show a real
 * name rather than an id.
 *
 * Since: 0.26.0
 */
void
lc_clawtilla_channel_set_agent_name(LcClawtillaChannel *self,
                                    const gchar        *agent_name);

/**
 * lc_clawtilla_channel_set_reconnect_backoff:
 * @self: an #LcClawtillaChannel
 * @seconds: base delay before reconnecting, or 0 to not reconnect
 *
 * Sets the base delay before a dropped connection is retried, doubling on
 * each consecutive failure up to a cap.
 *
 * Reconnection matters more here than for most channels: the daemon is
 * restarted whenever its config changes, and an agent that gave up on the
 * first drop would sit idle until somebody noticed.
 *
 * Since: 0.26.0
 */
void
lc_clawtilla_channel_set_reconnect_backoff(LcClawtillaChannel *self,
                                           guint               seconds);

/**
 * lc_clawtilla_channel_get_agent_id:
 * @self: an #LcClawtillaChannel
 *
 * Returns: (transfer none): the agent id this channel presents
 *
 * Since: 0.26.0
 */
const gchar *
lc_clawtilla_channel_get_agent_id(LcClawtillaChannel *self);

/**
 * lc_clawtilla_channel_send_failover:
 * @self: an #LcClawtillaChannel
 * @payload: the state, from lc_failover_to_json()
 *
 * Tells clawtilla that the agent moved to a fallback backend, or came
 * back to its own, as an `agent.failover` frame.  While the agent is on
 * a fallback the payload is kept and sent again on every reconnect, so
 * a restarted daemon still learns where the agent is.
 *
 * Since: 0.29.0
 */
void
lc_clawtilla_channel_send_failover(LcClawtillaChannel *self,
                                   JsonObject         *payload);

G_END_DECLS
