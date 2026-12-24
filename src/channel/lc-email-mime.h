/*
 * lc-email-mime.h - Reading and writing the text of an email.
 *
 * Not installed and not part of the GIR.  No I/O but the attachments'
 * files; callable on any thread.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_EMAIL_MIME_H
#define LC_EMAIL_MIME_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/* Turns an HTML part, valid UTF-8, into what the agent reads. */
typedef gchar *(*LcEmailHtmlFunc)(const gchar *html, gpointer user_data);

/*
 * lc_email_header_field:
 * @headers: (nullable): a header block
 * @name: the field
 * @count: (out): how many fields of that name there are
 *
 * The value of the first field @name, its continuation lines joined
 * (RFC 5322, 2.2.3).  Stops at the blank line that ends the header.
 *
 * Returns: (transfer full) (nullable): the value, or %NULL
 */
G_GNUC_INTERNAL gchar *lc_email_header_field(const gchar *headers,
                                             const gchar *name,
                                             guint       *count);

/*
 * lc_email_decode_text:
 * @value: an unfolded unstructured field, such as a Subject
 *
 * @value with its encoded words (RFC 2047) decoded, as one line of
 * valid UTF-8.
 *
 * Returns: (transfer full): the text
 */
G_GNUC_INTERNAL gchar *lc_email_decode_text(const gchar *value);

/*
 * lc_email_read_body:
 * @headers: the message's header block
 * @body: what follows it
 * @length: the length of @body
 * @cut: whether @body is only the beginning of the message's
 * @html: what to do with HTML
 * @user_data: for @html
 * @attachment_dir: where attachments are saved
 * @attachments: (element-type LcAttachment): saved ones are added here
 *
 * The text of a message: decoded from its transfer encoding and
 * character set, one alternative of each multipart/alternative (the
 * plain text if it has some), the text parts of any other multipart in
 * order.  Parts that are not text are saved, each in a new file of
 * @attachment_dir that only this user can read; one that is cut off is
 * not.
 *
 * Returns: (transfer full): the text, possibly empty
 */
G_GNUC_INTERNAL gchar *lc_email_read_body(const gchar     *headers,
                                          const gchar     *body,
                                          gsize            length,
                                          gboolean         cut,
                                          LcEmailHtmlFunc  html,
                                          gpointer         user_data,
                                          const gchar     *attachment_dir,
                                          GPtrArray       *attachments);

/*
 * lc_email_compose:
 * @from: the author's address
 * @to: the recipient's
 * @subject: the subject, any UTF-8
 * @in_reply_to: (nullable): the Message-ID answered, without its angle
 *   brackets
 * @body: the plain text
 * @html_body: (nullable): the same as HTML
 *
 * A whole message.  No value can add a header field: line breaks in
 * those that go into the header become spaces.
 *
 * Returns: (transfer full): the message, with CRLF line ends
 */
G_GNUC_INTERNAL gchar *lc_email_compose(const gchar *from,
                                        const gchar *to,
                                        const gchar *subject,
                                        const gchar *in_reply_to,
                                        const gchar *body,
                                        const gchar *html_body);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_EMAIL_MIME_H */
