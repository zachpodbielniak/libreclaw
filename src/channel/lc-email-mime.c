/*
 * lc-email-mime.c - Reading and writing the text of an email
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * libetpan's MIME functions are not used.  Its message parser recurses
 * as deep as the sender nests and gives nothing for a message that is
 * slightly wrong, where a mail client shows what it can; and its
 * quoted-printable decoder (1.10.1) reads past the end of some input,
 * which here comes from whoever writes to the mailbox.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "channel/lc-email-mime.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/* How deep multiparts may nest, and how many parts are looked at. */
#define MAX_DEPTH 10
#define MAX_PARTS 200

/* How far the end of an encoded word is looked for.  One is at most 75
 * characters (RFC 2047, 2), and some programs write longer ones; without a
 * bound, a header full of beginnings was read to its end for each. */
#define MAX_ENCODED_WORD 1000

/* ========================================================================= */
/* Header fields                                                             */
/* ========================================================================= */

/*
 * lc_email_header_field:
 *
 * The value of the field @name in the header block @headers, its
 * continuation lines joined (RFC 5322, 2.2.3), and in @count how many
 * fields of that name the block has.  Stops at the blank line that ends
 * the header.  %NULL when there is none.
 *
 * Taking only the first physical line cut a folded From in half, and
 * taking the first of two From fields let the sender choose which one
 * the allowlist read while a mail client showed the other.
 */
gchar *
lc_email_header_field(
    const gchar *headers,
    const gchar *name,
    guint       *count
){
    g_auto(GStrv) lines = NULL;
    GString *value = NULL;
    gboolean in_field = FALSE;
    gsize name_len = strlen(name);
    guint i;

    *count = 0;
    if (headers == NULL)
        return NULL;

    lines = g_strsplit(headers, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        gchar *line = lines[i];
        gsize len = strlen(line);

        if (len > 0 && line[len - 1] == '\r')
            line[--len] = '\0';
        if (len == 0)
            break;
        if (line[0] == ' ' || line[0] == '\t') {
            if (in_field && value != NULL && *count == 1) {
                g_string_append_c(value, ' ');
                g_string_append(value, line);
            }
            continue;
        }
        in_field = g_ascii_strncasecmp(line, name, name_len) == 0 &&
                   line[name_len] == ':';
        if (in_field) {
            (*count)++;
            if (value == NULL)
                value = g_string_new(line + name_len + 1);
        }
    }
    if (value == NULL)
        return NULL;
    g_strstrip(value->str);
    return g_string_free(value, FALSE);
}

/* Control characters to spaces, in place: the text goes on one line. */
static gchar *
one_line(gchar *text)
{
    gchar *p;

    for (p = text; *p != '\0'; p++)
        if (g_ascii_iscntrl(*p))
            *p = ' ';
    return g_strstrip(text);
}

/*
 * raw_parameter:
 *
 * The parameter @name of a Content-Type or Content-Disposition value,
 * unquoted, or %NULL.
 */
static gchar *
raw_parameter(
    const gchar *value,
    const gchar *name
){
    gsize name_len = strlen(name);
    const gchar *p = strchr(value, ';');

    while (p != NULL && *p == ';') {
        const gchar *start;
        gboolean match;
        g_autoptr(GString) text = g_string_new(NULL);

        for (p++; g_ascii_isspace(*p); p++)
            ;
        start = p;
        while (*p != '\0' && *p != '=' && *p != ';' && !g_ascii_isspace(*p))
            p++;
        match = (gsize)(p - start) == name_len &&
                g_ascii_strncasecmp(start, name, name_len) == 0;
        while (g_ascii_isspace(*p))
            p++;
        if (*p == '=') {
            for (p++; g_ascii_isspace(*p); p++)
                ;
            if (*p == '"') {
                for (p++; *p != '\0' && *p != '"'; p++) {
                    if (*p == '\\' && p[1] != '\0')
                        p++;
                    g_string_append_c(text, *p);
                }
            } else {
                while (*p != '\0' && *p != ';' && !g_ascii_isspace(*p))
                    g_string_append_c(text, *p++);
            }
            if (match)
                return g_string_free(g_steal_pointer(&text), FALSE);
        }
        /* To the next parameter, over anything malformed. */
        p = strchr(p, ';');
    }
    return NULL;
}

/* How many bytes the shortest character of @charset takes. */
static gsize
charset_unit(const gchar *charset)
{
    if (g_ascii_strncasecmp(charset, "utf-16", 6) == 0 ||
        g_ascii_strncasecmp(charset, "utf16", 5) == 0 ||
        g_ascii_strncasecmp(charset, "ucs-2", 5) == 0 ||
        g_ascii_strncasecmp(charset, "ucs2", 4) == 0)
        return 2;
    if (g_ascii_strncasecmp(charset, "utf-32", 6) == 0 ||
        g_ascii_strncasecmp(charset, "utf32", 5) == 0 ||
        g_ascii_strncasecmp(charset, "ucs-4", 5) == 0 ||
        g_ascii_strncasecmp(charset, "ucs4", 4) == 0)
        return 4;
    return 1;
}

/*
 * convert_charset:
 *
 * @data from the character set @charset into UTF-8, with U+FFFD for each
 * byte that is not of it, or %NULL when iconv does not know @charset.
 * @out_wrong: (out) (nullable): whether @data is in some other character
 *   set: more of its bytes were not of @charset than made a character
 *   beyond ASCII.  Text of one that is written a byte a letter, sent as
 *   ASCII or as a set of another alphabet, is that; text with a byte lost
 *   on the way is not.
 *
 * g_convert_with_fallback() replaces only what the target cannot hold.
 * On a byte the source cannot, it gives up, so one byte lost on the way
 * cost the whole text its character set.
 */
static gchar *
convert_charset(
    const gchar *data,
    gsize        length,
    const gchar *charset,
    gboolean    *out_wrong
){
    GIConv converter = g_iconv_open("UTF-8", charset);
    g_autoptr(GString) out = NULL;
    gchar *in = (gchar *)data;
    gsize left = length;
    gsize unit = charset_unit(charset);
    gsize stray = 0;
    gsize whole = 0;
    gsize i;
    gboolean flushed = FALSE;

    if (converter == (GIConv)-1)
        return NULL;

    out = g_string_sized_new(length + 16);
    while (!flushed) {
        gchar chunk[1024];
        gchar *to = chunk;
        gsize room = sizeof(chunk);
        gsize done;
        gint failure;

        /* Some sets hold a letter back for the accent that may follow:
         * asked with no input, iconv hands over the last one. */
        flushed = left == 0;
        done = flushed ? g_iconv(converter, NULL, NULL, &to, &room)
                       : g_iconv(converter, &in, &left, &to, &room);
        failure = errno;
        g_string_append_len(out, chunk, to - chunk);

        if (done != (gsize)-1 || failure == E2BIG)
            continue;

        g_string_append(out, "\xef\xbf\xbd");
        stray++;

        /* EINVAL is a character the end cuts short: nothing is after it.
         * Past a bad one the next begins a whole unit on: a byte on, the
         * rest of UTF-16 would be read out of step. */
        if (failure != EILSEQ || left < unit)
            break;
        in += unit;
        left -= unit;
    }

    g_iconv_close(converter);

    if (out_wrong != NULL) {
        /* One lead byte for each character beyond ASCII; ours are U+FFFD. */
        for (i = 0; i < out->len; i++)
            if ((guchar)out->str[i] >= 0xc0)
                whole++;
        *out_wrong = unit == 1 && stray > whole - MIN(whole, stray);
    }

    return g_utf8_make_valid(out->str, (gssize)out->len);
}

/*
 * is_damaged_utf8:
 *
 * Whether @data, which is not valid UTF-8, is UTF-8 all the same, apart
 * from a bad byte or two: it has at least as many characters of several
 * bytes as it has bytes that belong to none.  Text in an 8-bit character
 * set hardly ever makes one by chance, so the bytes tell, and mail that
 * calls itself UTF-8 and is not is still read as what it is.
 */
static gboolean
is_damaged_utf8(
    const gchar *data,
    gsize        length
){
    const gchar *p = data;
    const gchar *end = data + length;
    gsize whole = 0;
    gsize stray = 0;

    while (p < end) {
        gunichar c;

        if ((guchar)*p < 0x80) {
            p++;
            continue;
        }

        c = g_utf8_get_char_validated(p, end - p);
        if (c == (gunichar)-1 || c == (gunichar)-2) {
            stray++;
            p++;
        } else {
            whole++;
            p = g_utf8_next_char(p);
        }
    }

    return whole > 0 && whole >= stray;
}

/* @data as valid UTF-8 from the character set @charset. */
static gchar *
to_utf8(
    const gchar *data,
    gsize        length,
    const gchar *charset
){
    gboolean is_utf8 = charset != NULL &&
        (g_ascii_strcasecmp(charset, "utf-8") == 0 ||
         g_ascii_strcasecmp(charset, "utf8") == 0);
    gchar *text = NULL;

    /* A name goes to iconv only if it looks like one. */
    if (charset != NULL && *charset != '\0' && !is_utf8 &&
        strspn(charset, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                        "0123456789_.:-") == strlen(charset) &&
        g_ascii_strcasecmp(charset, "us-ascii") != 0) {
        text = g_convert_with_fallback(data, (gssize)length, "UTF-8",
                                       charset, "?", NULL, NULL, NULL);
        /* It is not what it says, or it is and has a bad byte in it. */
        if (text == NULL && !g_utf8_validate(data, (gssize)length, NULL)) {
            gboolean wrong = FALSE;

            text = convert_charset(data, length, charset, &wrong);
            if (wrong)
                g_clear_pointer(&text, g_free);
        }
        if (text != NULL) {
            gchar *valid = g_utf8_make_valid(text, -1);

            g_free(text);
            return valid;
        }
    }

    /* Not named, or named wrongly: UTF-8 if it is that, and otherwise the
     * character set mail that says nothing is most often in. */
    if (!g_utf8_validate(data, (gssize)length, NULL) &&
        !is_damaged_utf8(data, length))
        text = convert_charset(data, length, "WINDOWS-1252", NULL);

    return text != NULL ? text : g_utf8_make_valid(data, (gssize)length);
}

/*
 * append_quoted_printable:
 *
 * Appends @data decoded to @out: =XX is a byte and "=" at the end of a
 * line joins it to the next.  An "=" that is neither is kept.  @word is
 * for the Q form of an encoded word, where "_" is a space.
 */
static void
append_quoted_printable(
    GString     *out,
    const gchar *data,
    gsize        length,
    gboolean     word
){
    const gchar *end = data + length;
    const gchar *p = data;

    while (p < end) {
        const gchar *q = p + 1;

        if (*p != '=') {
            g_string_append_c(out, word && *p == '_' ? ' ' : *p);
            p++;
            continue;
        }
        if (end - p >= 3 && g_ascii_isxdigit(p[1]) &&
            g_ascii_isxdigit(p[2])) {
            g_string_append_c(out, (gchar)(g_ascii_xdigit_value(p[1]) * 16 +
                                           g_ascii_xdigit_value(p[2])));
            p += 3;
            continue;
        }
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r'))
            q++;
        if (q == end || *q == '\n') {
            p = q == end ? end : q + 1;
            continue;
        }
        g_string_append_c(out, '=');
        p++;
    }
}

/*
 * encoded_word:
 *
 * Reads "=?charset?B?text?=" (or Q) at @p: its character set into
 * @charset and its bytes onto @bytes.  Returns what follows it, or
 * %NULL when there is no whole one here.
 */
static const gchar *
encoded_word(
    const gchar  *p,
    gchar       **charset,
    GString      *bytes
){
    const gchar *name = p + 2;
    const gchar *form;
    const gchar *text;
    const gchar *end;
    const gchar *language;

    if (p[0] != '=' || p[1] != '?')
        return NULL;
    form = strchr(name, '?');
    if (form == NULL || form == name || form[1] == '\0' || form[2] != '?')
        return NULL;
    text = form + 3;
    end = g_strstr_len(text, MAX_ENCODED_WORD, "?=");
    if (end == NULL)
        return NULL;

    if (form[1] == 'B' || form[1] == 'b') {
        g_autofree gchar *copy = g_strndup(text, (gsize)(end - text));
        g_autofree guchar *decoded = NULL;
        gsize length = 0;

        decoded = g_base64_decode(copy, &length);
        g_string_append_len(bytes, (const gchar *)decoded, (gssize)length);
    } else if (form[1] == 'Q' || form[1] == 'q') {
        append_quoted_printable(bytes, text, (gsize)(end - text), TRUE);
    } else {
        return NULL;
    }
    /* A language may follow the character set (RFC 2231, 5). */
    language = memchr(name, '*', (gsize)(form - name));
    *charset = g_strndup(name, (gsize)((language != NULL ? language : form) -
                                       name));
    return end + 2;
}

gchar *
lc_email_decode_text(const gchar *value)
{
    g_autoptr(GString) out = g_string_new(NULL);
    g_autoptr(GString) bytes = g_string_new(NULL);
    g_autofree gchar *charset = NULL;   /* of @bytes, when there are any */
    const gchar *p = value;

    while (*p != '\0') {
        g_autoptr(GString) more = g_string_new(NULL);
        g_autofree gchar *its = NULL;
        const gchar *word = p;
        const gchar *next;

        /* The space between two encoded words is not part of the text. */
        if (charset != NULL)
            while (g_ascii_isspace(*word))
                word++;
        next = encoded_word(word, &its, more);

        /* Bytes of one character set are converted together: a sender may
         * split a character between two words. */
        if (charset != NULL &&
            (next == NULL || g_ascii_strcasecmp(charset, its) != 0)) {
            g_autofree gchar *text = to_utf8(bytes->str, bytes->len, charset);

            g_string_append(out, text);
            g_string_truncate(bytes, 0);
            g_clear_pointer(&charset, g_free);
        }
        if (next == NULL) {
            g_string_append_c(out, *p++);
            continue;
        }
        if (charset == NULL)
            charset = g_steal_pointer(&its);
        g_string_append_len(bytes, more->str, (gssize)more->len);
        p = next;
    }
    if (charset != NULL) {
        g_autofree gchar *text = to_utf8(bytes->str, bytes->len, charset);

        g_string_append(out, text);
    }
    /* What was not encoded need not be UTF-8 either. */
    return one_line(to_utf8(out->str, out->len, NULL));
}

/*
 * file_parameter:
 *
 * As raw_parameter(), for a file name: also in the extended form
 * (RFC 2231: name*=charset'language'percent-encoded, whole or in
 * numbered pieces) and with the encoded words many programs put there.
 */
static gchar *
file_parameter(
    const gchar *value,
    const gchar *name
){
    g_autoptr(GString) joined = g_string_new(NULL);
    g_autofree gchar *charset = NULL;
    g_autofree gchar *plain = NULL;
    gboolean found = FALSE;
    guint i;

    /* @i 0 is the whole in one piece; then *0, *1, ... */
    for (i = 0; i <= 50; i++) {
        g_autofree gchar *key = i == 0
            ? g_strdup(name) : g_strdup_printf("%s*%u", name, i - 1);
        g_autofree gchar *extended = g_strconcat(key, "*", NULL);
        g_autofree gchar *piece = raw_parameter(value, extended);
        const gchar *p;

        if (piece != NULL) {
            p = piece;
            if (i <= 1) {
                const gchar *end = strchr(p, '\'');
                const gchar *text = end != NULL ? strchr(end + 1, '\'')
                                                : NULL;

                if (text != NULL) {
                    charset = g_strndup(p, (gsize)(end - p));
                    p = text + 1;
                }
            }
            for (; *p != '\0'; p++) {
                if (*p == '%' && g_ascii_isxdigit(p[1]) &&
                    g_ascii_isxdigit(p[2])) {
                    g_string_append_c(joined, (gchar)(
                        g_ascii_xdigit_value(p[1]) * 16 +
                        g_ascii_xdigit_value(p[2])));
                    p += 2;
                } else {
                    g_string_append_c(joined, *p);
                }
            }
            found = TRUE;
            if (i == 0)
                break;
            continue;
        }
        if (i == 0)
            continue;
        piece = raw_parameter(value, key);
        if (piece == NULL)
            break;
        g_string_append(joined, piece);
        found = TRUE;
    }
    if (found)
        return to_utf8(joined->str, joined->len, charset);

    plain = raw_parameter(value, name);
    return plain != NULL ? lc_email_decode_text(plain) : NULL;
}

/* ========================================================================= */
/* Reading                                                                   */
/* ========================================================================= */

/* One reading of a message. */
typedef struct {
    LcEmailHtmlFunc  html;
    gpointer         user_data;
    const gchar     *attachment_dir;
    GPtrArray       *attachments;
    const gchar     *cut_at;    /* where a cut body ends, or %NULL */
    guint            parts;
} Reader;

static void read_entity(Reader *reader, const gchar *headers,
                        const gchar *data, gsize length, guint depth,
                        GString *text);

/* Appends @more to @text, a blank line between. */
static void
add_text(
    GString     *text,
    const gchar *more
){
    if (text == NULL || *more == '\0')
        return;
    if (text->len > 0)
        g_string_append(text, "\n\n");
    g_string_append(text, more);
}

/* The bytes of a part, out of its transfer encoding. */
static GBytes *
decode_transfer(
    const gchar *encoding,
    const gchar *data,
    gsize        length
){
    if (encoding != NULL &&
        g_ascii_strncasecmp(encoding, "base64", 6) == 0)
    {
        g_autofree gchar *copy = g_strndup(data, length);
        gsize decoded = 0;
        guchar *bytes = g_base64_decode(copy, &decoded);

        return g_bytes_new_take(bytes, decoded);
    }
    if (encoding != NULL &&
        g_ascii_strncasecmp(encoding, "quoted-printable", 16) == 0)
    {
        GString *decoded = g_string_sized_new(length);

        append_quoted_printable(decoded, data, length, FALSE);
        return g_string_free_to_bytes(decoded);
    }
    return g_bytes_new(data, length);
}

/*
 * safe_name:
 *
 * A file name made of what the sender called the attachment: no
 * directory, not hidden, nothing that would break a line of the note
 * the agent gets, and short enough for a number before it.
 */
static gchar *
safe_name(const gchar *name)
{
    const gchar *base;
    gchar *safe;
    gchar *p;

    if (name == NULL)
        name = "";
    base = strrchr(name, '/');
    base = base != NULL ? base + 1 : name;
    if (strrchr(base, '\\') != NULL)
        base = strrchr(base, '\\') + 1;
    while (*base == '.' || *base == ' ')
        base++;
    safe = one_line(g_strdup(base));
    if (strlen(safe) > 150) {
        const gchar *dot = strrchr(safe, '.');
        const gchar *extension = dot != NULL && strlen(dot) <= 12 ? dot : "";
        gchar *shorter;

        p = safe + 130;
        while (p > safe && ((guchar)*p & 0xC0) == 0x80)
            p--;
        shorter = g_strdup_printf("%.*s%s", (gint)(p - safe), safe,
                                  extension);
        g_free(safe);
        safe = shorter;
    }
    if (*safe == '\0') {
        g_free(safe);
        safe = g_strdup("attachment");
    }
    return safe;
}

/*
 * save_file:
 *
 * Writes @bytes to a file of @dir that did not exist, named @name or,
 * if that is taken, with something before it.  Returns its path.
 */
static gchar *
save_file(
    const gchar  *dir,
    const gchar  *name,
    GBytes       *bytes,
    GError      **error
){
    gsize length = 0;
    const gchar *data = g_bytes_get_data(bytes, &length);
    gchar *path = NULL;
    gint fd = -1;
    gint saved;
    guint try;

    if (lc_guarded_mkdir(dir, 0700) != 0)
        goto failed;
    for (try = 0; try < 10 && fd < 0; try++) {
        g_autofree gchar *unique = NULL;

        if (try > 0) {
            g_autofree gchar *uuid = g_uuid_string_random();

            uuid[8] = '\0';
            unique = g_strdup_printf("%s-%s", uuid, name);
        }
        g_free(path);
        path = g_build_filename(dir, unique != NULL ? unique : name, NULL);
        fd = lc_guarded_open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                             0600);
        if (fd < 0 && errno != EEXIST)
            goto failed;
    }
    if (fd < 0)
        goto failed;
    while (length > 0) {
        gssize wrote = write(fd, data, length);

        if (wrote < 0 && errno == EINTR)
            continue;
        if (wrote < 0) {
            saved = errno;
            close(fd);
            lc_guarded_unlink(path);
            errno = saved;
            goto failed;
        }
        data += wrote;
        length -= (gsize)wrote;
    }
    if (close(fd) != 0) {
        saved = errno;
        lc_guarded_unlink(path);
        errno = saved;
        goto failed;
    }
    return path;

failed:
    saved = errno;
    g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                "%s: %s", path != NULL ? path : dir, g_strerror(saved));
    g_free(path);
    return NULL;
}

/* Saves one part as a file and records it; says so when it cannot. */
static void
read_file(
    Reader      *reader,
    const gchar *type,
    const gchar *name,
    GBytes      *bytes,
    GString     *text
){
    g_autofree gchar *safe = safe_name(name);
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    LcAttachmentKind kind = LC_ATTACHMENT_KIND_FILE;

    path = save_file(reader->attachment_dir, safe, bytes, &error);
    if (path == NULL) {
        g_autofree gchar *note = NULL;

        g_warning("Email: an attachment was not saved: %s", error->message);
        note = g_strdup_printf("(The attachment \"%s\" could not be saved)",
                               safe);
        add_text(text, note);
        return;
    }
    if (g_str_has_prefix(type, "image/"))
        kind = LC_ATTACHMENT_KIND_IMAGE;
    else if (g_str_has_prefix(type, "audio/"))
        kind = LC_ATTACHMENT_KIND_AUDIO;
    else if (g_str_has_prefix(type, "video/"))
        kind = LC_ATTACHMENT_KIND_VIDEO;
    g_ptr_array_add(reader->attachments,
                    lc_attachment_new(kind, safe, type, NULL, path,
                                      (gint64)g_bytes_get_size(bytes)));
}

/* One part of a multipart: its header block and its data. */
typedef struct {
    gchar       *headers;
    gchar       *type;      /* lower case, never %NULL */
    const gchar *data;
    gsize        length;
} Part;

static void
part_free(gpointer data)
{
    Part *part = data;

    g_free(part->headers);
    g_free(part->type);
    g_free(part);
}

/* The "type/subtype" of a Content-Type value, in lower case. */
static gchar *
media_type(
    const gchar *value,
    const gchar *fallback
){
    g_autofree gchar *type = NULL;

    if (value != NULL)
        type = g_strndup(value, strcspn(value, "; \t("));
    if (type == NULL || strchr(type, '/') == NULL)
        return g_strdup(fallback);
    return one_line(g_ascii_strdown(type, -1));
}

static Part *
part_new(
    const gchar *data,
    gsize        length,
    const gchar *fallback_type
){
    Part *part = g_new0(Part, 1);
    const gchar *end = data + length;
    const gchar *p = data;
    g_autofree gchar *value = NULL;
    guint count;

    /* The header ends at the first empty line; none is legal. */
    while (p < end) {
        const gchar *newline = memchr(p, '\n', (gsize)(end - p));
        const gchar *line = p;

        p = newline != NULL ? newline + 1 : end;
        if (*line == '\n' || (*line == '\r' && line + 1 == newline))
            break;
    }
    part->headers = g_strndup(data, (gsize)(p - data));
    part->data = p;
    part->length = (gsize)(end - p);
    value = lc_email_header_field(part->headers, "Content-Type", &count);
    part->type = media_type(value, fallback_type);
    return part;
}

/*
 * split_parts:
 *
 * The parts between the lines "--@boundary".  What is before the first
 * and after the closing one is for programs without MIME and is left
 * out.  A last part with no closing line runs to the end.
 */
static GPtrArray *
split_parts(
    Reader      *reader,
    const gchar *boundary,
    const gchar *data,
    gsize        length,
    const gchar *fallback_type
){
    GPtrArray *parts = g_ptr_array_new_with_free_func(part_free);
    gsize boundary_len = strlen(boundary);
    const gchar *end = data + length;
    const gchar *start = NULL;
    const gchar *p = data;

    while (p < end && reader->parts < MAX_PARTS) {
        const gchar *newline = memchr(p, '\n', (gsize)(end - p));
        const gchar *line = p;
        const gchar *line_end = newline != NULL ? newline : end;
        const gchar *q;
        gboolean last;

        p = newline != NULL ? newline + 1 : end;
        if ((gsize)(line_end - line) < boundary_len + 2 ||
            line[0] != '-' || line[1] != '-' ||
            memcmp(line + 2, boundary, boundary_len) != 0)
            continue;
        q = line + 2 + boundary_len;
        last = line_end - q >= 2 && q[0] == '-' && q[1] == '-';
        if (last)
            q += 2;
        while (q < line_end && g_ascii_isspace(*q))
            q++;
        if (q != line_end)
            continue;   /* another boundary that begins like this one */

        if (start != NULL) {
            /* The line break before a boundary is the boundary's. */
            const gchar *stop = line;

            if (stop > start && stop[-1] == '\n')
                stop--;
            if (stop > start && stop[-1] == '\r')
                stop--;
            g_ptr_array_add(parts, part_new(start, (gsize)(stop - start),
                                            fallback_type));
            reader->parts++;
        }
        start = last ? NULL : p;
        if (last)
            break;
    }
    if (start != NULL && start < end && reader->parts < MAX_PARTS) {
        g_ptr_array_add(parts, part_new(start, (gsize)(end - start),
                                        fallback_type));
        reader->parts++;
    }
    return parts;
}

/*
 * read_alternatives:
 *
 * The parts of a multipart/alternative say the same in different forms,
 * the richest last.  The plain text is what the agent wants; without
 * some, the last form that gives any text.  The others are still gone
 * through for attachments, which some programs put inside one.
 */
static void
read_alternatives(
    Reader    *reader,
    GPtrArray *parts,
    guint      depth,
    GString   *text
){
    g_autoptr(GString) chosen = g_string_new(NULL);
    guint i;

    for (i = 0; i < parts->len; i++) {
        Part *part = g_ptr_array_index(parts, i);

        if (g_strcmp0(part->type, "text/plain") == 0)
            read_entity(reader, part->headers, part->data, part->length,
                        depth, text != NULL && chosen->len == 0 ? chosen
                                                                : NULL);
    }
    for (i = parts->len; i > 0; i--) {
        Part *part = g_ptr_array_index(parts, i - 1);

        if (g_strcmp0(part->type, "text/plain") != 0)
            read_entity(reader, part->headers, part->data, part->length,
                        depth, text != NULL && chosen->len == 0 ? chosen
                                                                : NULL);
    }
    add_text(text, chosen->str);
}

/* A message inside the message: who and what, then its text. */
static void
read_message(
    Reader  *reader,
    GBytes  *bytes,
    guint    depth,
    GString *text
){
    gsize length = 0;
    const gchar *data = g_bytes_get_data(bytes, &length);
    Part *part = part_new(data, length, "text/plain");
    g_autoptr(GString) heading = g_string_new("--- Attached message ---");
    static const gchar *const names[] = { "From", "Date", "Subject" };
    guint count;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autofree gchar *raw = lc_email_header_field(part->headers,
                                                      names[i], &count);
        g_autofree gchar *value = NULL;

        if (raw == NULL)
            continue;
        value = lc_email_decode_text(raw);
        g_string_append_printf(heading, "\n%s: %s", names[i], value);
    }
    add_text(text, heading->str);
    read_entity(reader, part->headers, part->data, part->length, depth,
                text);
    part_free(part);
}

/*
 * read_entity:
 *
 * Reads one message or part: its text goes to @text (%NULL when only
 * its attachments are wanted), its files to the reader's list.
 */
static void
read_entity(
    Reader      *reader,
    const gchar *headers,
    const gchar *data,
    gsize        length,
    guint        depth,
    GString     *text
){
    g_autofree gchar *content = NULL;
    g_autofree gchar *encoding = NULL;
    g_autofree gchar *disposition = NULL;
    g_autofree gchar *type = NULL;
    g_autofree gchar *name = NULL;
    g_autoptr(GBytes) bytes = NULL;
    gboolean attached;
    gboolean readable;
    guint count;

    content = lc_email_header_field(headers, "Content-Type", &count);
    encoding = lc_email_header_field(headers, "Content-Transfer-Encoding",
                                     &count);
    disposition = lc_email_header_field(headers, "Content-Disposition",
                                        &count);
    type = media_type(content, "text/plain");

    if (g_str_has_prefix(type, "multipart/") && depth < MAX_DEPTH) {
        g_autofree gchar *boundary = raw_parameter(content, "boundary");
        g_autoptr(GPtrArray) parts = NULL;
        guint i;

        if (boundary != NULL && *boundary != '\0')
            parts = split_parts(reader, boundary, data, length,
                                g_strcmp0(type, "multipart/digest") == 0
                                    ? "message/rfc822" : "text/plain");
        if (parts != NULL && parts->len > 0) {
            if (g_strcmp0(type, "multipart/alternative") == 0) {
                read_alternatives(reader, parts, depth + 1, text);
                return;
            }
            for (i = 0; i < parts->len; i++) {
                Part *part = g_ptr_array_index(parts, i);

                read_entity(reader, part->headers, part->data, part->length,
                            depth + 1, text);
            }
            return;
        }
        /* It is not what it says; shown as it stands. */
    }

    bytes = decode_transfer(encoding, data, length);
    if (g_strcmp0(type, "message/rfc822") == 0 && depth < MAX_DEPTH) {
        const gchar *cut_at = reader->cut_at;
        gsize size = 0;
        const gchar *inner = g_bytes_get_data(bytes, &size);

        /* Cut here is cut at the end of what is inside. */
        reader->cut_at = cut_at != NULL && data + length == cut_at
            ? inner + size : NULL;
        read_message(reader, bytes, depth + 1, text);
        reader->cut_at = cut_at;
        return;
    }

    if (disposition != NULL)
        name = file_parameter(disposition, "filename");
    if (name == NULL && content != NULL)
        name = file_parameter(content, "name");
    attached = disposition != NULL &&
               g_ascii_strncasecmp(disposition, "attachment", 10) == 0;
    readable = g_strcmp0(type, "text/plain") == 0 ||
               g_strcmp0(type, "text/html") == 0 ||
               g_str_has_prefix(type, "multipart/") ||
               (g_str_has_prefix(type, "text/") && name == NULL);

    if (attached || !readable) {
        /* A file that ends where the message was cut is not the file. */
        if (reader->cut_at == NULL || data + length != reader->cut_at)
            read_file(reader, type, name, bytes, text);
        return;
    }

    if (text != NULL) {
        g_autofree gchar *charset = content != NULL
            ? raw_parameter(content, "charset") : NULL;
        g_autofree gchar *decoded = NULL;
        gsize size = 0;
        const gchar *raw = g_bytes_get_data(bytes, &size);

        if (size == 0)
            return;
        decoded = to_utf8(raw, size, charset);
        if (g_strcmp0(type, "text/html") == 0) {
            g_autofree gchar *converted = reader->html(decoded,
                                                       reader->user_data);

            add_text(text, converted);
        } else {
            add_text(text, decoded);
        }
    }
}

gchar *
lc_email_read_body(
    const gchar     *headers,
    const gchar     *body,
    gsize            length,
    gboolean         cut,
    LcEmailHtmlFunc  html,
    gpointer         user_data,
    const gchar     *attachment_dir,
    GPtrArray       *attachments
){
    Reader reader = { 0 };
    GString *text = g_string_new(NULL);

    reader.html = html;
    reader.user_data = user_data;
    reader.attachment_dir = attachment_dir;
    reader.attachments = attachments;
    reader.cut_at = cut ? body + length : NULL;
    read_entity(&reader, headers, body, length, 0, text);
    return g_string_free(text, FALSE);
}

/* ========================================================================= */
/* Writing                                                                   */
/* ========================================================================= */

/* An unstructured field's value: as it is when it is plain ASCII, else
 * in encoded words of at most 75 characters, one to a line. */
static gchar *
encode_text(const gchar *value)
{
    g_autofree gchar *line = one_line(g_utf8_make_valid(value, -1));
    GString *out;
    const gchar *p = line;

    if (g_str_is_ascii(line) && strstr(line, "=?") == NULL)
        return g_steal_pointer(&line);

    out = g_string_new(NULL);
    while (*p != '\0') {
        const gchar *end = p;
        g_autofree gchar *word = NULL;

        while (*end != '\0' && g_utf8_next_char(end) - p <= 45)
            end = g_utf8_next_char(end);
        word = g_base64_encode((const guchar *)p, (gsize)(end - p));
        g_string_append_printf(out, "%s=?UTF-8?B?%s?=",
                               out->len > 0 ? "\r\n " : "", word);
        p = end;
    }
    return g_string_free(out, FALSE);
}

/* One text part: its headers, and @text in base64, so that nothing on
 * the way has to be 8-bit clean or allow a long line. */
static void
append_part(
    GString     *out,
    const gchar *subtype,
    const gchar *text
){
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    g_autoptr(GString) canonical = g_string_new(NULL);
    g_autofree gchar *encoded = NULL;
    gsize length;
    gsize i;

    /* Text has CRLF line ends inside its encoding too (RFC 2045, 6.8). */
    for (i = 0; lines[i] != NULL; i++) {
        gsize len = strlen(lines[i]);

        if (len > 0 && lines[i][len - 1] == '\r')
            len--;
        if (i > 0)
            g_string_append(canonical, "\r\n");
        g_string_append_len(canonical, lines[i], (gssize)len);
    }
    encoded = g_base64_encode((const guchar *)canonical->str, canonical->len);
    length = strlen(encoded);

    g_string_append_printf(out,
                           "Content-Type: text/%s; charset=UTF-8\r\n"
                           "Content-Transfer-Encoding: base64\r\n"
                           "\r\n", subtype);
    for (i = 0; i < length; i += 76) {
        g_string_append_len(out, encoded + i, (gssize)MIN(76, length - i));
        g_string_append(out, "\r\n");
    }
}

gchar *
lc_email_compose(
    const gchar *from,
    const gchar *to,
    const gchar *subject,
    const gchar *in_reply_to,
    const gchar *body,
    const gchar *html_body
){
    /* Not from the locale, whose names a mail program does not know. */
    static const gchar *const days[] = {
        "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
    static const gchar *const months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep",
        "Oct", "Nov", "Dec" };
    g_autofree gchar *author = one_line(g_strdup(from));
    g_autofree gchar *recipient = one_line(g_strdup(to));
    g_autofree gchar *title = encode_text(subject);
    g_autofree gchar *uuid = g_uuid_string_random();
    g_autofree gchar *domain = NULL;
    g_autofree gchar *clock = NULL;
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    GString *out = g_string_new(NULL);
    const gchar *at = strrchr(author, '@');

    /* The configured address may be "Name <user@host>". */
    domain = g_strdup(at != NULL ? at + 1 : "localhost");
    domain[strcspn(domain, "> \t")] = '\0';
    clock = g_date_time_format(now, "%H:%M:%S %z");

    g_string_append_printf(
        out,
        "Date: %s, %d %s %d %s\r\n"
        "From: %s\r\n"
        "To: %s\r\n"
        "Message-ID: <%s@%s>\r\n"
        "Subject: %s\r\n",
        days[g_date_time_get_day_of_week(now) - 1],
        g_date_time_get_day_of_month(now),
        months[g_date_time_get_month(now) - 1],
        g_date_time_get_year(now), clock,
        author, recipient, uuid,
        *domain != '\0' ? domain : "localhost", title);
    if (in_reply_to != NULL && *in_reply_to != '\0') {
        g_autofree gchar *id = one_line(g_strdup(in_reply_to));

        g_string_append_printf(out,
                               "In-Reply-To: <%s>\r\n"
                               "References: <%s>\r\n", id, id);
    }
    g_string_append(out, "MIME-Version: 1.0\r\n");

    if (html_body == NULL) {
        append_part(out, "plain", body);
        return g_string_free(out, FALSE);
    }

    /* "=_" cannot occur in base64, so no line of a part is the boundary. */
    g_string_append_printf(out,
                           "Content-Type: multipart/alternative; "
                           "boundary=\"=_%s\"\r\n"
                           "\r\n--=_%s\r\n", uuid, uuid);
    append_part(out, "plain", body);
    g_string_append_printf(out, "\r\n--=_%s\r\n", uuid);
    append_part(out, "html", html_body);
    g_string_append_printf(out, "\r\n--=_%s--\r\n", uuid);
    return g_string_free(out, FALSE);
}
