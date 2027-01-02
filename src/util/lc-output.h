/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-output.h - What a program wrote, as text a message can carry.
 *
 * A job writes what it likes: gigabytes, half a character, no UTF-8 at all.
 * These take one end of it, of no more than so many bytes, as valid UTF-8
 * (VENTURE #1178).  Whoever reads the output reads no more than that end.
 *
 * Library-internal: not installed, not in the GIR.
 */

#pragma once

#ifndef __GI_SCANNER__

#include <glib.h>

G_BEGIN_DECLS

/*
 * The most of a cron job's output that is read: the start of it.  A Matrix
 * event holds 64 KiB, in which a text is there twice, as it is and as HTML,
 * so this is one event, or two to three in an encrypted room.
 */
#define LC_JOB_OUTPUT_MAX ((gsize)32 * 1024)

/* The most of a subagent's that is read for its report: the end of it. */
#define LC_JOB_REPORT_MAX ((gsize)6000)

/*
 * lc_output_head:
 * @data: (array length=length): the first @length bytes of an output
 * @max: the most bytes of text
 * @cut: (inout): whether there was more than @data; on return, whether the
 *   text is not all of it
 *
 * Returns: (transfer full): valid UTF-8 of @max bytes at most, whole
 *   characters
 */
G_GNUC_INTERNAL
gchar *lc_output_head(const gchar *data, gsize length, gsize max,
                      gboolean *cut);

/*
 * lc_output_tail:
 * @data: (array length=length): the last @length bytes of an output
 * @max: the most bytes of text
 * @before: (inout): how many bytes of the output came before @data; on
 *   return, before the text
 *
 * Returns: (transfer full): valid UTF-8 of @max bytes at most, whole
 *   characters
 */
G_GNUC_INTERNAL
gchar *lc_output_tail(const gchar *data, gsize length, gsize max,
                      guint64 *before);

G_END_DECLS

#endif /* __GI_SCANNER__ */
