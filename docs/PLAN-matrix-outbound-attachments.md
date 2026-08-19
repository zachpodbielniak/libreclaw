# Matrix Outbound Attachments

Branch: `feat/matrix-outbound-attachments`
Filed:  2026-06-08

> **Superseded in part (2026-08-19).** The "sync inside async is acceptable"
> trade-off recorded below was wrong, and it caused a 68-minute outage: a
> stalled upload on the main loop took `/sync`, cron, the turn watchdog and
> SIGTERM down with it. Uploads now run on a worker thread with their own
> `SoupSession`, bounded by `channels.matrix.upload_deadline_seconds`. The
> event model, the msgtype mapping and the ordering guarantee below are all
> unchanged. See `docs/debugging.org` ("Stalled Media Uploads") and
> `docs/configuration.org` for what shipped.

## Problem

`lc_matrix_channel_send_message_async` at `src/channel/lc-matrix-channel.c:2432`
builds an `m.text` event with body/html_body/mentions and PUTs it to the room.
It never calls `lc_outbound_message_get_attachments()` and never uploads media
to the Matrix content repository.

Consequence: when libreclaw's TTS pipeline synthesises audio and attaches it
to the outbound message (`src/core/lc-app.c:7320`), the audio is silently
dropped on the floor by the matrix channel. Logs show
`TTS: synthesized N bytes (audio/wav)` immediately followed by an `m.text`-only
PUT to /send/m.room.message.

## Goal

Outbound messages with attachments should:

1. Upload each attachment to `/_matrix/media/v3/upload` -> `mxc://...`
2. PUT one `m.room.message` event per attachment with the appropriate msgtype
   (m.audio / m.image / m.file / m.video), referencing the mxc URI in `url`
3. PUT the existing `m.text` event last (only if body is non-empty)

## Surface

New static helpers in `src/channel/lc-matrix-channel.c`:

```
static gchar *
matrix_upload_attachment_sync(LcMatrixChannel *self,
                              LcAttachment    *att,
                              GError         **error);
/* POST <homeserver>/_matrix/media/v3/upload?filename=<encoded>
 * body = file bytes, Content-Type = mime
 * returns g_strdup of "mxc://..." or NULL+error */

static gboolean
matrix_send_media_event_sync(LcMatrixChannel *self,
                             const gchar     *room,
                             const gchar     *mxc_uri,
                             LcAttachment    *att,
                             GError         **error);
/* PUT /_matrix/client/v3/rooms/<room>/send/m.room.message/<txn_id>
 * body = { "msgtype": "m.audio"|"m.image"|...,
 *          "body": filename, "url": mxc_uri,
 *          "info": { "mimetype": ..., "size": ... } } */
```

msgtype mapping from `LcAttachmentKind`:

| kind        | msgtype  |
|-------------|----------|
| AUDIO       | m.audio  |
| IMAGE       | m.image  |
| VIDEO       | m.video  |
| FILE/other  | m.file   |

Integration point: at the top of `lc_matrix_channel_send_message_async`,
after the connectivity + room/body validation, before the m.text JSON build:

```c
GPtrArray *attachments = lc_outbound_message_get_attachments(msg);
if (attachments != NULL && attachments->len > 0) {
    for (i = 0; i < attachments->len; i++) {
        LcAttachment *att = g_ptr_array_index(attachments, i);
        g_autofree gchar *mxc = matrix_upload_attachment_sync(self, att, &err);
        if (mxc == NULL) { g_task_return_error(task, err); return; }
        if (!matrix_send_media_event_sync(self, room, mxc, att, &err)) {
            g_task_return_error(task, err); return;
        }
    }
}
/* ...existing m.text flow continues. If body is empty AND we already
   sent attachments, skip the m.text PUT and finish the task. */
```

~~Sync inside async is acceptable here: low rate (one bot message at a time),
small payloads (TTS audio ~300KB), and the alternative is a multi-stage
async state machine that triples the code size.~~

**Revised 2026-08-19.** The reasoning held only as long as every upload
terminated. It says nothing about how *long* one may block, and a payload
being small does not stop a proxy from dropping it mid-body and never
answering. The calls stayed synchronous, but they moved to a worker thread
(`g_task_run_in_thread()`, the pattern already used in `lc-email-channel.c`,
`lc-session.c` and `lc-subagent.c`) with a `SoupSession` of their own, since
libsoup drives a session from the thread-default main context. The m.text
event is still posted only after every attachment is up, so the ordering
guarantee above is preserved.

## Tests (TDD — write first, must fail, then implement)

Add to `tests/test-matrix-channel.c` under the live-server section
(~line 1568):

1. `/matrix-channel/upload-attachment`
   - Mock server: registers `/_matrix/media/v3/upload` handler that asserts
     POST + Content-Type matches + body bytes match the file
   - Returns `{"content_uri":"mxc://test/abc123"}`
   - Test calls `matrix_upload_attachment_sync` and verifies returned mxc URI

2. `/matrix-channel/send-media-event`
   - Mock server: registers `/_matrix/client/v3/rooms/.../send/m.room.message/...`
   - Asserts the PUT body has `msgtype: m.audio`, `url: mxc://...`, `info.mimetype`
   - Returns `{"event_id":"$evt"}`
   - Test calls `matrix_send_media_event_sync`

3. `/matrix-channel/send-message-with-attachment`
   - End-to-end: outbound message with body + audio attachment
   - Mock server expects: 1x POST /upload, 1x PUT m.audio event, 1x PUT m.text event
   - Verify all three fire in correct order

## Verification

After implementation:
```
make build && make test
journalctl --user -u libreclaw -f &
# trigger a reply in matrix
# should see: TTS synth -> upload -> m.audio event -> m.text event
```

Then test live: revert to https://github.com/resemble-ai/chatterbox HTTP service
on a local HTTP service -> libreclaw outbound -> your Matrix homeserver.
Audio attachment should appear in the room next to the text message.

## Risk

- ~~Sync HTTP inside async callback: small bot, low rate, acceptable.~~
  **Realised 2026-08-19** — see the note at the top. Now on a worker
  thread, bounded by `channels.matrix.upload_deadline_seconds` (120 s).
- Upload failure mid-batch: today's design errors the whole send.
  Acceptable for v1; could retry/skip in v2. (Still true, and now
  covered by `/matrix-channel/send/attachment-upload-failure-aborts-send`.)
- m.audio rendering on Element: needs `info.duration` in ms for proper
  player UI. v1 omits it (clients tolerate); v2 should compute duration
  from the wav header.

## Out of scope (this branch)

- WebRTC / m.call / MatrixRTC real-time voice calls
- Attachment thumbnails
- Encrypted-room media (Olm/Megolm)
- Voice message tagging (`org.matrix.msc3245.voice`)
