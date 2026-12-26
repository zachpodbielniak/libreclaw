/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-image-file.c - Which files are shown to a model as pictures
 *
 * One picture a provider cannot take fails the request, and every later
 * one of that conversation, so what is let through is what matters here
 * (VENTURE #1047).
 */

#include <libreclaw.h>
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#include "util/lc-image-file.h"

#define B(...) (const guint8[]){ __VA_ARGS__ }, sizeof((const guint8[]){ __VA_ARGS__ })
#define PNG(w1, w2, h1, h2) \
	0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, \
	'I', 'H', 'D', 'R', 0, 0, w1, w2, 0, 0, h1, h2, 8, 6, 0, 0, 0
#define WEBP(kind) 'R', 'I', 'F', 'F', 40, 0, 0, 0, 'W', 'E', 'B', 'P', \
	'V', 'P', '8', kind, 20, 0, 0, 0

typedef struct {
	const gchar  *name;
	const guint8 *data;
	gsize         length;
	const gchar  *mime;      /* NULL: no picture */
	guint         width;
	guint         height;
} Sniff;

static void
test_sniff(void)
{
	const Sniff rows[] = {
		{ "png", B(PNG(1, 2, 0, 3)), "image/png", 258, 3 },
		{ "gif", B('G', 'I', 'F', '8', '9', 'a', 2, 1, 3, 0, 0, 0),
		  "image/gif", 258, 3 },
		/* An APP0 segment, padding and then the frame header */
		{ "jpeg", B(0xff, 0xd8, 0xff, 0xe0, 0, 4, 1, 1, 0xff, 0xff, 0xc2,
		  0, 11, 8, 0, 3, 1, 2, 1, 1, 0x11, 0), "image/jpeg", 258, 3 },
		{ "webp-lossy", B(WEBP(' '), 0, 0, 0, 0x9d, 1, 0x2a, 2, 1, 3, 0),
		  "image/webp", 258, 3 },
		/* width - 1 in 14 bits, then height - 1 in 14 */
		{ "webp-lossless", B(WEBP('L'), 0x2f, 1, 0x81, 0, 0, 0, 0, 0, 0,
		  0), "image/webp", 258, 3 },
		{ "webp-extended", B(WEBP('X'), 0, 0, 0, 0, 1, 1, 0, 2, 0, 0),
		  "image/webp", 258, 3 },
		{ "nothing", (const guint8 *)"", 0, NULL, 0, 0 },
		{ "text", (const guint8 *)"not a picture at all", 20, NULL, 0, 0 },
		{ "png-cut", B(0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0,
		  0, 13), NULL, 0, 0 },
		{ "png-empty", B(PNG(0, 0, 0, 3)), NULL, 0, 0 },
		/* A frame header cut off, and a picture before one */
		{ "jpeg-cut", B(0xff, 0xd8, 0xff, 0xe0, 0, 4, 1, 1, 0xff, 0xc0, 0,
		  11, 8, 0, 3, 1), NULL, 0, 0 },
		{ "jpeg-no-header", B(0xff, 0xd8, 0xff, 0xda, 0, 4, 1, 1, 0xff,
		  0xc0, 0, 11, 8, 0, 3, 1, 2), NULL, 0, 0 },
		/* A segment said to be longer than the file */
		{ "jpeg-long", B(0xff, 0xd8, 0xff, 0xe0, 0xff, 0xff, 1, 1, 1, 1, 1,
		  1), NULL, 0, 0 },
		{ "webp-other", B(WEBP('Z'), 0, 0, 0, 0, 1, 1, 0, 2, 0, 0), NULL, 0,
		  0 },
		{ "webp-cut", B(WEBP('X'), 0, 0), NULL, 0, 0 },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		/* A copy of its own length, so a read past it is an ASan error */
		g_autofree guint8 *exact = g_memdup2(rows[i].data, rows[i].length);
		const gchar *mime = NULL;
		guint width = 0;
		guint height = 0;
		gboolean ok = lc_image_file_sniff(exact, rows[i].length, &mime,
		                                  &width, &height);

		g_test_message("%s", rows[i].name);
		g_assert_cmpint(ok, ==, rows[i].mime != NULL);
		if (!ok)
			continue;
		g_assert_cmpstr(mime, ==, rows[i].mime);
		g_assert_cmpuint(width, ==, rows[i].width);
		g_assert_cmpuint(height, ==, rows[i].height);
	}
}

static void
assert_refused(const gchar *path, const gchar *why)
{
	g_autoptr(GError) error = NULL;

	g_assert_null(lc_image_file_load(path, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, why));
}

static void
test_load(void)
{
	static const guint8 small[] = { PNG(0, 2, 0, 3) };
	static const guint8 most[] = { PNG(0x0b, 0xb8, 0x0b, 0xb8) };
	static const guint8 wide[] = { PNG(0x0b, 0xb9, 0, 1) };
	static const guint8 tall[] = { PNG(0, 1, 0x0b, 0xb9) };
	g_autofree gchar *dir = g_dir_make_tmp("lc-image-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "picture", NULL);
	g_autofree gchar *big = g_malloc0(LC_IMAGE_FILE_MAX_BYTES + 1);
	g_autoptr(GError) error = NULL;
	AiImage *image;

#define PUT(bytes, size) \
	g_assert_true(g_file_set_contents(path, (const gchar *)(bytes), \
	                                  (gssize)(size), NULL))

	assert_refused(path, "cannot be opened");
	assert_refused(dir, "not a regular file");

	/* Nobody writes to it: a plain open would never return. */
	g_assert_cmpint(mkfifo(path, 0600), ==, 0);
	assert_refused(path, "not a regular file");
	g_assert_cmpint(g_unlink(path), ==, 0);

	PUT("words", 5);
	assert_refused(path, "not a PNG, JPEG, GIF or WebP");
	PUT(wide, sizeof wide);
	assert_refused(path, "3001 by 1");
	PUT(tall, sizeof tall);
	assert_refused(path, "1 by 3001");

	memcpy(big, small, sizeof small);
	PUT(big, LC_IMAGE_FILE_MAX_BYTES + 1);
	assert_refused(path, "over 3750 kB");
	PUT(big, LC_IMAGE_FILE_MAX_BYTES);
	image = lc_image_file_load(path, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(ai_image_get_size(image), ==, LC_IMAGE_FILE_MAX_BYTES);
	ai_image_free(image);

	PUT(most, sizeof most);
	image = lc_image_file_load(path, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_image_get_mime_type(image), ==, "image/png");
	ai_image_free(image);

	g_assert_cmpint(g_unlink(path), ==, 0);
	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/image-file/sniff", test_sniff);
	g_test_add_func("/image-file/load", test_load);
	return g_test_run();
}
