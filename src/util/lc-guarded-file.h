/*
 * lc-guarded-file.h - Files in a directory the agent can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * An agent run with ai.confine_tools can write its workspace and nothing
 * else, while libreclaw, which reads and writes the same files, can reach
 * the whole account.  A link the agent leaves there would make libreclaw
 * read or write a file of the operator's for it.
 *
 * So the application registers those directories as guarded roots, and
 * every file libreclaw itself opens for the agent goes through here.  For
 * a path below a guarded root nothing is followed: each component is
 * opened from the one above it, with O_NOFOLLOW, only a regular file is
 * accepted, a FIFO never blocks, and what is read has a limit.  The links
 * above and at the root are the operator's and are followed.
 *
 * For any other path these are the plain GLib calls they replace: an
 * unconfined agent whose operator links its persona files on purpose (GNU
 * Stow) sees no difference.
 *
 * Every function may be called from any thread.
 */

#pragma once

#ifndef __GI_SCANNER__

#include <glib.h>
#include <yaml-glib.h>

G_BEGIN_DECLS

/* What a persona file, a credential or a skill may weigh. */
#define LC_GUARDED_TEXT_MAX  ((gsize)4 * 1024 * 1024)
/* What a store libreclaw keeps in one file may weigh. */
#define LC_GUARDED_STORE_MAX ((gsize)256 * 1024 * 1024)

/* Counted: several embedded applications share one process. */
void       lc_guarded_root_add      (const gchar *root);
void       lc_guarded_root_remove   (const gchar *root);
/* Whether @path is a guarded root or below one. */
gboolean   lc_guarded_covers        (const gchar *path);

/* g_file_get_contents(); more than @max_bytes is refused when guarded. */
gboolean   lc_guarded_get_contents  (const gchar  *path,
                                     gsize         max_bytes,
                                     gchar       **contents,
                                     gsize        *length,
                                     GError      **error);
/* g_file_set_contents_full(): a new file renamed over the old one. */
gboolean   lc_guarded_set_contents  (const gchar  *path,
                                     const gchar  *contents,
                                     gssize        length,
                                     gint          mode,
                                     GError      **error);
/* open(); -1 with errno.  O_CLOEXEC is always added. */
gint       lc_guarded_open          (const gchar  *path,
                                     gint          flags,
                                     gint          mode);
/* g_mkdir_with_parents(); -1 with errno. */
gint       lc_guarded_mkdir         (const gchar  *path,
                                     gint          mode);
/* A directory's descriptor, for *at() calls; -1 with errno. */
gint       lc_guarded_dir_fd        (const gchar  *path);
GDir     * lc_guarded_dir_open      (const gchar  *path,
                                     GError      **error);
gboolean   lc_guarded_is_dir        (const gchar  *path);
/* Something is there; guarded, only a regular file counts. */
gboolean   lc_guarded_exists        (const gchar  *path);
gint       lc_guarded_unlink        (const gchar  *path);
gint       lc_guarded_rename        (const gchar  *from,
                                     const gchar  *to);
/* yaml_parser_load_from_file() */
gboolean   lc_guarded_yaml_load     (YamlParser   *parser,
                                     const gchar  *path,
                                     GError      **error);
/* yaml_generator_to_file() */
gboolean   lc_guarded_yaml_save     (YamlGenerator *generator,
                                     const gchar   *path,
                                     GError       **error);
/*
 * For a library that opens by name (SQLite): @path with no link left in
 * it, once the file, or its absence, has been checked.  *@guarded says the
 * opener must refuse links too.  What SQLite opens beside it (-journal, -wal,
 * -shm) is a regular file or is removed.  NULL with errno.
 */
gchar    * lc_guarded_name_for      (const gchar  *path,
                                     gboolean     *guarded);

G_END_DECLS

#endif
