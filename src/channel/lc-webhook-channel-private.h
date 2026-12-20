/*
 * lc-webhook-channel-private.h - Library-internal webhook API.
 *
 * Not installed and not part of the GIR.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_WEBHOOK_CHANNEL_PRIVATE_H
#define LC_WEBHOOK_CHANNEL_PRIVATE_H

#include <gio/gio.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * LC_WEBHOOK_BODY_ENV_MAX:
 *
 * The largest body put in $LC_WEBHOOK_BODY.  Linux refuses an exec
 * whose single environment string is over MAX_ARG_STRLEN (128 KiB), so a
 * larger body would stop the command starting at all; it is on stdin
 * whatever its size.
 */
#define LC_WEBHOOK_BODY_ENV_MAX (96 * 1024)

/*
 * lc_webhook_shell_prepare:
 * @cmd_template: the endpoint's shell_command
 * @body: the request body
 * @endpoint_name: the endpoint's name
 * @launcher: the launcher the command will be spawned with
 *
 * Makes a shell_command safe to hand to `/bin/sh -c` (VENTURE #761).
 * The body is never put into the command text: it goes on the child's
 * stdin (the caller passes it as the stdin buffer and sets
 * %G_SUBPROCESS_FLAGS_STDIN_PIPE) and, when it is at most
 * %LC_WEBHOOK_BODY_ENV_MAX bytes, into $LC_WEBHOOK_BODY on @launcher.
 * A `{{body}}` in the template becomes a reference to $LC_WEBHOOK_BODY
 * quoted for where it stands (outside quotes, in double quotes, or in
 * single quotes, as in the common `script.sh '{{body}}'`) -- one word
 * the shell expands without parsing it again -- so a body holding
 * `$(...)`, backquotes, quotes or `;` is text, never code.
 * $LC_WEBHOOK_ENDPOINT names the endpoint.
 *
 * Returns: (transfer full): the command for `/bin/sh -c`
 */
gchar *lc_webhook_shell_prepare(const gchar         *cmd_template,
                                const gchar         *body,
                                const gchar         *endpoint_name,
                                GSubprocessLauncher *launcher);

/*
 * lc_webhook_channel_get_bound_port:
 * @self: an #LcWebhookChannel
 *
 * The port the server actually listens on -- the configured one, or
 * the one the kernel chose for a configured 0.
 */
guint lc_webhook_channel_get_bound_port(LcWebhookChannel *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_WEBHOOK_CHANNEL_PRIVATE_H */
