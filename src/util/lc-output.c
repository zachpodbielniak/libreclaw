/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-output.c - What a program wrote, as text a message can carry.
 * See lc-output.h.
 */

#include "lc-output.h"

#include <string.h>

/* Whether @c is a byte of a character that is not its first. */
static gboolean
is_inside(gchar c)
{
	return ((guchar)c & 0xC0) == 0x80;
}

/*
 * How many bytes at the end of @data begin a character and do not end it.
 * Bytes that are no UTF-8 at all count as none.
 */
static gsize
unfinished(const gchar *data, gsize length)
{
	gsize back;

	for (back = 1; back <= 3 && back <= length; back++) {
		const gchar *start = data + length - back;

		if (is_inside(*start))
			continue;
		return g_utf8_get_char_validated(start, (gssize)back) ==
		       (gunichar)-2 ? back : 0;
	}
	return 0;
}

gchar *
lc_output_head(const gchar *data, gsize length, gsize max, gboolean *cut)
{
	gchar *text;
	gsize  size;

	g_return_val_if_fail(data != NULL && cut != NULL, NULL);

	if (length > max) {
		length = max;
		*cut = TRUE;
	}
	if (*cut)
		length -= unfinished(data, length);

	/* A byte that is no UTF-8 takes three here, so this may be longer */
	text = g_utf8_make_valid(data, (gssize)length);
	size = strlen(text);
	if (size > max) {
		for (size = max; size > 0 && is_inside(text[size]); size--)
			;
		text[size] = '\0';
		*cut = TRUE;
	}
	return text;
}

gchar *
lc_output_tail(const gchar *data, gsize length, gsize max, guint64 *before)
{
	gchar *text;
	gsize  size;
	gsize  skip = 0;
	guint  i;

	g_return_val_if_fail(data != NULL && before != NULL, NULL);

	if (length > max)
		skip = length - max;
	for (i = 0; (*before > 0 || skip > 0) && i < 3 && skip < length &&
	            is_inside(data[skip]); i++)
		skip++;
	*before += skip;

	text = g_utf8_make_valid(data + skip, (gssize)(length - skip));
	size = strlen(text);
	if (size > max) {
		gchar *from = text + (size - max);

		while (is_inside(*from))
			from++;
		*before += (guint64)(from - text);
		memmove(text, from, strlen(from) + 1);
	}
	return text;
}
