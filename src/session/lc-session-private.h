/*
 * lc-session-private.h - Library-internal LcSession API.
 *
 * Not installed and not part of the GIR.  Holds the test seams for the
 * asynchronous MCP grant (VENTURE #413): a test stalls the worker that
 * reads and writes the grant and watches the main loop keep running, and
 * a turn wait for the grant.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_SESSION_PRIVATE_H
#define LC_SESSION_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * LcSessionMcpHook:
 * @user_data: as given to lc_session_test_set_mcp_hook()
 *
 * Called on the worker of every MCP grant round, before it reads a file.
 */
typedef void (*LcSessionMcpHook)(gpointer user_data);

/*
 * lc_session_test_set_mcp_hook:
 * @hook: (nullable): the hook, or %NULL to remove it
 * @user_data: data for @hook
 *
 * Process-wide.  Set it before starting the round it should see.
 */
void lc_session_test_set_mcp_hook(LcSessionMcpHook hook, gpointer user_data);

/*
 * lc_session_test_is_mcp_pending:
 * @self: an #LcSession
 *
 * Whether an MCP grant round is in flight, or a turn waits for one.
 * Main thread only.
 *
 * Returns: %TRUE until the client has the grant the session asked for
 *   and any turn that waited for it has started
 */
gboolean lc_session_test_is_mcp_pending(LcSession *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_SESSION_PRIVATE_H */
