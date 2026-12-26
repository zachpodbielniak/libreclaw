/*
 * lc-matrix-call.c - One call the agent is in, over MatrixRTC
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #1050.  matrix-glib joins the call: its membership in the room,
 * the LiveKit server, the keys.  Here the call is given a microphone that
 * is the agent's voice, a camera that is its face, and ears that are
 * clawtilla's; no device of this machine is ever opened.
 */

#include "matrix/lc-matrix-call.h"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <string.h>

#include "util/lc-source.h"
#include "channel/lc-device-verifier.h"

/* Nobody has been in the call for this long: it is over. */
#define ALONE_MS        (10 * 1000)
/* And nobody ever came, to a call that was not placed. */
#define NOBODY_MS       (60 * 1000)
/* How long a placed call rings. */
#define RINGING_MS      (45 * 1000)
/* How long somebody may be in the call unverified before it is said:
 * their device list may still be on its way. */
#define UNVERIFIED_MS   (4 * 1000)

static guint haste = 1;

void
lc_matrix_call_set_haste(guint divisor)
{
    haste = MAX(divisor, 1);
}

struct _LcMatrixCall {
    GObject               parent_instance;

    gchar                *id;
    MatrixClient         *client;
    MatrixRoom           *room;
    MatrixCryptoMachine  *machine;     /* NULL in a call without keys */
    LcMatrixCallMaySpeak  may_speak;
    gpointer              may_speak_data;

    MatrixRtcCall        *rtc;
    LcMatrixCallMedia    *media;
    GstElement           *face;        /* the appsrc our camera is fed by */
    GstElement           *screen;      /* and our screen, while shared */

    GStrv                 ring_users;  /* a placed call's */
    MatrixEvent          *ring;        /* its local echo */
    gboolean              placed;
    gboolean              joined;
    gboolean              answered;    /* somebody has been in it */
    gboolean              camera_on;   /* theirs, as clawtilla was told */
    gboolean              screen_on;
    gboolean              left;
    gchar                *trouble;
    GHashTable           *followed;    /* MatrixRtcParticipant, a set */
    guint                 alone_id;
    guint                 trouble_id;
    guint                 look_id;
};

enum { SIGNAL_STATE, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcMatrixCall, lc_matrix_call, G_TYPE_OBJECT)

static void
tell(
    LcMatrixCall *self,
    const gchar  *state,
    const gchar  *reason
){
    g_signal_emit(self, signals[SIGNAL_STATE], 0, state, reason);
}

static void
drop_timer(guint *id)
{
    if (*id != 0)
        lc_source_remove(*id);
    *id = 0;
}

/* ========================================================================= */
/* GStreamer                                                                 */
/* ========================================================================= */

static void
media_unref(gpointer data)
{
    lc_matrix_call_media_unref(data);
}

/*
 * The call's clock.  audiotestsrc is asked for silence only because it is
 * a live source that keeps time; every buffer of it is filled here.
 */
static GstPadProbeReturn
on_voice_buffer(
    GstPad          *pad,
    GstPadProbeInfo *info,
    gpointer         user_data
){
    GstBuffer *buffer = gst_buffer_make_writable(
        GST_PAD_PROBE_INFO_BUFFER(info));
    GstMapInfo map;

    (void)pad;
    /* make_writable may have made a copy, and it is the probe's to pass on. */
    GST_PAD_PROBE_INFO_DATA(info) = buffer;
    if (gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        if (map.size == LC_MATRIX_CALL_SPOKEN_TICK * sizeof(gint16))
            lc_matrix_call_media_tick(user_data, (gint16 *)map.data);
        gst_buffer_unmap(buffer, &map);
        /* Silence is marked as a gap, and an encoder may skip those. */
        GST_BUFFER_FLAG_UNSET(buffer, GST_BUFFER_FLAG_GAP);
    }
    return GST_PAD_PROBE_OK;
}

/* A bin from @description with ghost pads for what is unlinked in it. */
static GstElement *
bin_new(const gchar *description)
{
    g_autoptr(GError) error = NULL;
    GstElement *bin = gst_parse_bin_from_description(description, TRUE,
                                                     &error);

    if (bin == NULL)
        g_warning("matrix-glib: a call cannot carry media: %s",
                  error->message);
    return bin;
}

GstElement *
lc_matrix_call_voice_source_new(LcMatrixCallMedia *media)
{
    g_autofree gchar *description = g_strdup_printf(
        "audiotestsrc is-live=true wave=silence samplesperbuffer=%d "
        "! capsfilter name=voice caps=audio/x-raw,format=S16LE,rate=%d,"
        "channels=1,layout=interleaved",
        LC_MATRIX_CALL_SPOKEN_TICK, LC_MATRIX_CALL_SPOKEN_RATE);
    GstElement *bin = bin_new(description);
    g_autoptr(GstElement) voice = NULL;
    g_autoptr(GstPad) pad = NULL;

    if (bin == NULL)
        return NULL;
    voice = gst_bin_get_by_name(GST_BIN(bin), "voice");
    pad = gst_element_get_static_pad(voice, "src");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, on_voice_buffer,
                      lc_matrix_call_media_ref(media), media_unref);
    return bin;
}

GstElement *
lc_matrix_call_picture_source_new(GstElement **appsrc)
{
    GstElement *bin = bin_new(
        "appsrc name=pictures is-live=true format=time do-timestamp=true "
        "max-buffers=2 leaky-type=downstream "
        "caps=image/jpeg,framerate=0/1 "
        "! jpegdec ! videoconvert "
        "! capsfilter caps=video/x-raw,format=I420");

    /* The bin holds it; the caller keeps the bin's lifetime. */
    *appsrc = NULL;
    if (bin != NULL)
        *appsrc = gst_bin_get_by_name(GST_BIN(bin), "pictures");
    return bin;
}

typedef struct {
    LcMatrixCallMedia   *media;
    gchar               *speaker;
    gchar               *name;
    LcMatrixCallPicture  source;
} Sink;

static void
sink_free(gpointer data)
{
    Sink *sink = data;

    lc_matrix_call_media_unref(sink->media);
    g_free(sink->speaker);
    g_free(sink->name);
    g_free(sink);
}

static GstFlowReturn
on_heard(
    GstAppSink *appsink,
    gpointer    user_data
){
    Sink *sink = user_data;
    g_autoptr(GstSample) sample = gst_app_sink_pull_sample(appsink);
    GstBuffer *buffer = sample != NULL ? gst_sample_get_buffer(sample) : NULL;
    GstMapInfo map;

    if (buffer != NULL && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        lc_matrix_call_media_hear(sink->media, sink->speaker, sink->name,
                                  (const gint16 *)map.data, map.size / 2);
        gst_buffer_unmap(buffer, &map);
    }
    return GST_FLOW_OK;
}

static GstFlowReturn
on_seen(
    GstAppSink *appsink,
    gpointer    user_data
){
    Sink *sink = user_data;
    g_autoptr(GstSample) sample = gst_app_sink_pull_sample(appsink);
    GstBuffer *buffer = sample != NULL ? gst_sample_get_buffer(sample) : NULL;
    GstMapInfo map;

    if (buffer != NULL && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        g_autoptr(GBytes) jpeg = g_bytes_new(map.data, map.size);

        gst_buffer_unmap(buffer, &map);
        lc_matrix_call_media_send_picture(sink->media, sink->source, jpeg);
    }
    return GST_FLOW_OK;
}

/* Takes @sink. */
static GstElement *
sink_bin_new(
    const gchar *description,
    GstFlowReturn (*on_sample)(GstAppSink *, gpointer),
    Sink        *sink
){
    GstElement *bin = bin_new(description);
    GstAppSinkCallbacks callbacks = { 0 };
    g_autoptr(GstElement) out = NULL;

    if (bin == NULL) {
        sink_free(sink);
        return NULL;
    }
    out = gst_bin_get_by_name(GST_BIN(bin), "out");
    callbacks.new_sample = on_sample;
    gst_app_sink_set_callbacks(GST_APP_SINK(out), &callbacks, sink,
                               sink_free);
    return bin;
}

GstElement *
lc_matrix_call_voice_sink_new(
    LcMatrixCallMedia *media,
    const gchar       *speaker,
    const gchar       *name
){
    Sink *sink = g_new0(Sink, 1);
    g_autofree gchar *description = g_strdup_printf(
        "audioconvert ! audioresample "
        "! appsink name=out sync=false caps=audio/x-raw,format=S16LE,"
        "rate=%d,channels=1,layout=interleaved", LC_MATRIX_CALL_HEARD_RATE);

    sink->media = lc_matrix_call_media_ref(media);
    sink->speaker = g_strdup(speaker);
    sink->name = g_strdup(name);
    return sink_bin_new(description, on_heard, sink);
}

/*
 * The same pictures clawtilla's own client sends (its
 * clawt-call-source.c): one a second, no side over 1280 (a face) or 1920
 * (a page: smaller, and its text cannot be read).
 */
GstElement *
lc_matrix_call_picture_sink_new(
    LcMatrixCallMedia   *media,
    LcMatrixCallPicture  source
){
    Sink *sink = g_new0(Sink, 1);
    gint side = source == LC_MATRIX_CALL_PICTURE_CAMERA ? 1280 : 1920;
    g_autofree gchar *description = g_strdup_printf(
        "queue leaky=downstream max-size-buffers=1 "
        "! videorate drop-only=true ! video/x-raw,framerate=[0/1,1/1] "
        "! videoconvert ! videoscale "
        "! video/x-raw,width=[1,%d],height=[1,%d],pixel-aspect-ratio=1/1 "
        "! videoconvert ! jpegenc quality=80 "
        "! appsink name=out sync=false max-buffers=1 drop=true", side, side);

    sink->media = lc_matrix_call_media_ref(media);
    sink->source = source;
    return sink_bin_new(description, on_seen, sink);
}

/* A track that is not for the agent goes nowhere. */
static GstElement *
nowhere(void)
{
    GstElement *sink = gst_element_factory_make("fakesink", NULL);

    if (sink != NULL)
        g_object_set(sink, "sync", FALSE, NULL);
    return sink;
}

/* ========================================================================= */
/* Who is there                                                              */
/* ========================================================================= */

/* A name for a person: what the room calls them. */
static gchar *
name_of(
    LcMatrixCall *self,
    const gchar  *user_id
){
    MatrixRoomMember *member = matrix_room_get_member(self->room, user_id);
    const gchar *name = member != NULL
        ? matrix_room_member_get_raw_display_name(member) : NULL;

    return lc_verification_escape(name != NULL && name[0] != '\0'
                                      ? name : user_id);
}

/*
 * Whether @participant is somebody whose messages the agent would take.
 * The user is the room's word for who holds the media identity
 * (matrix-glib), never the SFU's.
 */
static gboolean
is_heard(
    LcMatrixCall         *self,
    MatrixRtcParticipant *participant
){
    const gchar *user = matrix_rtc_participant_get_user_id(participant);

    return !matrix_rtc_participant_is_local(participant) && user != NULL &&
           self->may_speak(self->room, user, self->may_speak_data);
}

static GstElement *
on_track(
    MatrixRtcParticipant *participant,
    MatrixRtcMediaKind    kind,
    gpointer              user_data
){
    LcMatrixCall *self = user_data;
    GstElement *sink = NULL;
    g_autofree gchar *name = NULL;

    if (self->media == NULL || !is_heard(self, participant))
        return nowhere();
    if (kind == MATRIX_RTC_MEDIA_KIND_AUDIO) {
        name = name_of(self, matrix_rtc_participant_get_user_id(participant));
        sink = lc_matrix_call_voice_sink_new(
            self->media, matrix_rtc_participant_get_identity(participant),
            name);
    } else {
        sink = lc_matrix_call_picture_sink_new(self->media,
                                               LC_MATRIX_CALL_PICTURE_CAMERA);
    }
    return sink != NULL ? sink : nowhere();
}

static GstElement *
on_screen_track(
    MatrixRtcParticipant *participant,
    MatrixRtcMediaKind    kind,
    gpointer              user_data
){
    LcMatrixCall *self = user_data;
    GstElement *sink = NULL;

    (void)kind;
    if (self->media != NULL && is_heard(self, participant))
        sink = lc_matrix_call_picture_sink_new(self->media,
                                               LC_MATRIX_CALL_PICTURE_SCREEN);
    return sink != NULL ? sink : nowhere();
}

/*
 * Why somebody in the call is not heard, or NULL: keys go only to devices
 * the policy trusts (channels.matrix.encryption_share), and are taken only
 * from those, so with an unverified one a call connects and is silent both
 * ways.  Nothing in the call itself says so.
 */
static gchar *
why_silent(
    LcMatrixCall         *self,
    MatrixRtcParticipant *participant
){
    const gchar *user = matrix_rtc_participant_get_user_id(participant);
    const gchar *device_id = matrix_rtc_participant_get_device_id(participant);
    MatrixRtcDeviceTrust trust;
    MatrixDevice *device;
    g_autofree gchar *who = NULL;
    g_autofree gchar *which = NULL;

    if (self->machine == NULL || device_id == NULL ||
        !matrix_rtc_call_is_encrypted(self->rtc))
        return NULL;
    trust = matrix_rtc_key_exchange_get_device_trust(
        matrix_rtc_call_get_key_exchange(self->rtc));
    device = matrix_crypto_machine_get_device(self->machine, user, device_id);
    if (trust == MATRIX_RTC_DEVICE_TRUST_ANY ||
        (device != NULL && matrix_device_is_verified(device)) ||
        (device != NULL && trust == MATRIX_RTC_DEVICE_TRUST_CROSS_SIGNED &&
         matrix_device_is_signed_by_owner(device)))
        return NULL;
    who = name_of(self, user);
    which = lc_verification_escape(device_id);
    return g_strdup_printf("%s's device %s is not verified with this agent, "
                           "so neither side can hear the other. Verify it, "
                           "and the call goes on.", who, which);
}

static void
set_trouble(
    LcMatrixCall *self,
    const gchar  *trouble
){
    if (g_strcmp0(self->trouble, trouble) == 0)
        return;
    g_free(self->trouble);
    self->trouble = g_strdup(trouble);
    tell(self, "trouble", trouble != NULL ? trouble : "");
}

static gboolean
on_still_silent(gpointer user_data)
{
    LcMatrixCall *self = user_data;
    GListModel *people = matrix_rtc_call_get_participants(self->rtc);
    g_autofree gchar *why = NULL;
    guint i;

    self->trouble_id = 0;
    for (i = 0; why == NULL && i < g_list_model_get_n_items(people); i++) {
        g_autoptr(MatrixRtcParticipant) one = g_list_model_get_item(people, i);

        if (is_heard(self, one))
            why = why_silent(self, one);
    }
    set_trouble(self, why);
    return G_SOURCE_REMOVE;
}

static gboolean
on_alone(gpointer user_data)
{
    LcMatrixCall *self = user_data;

    self->alone_id = 0;
    lc_matrix_call_leave(self, self->answered ? "everybody left the call"
                                              : "nobody came to the call");
    return G_SOURCE_REMOVE;
}

/* A camera or a screen that went off: the last picture is not what is
 * there now. */
static void
say_off(
    LcMatrixCall        *self,
    LcMatrixCallPicture  source,
    gboolean            *was,
    gboolean             is
){
    if (*was && !is && self->media != NULL)
        lc_matrix_call_media_send_picture(self->media, source, NULL);
    *was = is;
}

/* What the room and the SFU say of the call, looked at afresh. */
static gboolean
on_look(gpointer user_data)
{
    LcMatrixCall *self = user_data;
    GListModel *people = matrix_rtc_call_get_participants(self->rtc);
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    gboolean camera = FALSE;
    gboolean screen = FALSE;
    gboolean silent = FALSE;
    gboolean anybody = FALSE;
    guint i;

    self->look_id = 0;
    for (i = 0; i < g_list_model_get_n_items(people); i++) {
        g_autoptr(MatrixRtcParticipant) one = g_list_model_get_item(people, i);
        g_autofree gchar *why = NULL;

        /* Somebody the agent does not listen to is not company. */
        if (!is_heard(self, one))
            continue;
        anybody = TRUE;
        camera = camera || (matrix_rtc_participant_has_video(one) &&
                            !matrix_rtc_participant_is_video_muted(one));
        screen = screen || (matrix_rtc_participant_has_screen_share(one) &&
                            !matrix_rtc_participant_is_screen_share_muted(one));
        why = why_silent(self, one);
        silent = silent || why != NULL;
        g_ptr_array_add(names, name_of(self,
            matrix_rtc_participant_get_user_id(one)));
    }
    g_ptr_array_add(names, NULL);

    if (self->media != NULL)
        lc_matrix_call_media_set_people(self->media,
                                        (const gchar *const *)names->pdata);
    say_off(self, LC_MATRIX_CALL_PICTURE_CAMERA, &self->camera_on, camera);
    say_off(self, LC_MATRIX_CALL_PICTURE_SCREEN, &self->screen_on, screen);

    if (anybody && !self->answered) {
        self->answered = TRUE;
        if (self->placed)
            tell(self, "answered", NULL);
        if (self->left)
            return G_SOURCE_REMOVE;
    }

    /* One wait at a time, begun when the last of them goes. */
    if (anybody)
        drop_timer(&self->alone_id);
    else if (self->alone_id == 0)
        self->alone_id = lc_timeout_add((self->answered ? ALONE_MS
            : self->placed ? RINGING_MS : NOBODY_MS) / haste, on_alone, self);

    if (!silent) {
        drop_timer(&self->trouble_id);
        set_trouble(self, NULL);
    } else if (self->trouble == NULL && self->trouble_id == 0) {
        self->trouble_id = lc_timeout_add(UNVERIFIED_MS / haste, on_still_silent,
                                          self);
    }
    return G_SOURCE_REMOVE;
}

/* Speakers change many times a second: one look for a burst. */
static void
look_soon(LcMatrixCall *self)
{
    if (self->look_id == 0 && self->joined && !self->left)
        self->look_id = lc_timeout_add(100, on_look, self);
}

static void
on_participant_changed(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    (void)object;
    (void)pspec;
    look_soon(user_data);
}

static void
on_people_changed(
    GListModel *people,
    guint       position,
    guint       removed,
    guint       added,
    gpointer    user_data
){
    LcMatrixCall *self = user_data;
    GHashTableIter iter;
    gpointer key;
    guint i;

    (void)position;
    (void)removed;
    (void)added;
    for (i = 0; i < g_list_model_get_n_items(people); i++) {
        g_autoptr(MatrixRtcParticipant) one = g_list_model_get_item(people, i);

        if (g_hash_table_contains(self->followed, one))
            continue;
        g_signal_connect_object(one, "notify",
                                G_CALLBACK(on_participant_changed), self, 0);
        g_hash_table_add(self->followed, g_object_ref(one));
    }
    /* The voices of those who left are not mixed for ever. */
    g_hash_table_iter_init(&iter, self->followed);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        gboolean here = FALSE;

        for (i = 0; !here && i < g_list_model_get_n_items(people); i++) {
            g_autoptr(GObject) one = g_list_model_get_item(people, i);

            here = one == key;
        }
        if (here)
            continue;
        if (self->media != NULL)
            lc_matrix_call_media_forget(self->media,
                matrix_rtc_participant_get_identity(key));
        g_signal_handlers_disconnect_by_data(key, self);
        g_hash_table_iter_remove(&iter);
    }
    look_soon(self);
}

/* Somebody was verified: they may be heard from now on. */
static void
on_devices_changed(
    MatrixCryptoMachine *machine,
    const gchar         *user_id,
    gpointer             user_data
){
    (void)machine;
    (void)user_id;
    look_soon(user_data);
}

/* ========================================================================= */
/* The agent's own pictures                                                  */
/* ========================================================================= */

static void
push_picture(
    GstElement *appsrc,
    GBytes     *jpeg
){
    GstBuffer *buffer = gst_buffer_new_wrapped_bytes(jpeg);

    /* Refused while the call is not carrying video; the next one comes. */
    gst_app_src_push_buffer(GST_APP_SRC(appsrc), buffer);
}

static void
on_agent_picture(
    LcMatrixCallPicture  source,
    GBytes              *jpeg,
    gpointer             user_data
){
    LcMatrixCall *self = user_data;

    if (source == LC_MATRIX_CALL_PICTURE_FACE) {
        if (self->face != NULL && jpeg != NULL)
            push_picture(self->face, jpeg);
        return;
    }

    if (jpeg == NULL) {
        if (self->screen != NULL)
            matrix_rtc_call_stop_screen_share(self->rtc);
        g_clear_object(&self->screen);
        return;
    }
    if (self->screen == NULL) {
        g_autoptr(GError) error = NULL;
        GstElement *bin;

        if (!self->joined)
            return;
        bin = lc_matrix_call_picture_source_new(&self->screen);
        if (bin == NULL)
            return;
        if (!matrix_rtc_call_start_screen_share(self->rtc, bin, &error)) {
            g_message("matrix-glib: the agent's screen is not shown in the "
                      "call: %s", error->message);
            g_clear_object(&self->screen);
            return;
        }
    }
    push_picture(self->screen, jpeg);
}

static void
on_media_ended(
    const gchar *reason,
    gpointer     user_data
){
    lc_matrix_call_leave(user_data, reason);
}

/* ========================================================================= */
/* In and out                                                                */
/* ========================================================================= */

static void
on_declined(
    MatrixRtcSession *session,
    const gchar      *sender,
    const gchar      *event_id,
    gpointer          user_data
){
    LcMatrixCall *self = user_data;
    g_autofree gchar *who = NULL;
    g_autofree gchar *reason = NULL;

    (void)session;
    if (self->ring == NULL || self->answered ||
        g_strcmp0(matrix_event_get_event_id(self->ring), event_id) != 0)
        return;
    who = name_of(self, sender);
    reason = g_strdup_printf("%s declined the call", who);
    lc_matrix_call_leave(self, reason);
}

/* A placed call that found nobody in it rings. */
static void
ring_them(LcMatrixCall *self)
{
    g_autoptr(GError) error = NULL;
    GListModel *memberships = matrix_rtc_session_get_memberships(
        matrix_rtc_call_get_session(self->rtc));
    const gchar *own = matrix_client_get_user_id(self->client);
    guint i;

    for (i = 0; i < g_list_model_get_n_items(memberships); i++) {
        g_autoptr(MatrixRtcMembership) one =
            g_list_model_get_item(memberships, i);

        if (g_strcmp0(matrix_rtc_membership_get_user_id(one), own) != 0)
            return;
    }
    self->ring = matrix_rtc_session_send_notification(
        matrix_rtc_call_get_session(self->rtc),
        self->ring_users[0] != NULL ? MATRIX_RTC_NOTIFICATION_KIND_RING
                                    : MATRIX_RTC_NOTIFICATION_KIND_NOTIFICATION,
        (const gchar *const *)self->ring_users, &error);
    if (self->ring == NULL) {
        lc_matrix_call_leave(self, error->message);
        return;
    }
    tell(self, "ringing", NULL);
}

static void
on_joined(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(LcMatrixCall) self = user_data;
    g_autoptr(GError) error = NULL;
    gboolean ok = matrix_rtc_call_join_finish(MATRIX_RTC_CALL(source), result,
                                              &error);

    if (self->left)
        return;
    if (!ok) {
        g_autofree gchar *reason = g_strdup_printf(
            "the call could not be joined: %s", error->message);

        lc_matrix_call_leave(self, reason);
        return;
    }
    self->joined = TRUE;
    if (self->placed)
        ring_them(self);
    else
        tell(self, "joined", NULL);
    look_soon(self);
}

/* After joining: it reconnects by itself, until it gives up. */
static void
on_rtc_state(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    LcMatrixCall *self = user_data;
    MatrixRtcCallState state = matrix_rtc_call_get_state(self->rtc);
    const GError *error;

    (void)object;
    (void)pspec;
    if (!self->joined || self->left)
        return;
    if (state == MATRIX_RTC_CALL_STATE_FAILED) {
        g_autofree gchar *reason = NULL;

        error = matrix_rtc_call_get_error(self->rtc);
        reason = g_strdup_printf("the call was lost: %s",
                                 error != NULL ? error->message
                                               : "no reason given");
        lc_matrix_call_leave(self, reason);
    } else if (state == MATRIX_RTC_CALL_STATE_ENDED) {
        lc_matrix_call_leave(self, "the call was ended by its server");
    }
}

void
lc_matrix_call_join(
    LcMatrixCall       *self,
    gboolean            video,
    const gchar *const *ring_users
){
    GListModel *people;
    GstElement *voice;
    GstElement *face = NULL;

    g_return_if_fail(LC_IS_MATRIX_CALL(self));
    g_return_if_fail(self->rtc == NULL);

    if (!gst_init_check(NULL, NULL, NULL)) {
        lc_matrix_call_leave(self, "GStreamer could not be started");
        return;
    }
    self->placed = ring_users != NULL;
    self->ring_users = g_strdupv((gchar **)ring_users);
    self->rtc = matrix_rtc_call_new(self->client, self->room, self->machine);

    /*
     * Given even though nothing may open them yet: without a source of
     * ours matrix-glib would open this machine's microphone and camera.
     */
    voice = lc_matrix_call_voice_source_new(self->media);
    if (video)
        face = lc_matrix_call_picture_source_new(&self->face);
    if (voice == NULL || (video && face == NULL)) {
        if (voice != NULL)
            gst_object_unref(gst_object_ref_sink(voice));
        if (face != NULL)
            gst_object_unref(gst_object_ref_sink(face));
        lc_matrix_call_leave(self, "a GStreamer element that calls need is "
                                   "not installed; the log names it");
        return;
    }
    matrix_rtc_call_set_audio_source(self->rtc, voice);
    if (face != NULL)
        matrix_rtc_call_set_video_source(self->rtc, face);
    matrix_rtc_call_set_sink_factory(self->rtc, on_track, self, NULL);
    matrix_rtc_call_set_screen_share_sink_factory(self->rtc, on_screen_track,
                                                  self, NULL);

    people = matrix_rtc_call_get_participants(self->rtc);
    g_signal_connect_object(people, "items-changed",
                            G_CALLBACK(on_people_changed), self, 0);
    if (self->machine != NULL)
        g_signal_connect_object(self->machine, "devices-changed",
                                G_CALLBACK(on_devices_changed), self, 0);
    g_signal_connect_object(self->rtc, "notify::state",
                            G_CALLBACK(on_rtc_state), self, 0);
    g_signal_connect_object(matrix_rtc_call_get_session(self->rtc), "declined",
                            G_CALLBACK(on_declined), self, 0);
    /* A voice call is answered with a voice, a video call with a face too. */
    matrix_rtc_call_join_async(self->rtc,
                               video ? MATRIX_RTC_CALL_INTENT_VIDEO
                                     : MATRIX_RTC_CALL_INTENT_AUDIO,
                               NULL, on_joined, g_object_ref(self));
}

void
lc_matrix_call_open_media(
    LcMatrixCall *self,
    const gchar  *socket_path,
    const gchar  *token
){
    g_return_if_fail(LC_IS_MATRIX_CALL(self));

    if (!self->left)
        lc_matrix_call_media_open(self->media, socket_path, self->id, token);
}

static void
on_rtc_left(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GError) error = NULL;

    (void)user_data;
    /* The server takes the membership away by itself a little later. */
    if (!matrix_rtc_call_leave_finish(MATRIX_RTC_CALL(source), result, &error))
        g_message("matrix-glib: leaving a call: %s", error->message);
}

void
lc_matrix_call_leave(
    LcMatrixCall *self,
    const gchar  *reason
){
    g_autoptr(LcMatrixCall) alive = NULL;
    g_autofree gchar *why = NULL;

    g_return_if_fail(LC_IS_MATRIX_CALL(self));

    if (self->left)
        return;
    alive = g_object_ref(self);
    why = g_strdup(reason != NULL ? reason : "the call ended");
    self->left = TRUE;
    drop_timer(&self->alone_id);
    drop_timer(&self->trouble_id);
    drop_timer(&self->look_id);
    lc_matrix_call_media_close(self->media, why);
    if (self->rtc != NULL) {
        /* Its factories point at us, and its pipeline ends on its own time. */
        matrix_rtc_call_set_sink_factory(self->rtc, NULL, NULL, NULL);
        matrix_rtc_call_set_screen_share_sink_factory(self->rtc, NULL, NULL,
                                                      NULL);
        matrix_rtc_call_leave_async(self->rtc, NULL, on_rtc_left, NULL);
    }
    tell(self, "left", why);
}

const gchar *
lc_matrix_call_get_id(LcMatrixCall *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CALL(self), NULL);
    return self->id;
}

MatrixRoom *
lc_matrix_call_get_room(LcMatrixCall *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CALL(self), NULL);
    return self->room;
}

static void
lc_matrix_call_dispose(GObject *object)
{
    LcMatrixCall *self = LC_MATRIX_CALL(object);

    lc_matrix_call_leave(self, "the agent stopped");
    g_clear_object(&self->ring);
    g_clear_object(&self->face);
    g_clear_object(&self->screen);
    g_clear_pointer(&self->followed, g_hash_table_unref);
    g_clear_object(&self->rtc);
    g_clear_object(&self->machine);
    g_clear_object(&self->room);
    g_clear_object(&self->client);
    G_OBJECT_CLASS(lc_matrix_call_parent_class)->dispose(object);
}

static void
lc_matrix_call_finalize(GObject *object)
{
    LcMatrixCall *self = LC_MATRIX_CALL(object);

    g_clear_pointer(&self->media, lc_matrix_call_media_unref);
    g_strfreev(self->ring_users);
    g_free(self->trouble);
    g_free(self->id);
    G_OBJECT_CLASS(lc_matrix_call_parent_class)->finalize(object);
}

static void
lc_matrix_call_class_init(LcMatrixCallClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_matrix_call_dispose;
    object_class->finalize = lc_matrix_call_finalize;
    signals[SIGNAL_STATE] = g_signal_new(
        "state", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
        NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
}

static void
lc_matrix_call_init(LcMatrixCall *self)
{
    self->followed = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
}

LcMatrixCall *
lc_matrix_call_new(
    const gchar          *id,
    MatrixClient         *client,
    MatrixRoom           *room,
    MatrixCryptoMachine  *machine,
    LcMatrixCallMaySpeak  may_speak,
    gpointer              user_data
){
    static const LcMatrixCallMediaFuncs funcs = { on_media_ended,
                                                  on_agent_picture };
    LcMatrixCall *self = g_object_new(LC_TYPE_MATRIX_CALL, NULL);

    self->id = g_strdup(id);
    self->client = g_object_ref(client);
    self->room = g_object_ref(room);
    self->machine = machine != NULL ? g_object_ref(machine) : NULL;
    self->may_speak = may_speak;
    self->may_speak_data = user_data;
    self->media = lc_matrix_call_media_new(&funcs, self);
    return self;
}
