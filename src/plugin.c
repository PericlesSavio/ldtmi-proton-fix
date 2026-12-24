/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Péricles S.
 *
 * Replacement for AVProVideoWinRT.dll (AVPro Video 3.0.0 native plugin interface).
 *
 * The original plays HLS through Windows.Media.Streaming.Adaptive, which Wine and Proton do not have.
 * This one exports the same functions and plays with FFmpeg, Direct3D 11 and WASAPI.
 *
 * Threads: the game calls the exports from its main thread; Unity calls on_render_event from its render
 * thread; each open media ("session") has a worker (demux + decode) and an audio thread of its own.
 * Lock order: g_lock, then Session.lock. No lock is held while waiting for a thread to end.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ctype.h>
#include <process.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#define EXPORT __declspec(dllexport)

enum { TRACK_VIDEO, TRACK_AUDIO, TRACK_TEXT, TRACK_TYPES };
enum { ST_NONE, ST_OPENING, ST_BUFFERING, ST_PLAYING, ST_PAUSED, ST_SEEKING = 32 };
enum { ERR_NONE = 0, ERR_LOAD = 100, ERR_DECODE = 200 };

#define MAX_AUDIO 16
#define FRAMES 5           /* decoded pictures kept ready */
#define PACKETS_READY 40   /* packets kept ready per stream */
#define PACKETS_MAX_BYTES (96 << 20)
#define AUDIO_AHEAD 0.40   /* seconds of decoded sound kept ready */
#define DEVICE_AHEAD 0.08  /* seconds of sound handed to the device */

/* ---- log: only when LDTMI_LOG names a file ---- */

static void logf_(const char *fmt, ...) {
    static FILE *f;
    static LONG tried;
    if (!InterlockedExchange(&tried, 1)) {
        wchar_t p[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"LDTMI_LOG", p, MAX_PATH);
        if (n && n < MAX_PATH) f = _wfopen(p, L"a");
    }
    if (!f) return;
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(f, "[%lu %04lx] %s\n", GetTickCount(), GetCurrentThreadId(), line);
    fflush(f);
}

static double now(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)freq.QuadPart;
}

/* ---- session: one open media ---- */

typedef struct { AVPacket **v; int n, cap; int64_t bytes; } PacketQueue;
typedef struct { uint8_t *data; int w, h; double pts; } Frame;

typedef struct Session {
    SRWLOCK lock;
    CONDITION_VARIABLE wake;          /* wakes the worker */
    volatile LONG quit;
    HANDLE worker, audio;
    char *url;
    uint8_t key[64];
    int key_len;

    /* written by the worker before `opened`, constant afterwards */
    double duration, fps;
    int width, height;
    int64_t bitrate;
    int video_stream, audio_count;
    struct { int stream; wchar_t name[128], lang[16]; int channels, rate; int64_t bitrate; } tracks[MAX_AUDIO];

    /* protected by lock */
    bool opened, ended, playing, looping, muted, seeking, preroll, seek_request, tracks_changed;
    int error, active_audio;
    double seek_target, seek_floor;
    float volume, balance, rate;
    double clock_base, clock_time;    /* media time at a moment of the system clock */
    bool clock_running;
    Frame frames[FRAMES];
    int frame_first, frame_count;
    bool show_now;                    /* show the next picture without waiting for its time */
    float *ring;                      /* stereo, device rate */
    int ring_cap, ring_first, ring_count, out_rate;
    double ring_end;                  /* media time of the end of the ring */
    unsigned flush_serial;            /* tells the audio thread to drop what the device holds */
    bool audio_failed;

    /* worker only */
    AVFormatContext *fmt;
    AVCodecContext *vdec, *adec;
    PacketQueue vq, aq;
    struct SwsContext *sws;
    int sws_w, sws_h, sws_fmt;
    AVFilterGraph *graph;
    AVFilterContext *gsrc, *gsink;
    int g_rate, g_format, g_channels;
    double next_vpts, video_end;
    bool demux_eof, v_draining, a_draining, v_done, a_done, a_started;
    int (*default_close)(AVFormatContext *, AVIOContext *);
} Session;

static double clock_get(const Session *s) {
    double t = s->clock_base;
    if (s->clock_running) t += (now() - s->clock_time) * s->rate;
    if (s->duration > 0 && t > s->duration) t = s->duration;
    return t < 0 ? 0 : t;
}

static void clock_set(Session *s, double t) { s->clock_base = t; s->clock_time = now(); }

/* Call after changing anything that decides whether the media advances. */
static void clock_update(Session *s) {
    bool run = s->opened && s->playing && !s->seeking && !s->ended && s->rate > 0;
    if (run == s->clock_running) return;
    clock_set(s, clock_get(s));
    s->clock_running = run;
}

static void request_seek(Session *s, double t) {
    if (t < 0) t = 0;
    if (s->duration > 0 && t > s->duration) t = s->duration;
    s->seek_target = t;
    s->seek_request = s->seeking = true;
    s->ended = false;
    clock_update(s);
    clock_set(s, t);
    WakeAllConditionVariable(&s->wake);
}

/* ---- packets ---- */

static bool pq_push(PacketQueue *q, AVPacket *p) {
    if (q->n == q->cap) {
        int cap = q->cap ? q->cap * 2 : 64;
        AVPacket **v = realloc(q->v, cap * sizeof *v);
        if (!v) return false;
        q->v = v;
        q->cap = cap;
    }
    q->v[q->n++] = p;
    q->bytes += p->size;
    return true;
}

static void pq_drop_first(PacketQueue *q) {
    q->bytes -= q->v[0]->size;
    av_packet_free(&q->v[0]);
    memmove(q->v, q->v + 1, --q->n * sizeof *q->v);
}

static void pq_clear(PacketQueue *q) {
    for (int i = 0; i < q->n; i++) av_packet_free(&q->v[i]);
    q->n = 0;
    q->bytes = 0;
}

/* ---- opening: the game hands the key over with SetNextAuthData; the playlists only name it ---- */

typedef struct { uint8_t data[64]; int len, pos; } KeyReader;

static int key_read(void *opaque, uint8_t *buf, int size) {
    KeyReader *k = opaque;
    int n = k->len - k->pos;
    if (n <= 0) return AVERROR_EOF;
    if (n > size) n = size;
    memcpy(buf, k->data + k->pos, n);
    k->pos += n;
    return n;
}

static bool is_key_url(const char *url) {
    size_t n = strlen(url);
    return strncmp(url, "crypto", 6) && n > 4 && (!_stricmp(url + n - 4, ".key") || !_stricmp(url + n - 4, ".bin"));
}

static int io_open(AVFormatContext *f, AVIOContext **pb, const char *url, int flags, AVDictionary **opts) {
    Session *s = f->opaque;
    if (s->key_len && is_key_url(url)) {
        KeyReader *k = av_mallocz(sizeof *k);
        uint8_t *buf = av_malloc(64);
        if (k && buf) {
            memcpy(k->data, s->key, s->key_len);
            k->len = s->key_len;
            *pb = avio_alloc_context(buf, 64, 0, k, key_read, NULL, NULL);
            if (*pb) return 0;
        }
        av_free(k);
        av_free(buf);
        return AVERROR(ENOMEM);
    }
    return avio_open2(pb, url, flags, &f->interrupt_callback, opts);
}

static int io_close(AVFormatContext *f, AVIOContext *pb) {
    Session *s = f->opaque;
    if (pb && pb->read_packet == key_read) {
        av_free(pb->opaque);
        av_freep(&pb->buffer);
        avio_context_free(&pb);
        return 0;
    }
    return s->default_close(f, pb);
}

static int interrupted(void *opaque) { return ((Session *)opaque)->quit != 0; }

static void to_wide(wchar_t *dst, int cap, const char *src) {
    if (!MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, cap)) dst[cap - 1] = 0;
}

static AVCodecContext *open_decoder(AVStream *st, int threads) {
    const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext *d = c ? avcodec_alloc_context3(c) : NULL;
    if (!d) return NULL;
    avcodec_parameters_to_context(d, st->codecpar);
    d->pkt_timebase = st->time_base;
    d->thread_count = threads;
    if (avcodec_open2(d, c, NULL) < 0) avcodec_free_context(&d);
    return d;
}

static void select_audio(Session *s, int track) {
    for (int i = 0; i < s->audio_count; i++)
        s->fmt->streams[s->tracks[i].stream]->discard = i == track ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    avcodec_free_context(&s->adec);
    if (track >= 0) s->adec = open_decoder(s->fmt->streams[s->tracks[track].stream], 1);
}

static bool open_media(Session *s) {
    s->fmt = avformat_alloc_context();
    if (!s->fmt) return false;
    s->fmt->opaque = s;
    s->fmt->interrupt_callback = (AVIOInterruptCB){interrupted, s};
    s->default_close = s->fmt->io_close2;
    s->fmt->io_open = io_open;
    s->fmt->io_close2 = io_close;

    AVDictionary *o = NULL;
    size_t n = strlen(s->url);
    if (n > 5 && !_stricmp(s->url + n - 5, ".m3u8")) {
        av_dict_set(&o, "allowed_extensions", "ALL", 0);
        av_dict_set(&o, "extension_picky", "0", 0);
        av_dict_set(&o, "protocol_whitelist", "file,crypto,data", 0);
    }
    int r = avformat_open_input(&s->fmt, s->url, NULL, &o);
    av_dict_free(&o);
    if (r >= 0) r = avformat_find_stream_info(s->fmt, NULL);
    if (r < 0) {
        logf_("open failed: %s: %s", s->url, av_err2str(r));
        return false;
    }

    s->video_stream = av_find_best_stream(s->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    for (unsigned i = 0; i < s->fmt->nb_streams; i++) {
        AVStream *st = s->fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && s->audio_count < MAX_AUDIO) {
            int k = s->audio_count++;
            /* the HLS reader keeps the NAME of a rendition in "comment" */
            AVDictionaryEntry *e = av_dict_get(st->metadata, "comment", NULL, 0);
            if (!e) e = av_dict_get(st->metadata, "title", NULL, 0);
            if (e) to_wide(s->tracks[k].name, 128, e->value);
            if ((e = av_dict_get(st->metadata, "language", NULL, 0))) to_wide(s->tracks[k].lang, 16, e->value);
            s->tracks[k].stream = i;
            s->tracks[k].channels = st->codecpar->ch_layout.nb_channels;
            s->tracks[k].rate = st->codecpar->sample_rate;
            s->tracks[k].bitrate = st->codecpar->bit_rate;
        } else if ((int)i != s->video_stream) {
            st->discard = AVDISCARD_ALL;
        }
    }
    if (s->video_stream >= 0) {
        AVStream *st = s->fmt->streams[s->video_stream];
        s->vdec = open_decoder(st, 0);
        if (!s->vdec) return false;
        s->width = st->codecpar->width;
        s->height = st->codecpar->height;
        AVRational fr = av_guess_frame_rate(s->fmt, st, NULL);
        s->fps = fr.num && fr.den ? av_q2d(fr) : 30;
        s->bitrate = st->codecpar->bit_rate;
    }
    if (s->video_stream < 0 && !s->audio_count) return false;
    select_audio(s, s->audio_count ? 0 : -1);
    double d = s->fmt->duration > 0 ? s->fmt->duration / (double)AV_TIME_BASE : 0;

    AcquireSRWLockExclusive(&s->lock);
    s->duration = d;
    s->active_audio = s->audio_count ? 0 : -1;
    s->opened = s->tracks_changed = s->show_now = true;
    if (!s->seek_request) s->seek_target = 0;
    s->seeking = s->preroll = true;   /* the first pictures are waited for as after a seek */
    ReleaseSRWLockExclusive(&s->lock);
    logf_("opened %s: %dx%d %.2f fps, %.2f s, %d audio tracks", s->url, s->width, s->height, s->fps, d,
          s->audio_count);
    return true;
}

/* ---- decoding ---- */

static double media_time(Session *s, int64_t ts, AVRational tb) {
    double t = ts * av_q2d(tb);
    if (s->fmt->start_time != AV_NOPTS_VALUE) t -= s->fmt->start_time / (double)AV_TIME_BASE;
    return t;
}

/* Gets one decoded frame, feeding packets as needed. 1: frame, 0: needs more packets, -1: finished. */
static int decode(AVCodecContext *d, PacketQueue *q, bool eof, bool *draining, AVFrame *f) {
    for (;;) {
        int r = avcodec_receive_frame(d, f);
        if (r >= 0) return 1;
        if (r == AVERROR_EOF) return -1;
        if (r != AVERROR(EAGAIN)) logf_("decode: %s", av_err2str(r));
        if (q->n) {
            r = avcodec_send_packet(d, q->v[0]);
            if (r != AVERROR(EAGAIN)) pq_drop_first(q);
            /* a damaged packet is skipped, as players do */
        } else if (eof && !*draining) {
            avcodec_send_packet(d, NULL);
            *draining = true;
        } else {
            return *draining ? -1 : 0;
        }
    }
}

static bool convert(Session *s, AVFrame *f, Frame *out) {
    if (!s->sws || s->sws_w != f->width || s->sws_h != f->height || s->sws_fmt != f->format) {
        sws_freeContext(s->sws);
        s->sws = sws_getContext(f->width, f->height, f->format, f->width, f->height, AV_PIX_FMT_BGRA, SWS_BILINEAR,
                                NULL, NULL, NULL);
        if (!s->sws) return false;
        s->sws_w = f->width, s->sws_h = f->height, s->sws_fmt = f->format;
        bool hd = f->colorspace == AVCOL_SPC_BT709 || (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height >= 720);
        const int *m = sws_getCoefficients(hd ? SWS_CS_ITU709 : SWS_CS_ITU601);
        sws_setColorspaceDetails(s->sws, m, f->color_range == AVCOL_RANGE_JPEG, m, 1, 0, 1 << 16, 1 << 16);
    }
    if (!out->data || out->w != f->width || out->h != f->height) {
        av_free(out->data);
        out->data = av_malloc((size_t)f->width * f->height * 4 + 64);
        if (!out->data) return false;
        out->w = f->width, out->h = f->height;
    }
    uint8_t *dst[4] = {out->data};
    int stride[4] = {f->width * 4};
    return sws_scale(s->sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height, dst, stride) > 0;
}

static bool video_step(Session *s, AVFrame *f) {
    AcquireSRWLockShared(&s->lock);
    bool room = s->frame_count < FRAMES - 1;   /* one slot may be in use by the render thread */
    int slot = (s->frame_first + s->frame_count) % FRAMES;
    ReleaseSRWLockShared(&s->lock);
    if (!room || s->v_done) return false;
    int r = decode(s->vdec, &s->vq, s->demux_eof, &s->v_draining, f);
    if (r < 0) s->v_done = true;
    if (r <= 0) return r < 0;
    double step = 1 / s->fps;
    double t = f->best_effort_timestamp == AV_NOPTS_VALUE
                   ? s->next_vpts
                   : media_time(s, f->best_effort_timestamp, s->fmt->streams[s->video_stream]->time_base);
    s->next_vpts = s->video_end = t + step;
    /* after a seek, decoding restarts at the key frame before the target */
    if (t + step * 0.5 >= s->seek_floor || (s->duration > 0 && t + 2 * step >= s->duration)) {
        if (convert(s, f, &s->frames[slot])) {
            s->frames[slot].pts = t;
            AcquireSRWLockExclusive(&s->lock);
            s->frame_count++;
            ReleaseSRWLockExclusive(&s->lock);
        }
    }
    av_frame_unref(f);
    return true;
}

static bool make_graph(Session *s, const AVFrame *f, float rate) {
    char args[256], layout[64], chain[128];
    avfilter_graph_free(&s->graph);
    s->graph = avfilter_graph_alloc();
    if (!s->graph) return false;
    av_channel_layout_describe(&f->ch_layout, layout, sizeof layout);
    snprintf(args, sizeof args, "sample_rate=%d:sample_fmt=%s:channel_layout=%s:time_base=1/%d", f->sample_rate,
             av_get_sample_fmt_name(f->format), layout, f->sample_rate);
    if (rate > 0.99f && rate < 1.01f) chain[0] = 0;
    else snprintf(chain, sizeof chain, "atempo=%.4f,", rate < 0.5f ? 0.5f : rate);
    strcat(chain, "aresample");
    AVFilterInOut *in = NULL, *out = NULL;
    char full[256];
    snprintf(full, sizeof full, "%s=%d,aformat=sample_fmts=flt:channel_layouts=stereo", chain, s->out_rate);
    bool ok = avfilter_graph_create_filter(&s->gsrc, avfilter_get_by_name("abuffer"), "in", args, NULL, s->graph) >= 0 &&
              avfilter_graph_create_filter(&s->gsink, avfilter_get_by_name("abuffersink"), "out", NULL, NULL, s->graph) >= 0;
    if (ok) {
        out = avfilter_inout_alloc();
        in = avfilter_inout_alloc();
        ok = out && in;
    }
    if (ok) {
        *out = (AVFilterInOut){av_strdup("in"), s->gsrc, 0, NULL};
        *in = (AVFilterInOut){av_strdup("out"), s->gsink, 0, NULL};
        ok = avfilter_graph_parse_ptr(s->graph, full, &in, &out, NULL) >= 0 && avfilter_graph_config(s->graph, NULL) >= 0;
    }
    avfilter_inout_free(&in);
    avfilter_inout_free(&out);
    if (!ok) {
        logf_("audio filter failed: %s", full);
        avfilter_graph_free(&s->graph);
    }
    s->g_rate = f->sample_rate, s->g_format = f->format, s->g_channels = f->ch_layout.nb_channels;
    return ok;
}

static void ring_push(Session *s, const float *p, int n, float rate) {
    AcquireSRWLockExclusive(&s->lock);
    for (int i = 0; i < n && s->ring_count < s->ring_cap; i++) {
        int at = (s->ring_first + s->ring_count++) % s->ring_cap;
        s->ring[at * 2] = p[i * 2];
        s->ring[at * 2 + 1] = p[i * 2 + 1];
    }
    s->ring_end += n * (double)rate / s->out_rate;
    ReleaseSRWLockExclusive(&s->lock);
}

static bool audio_step(Session *s, AVFrame *f) {
    AcquireSRWLockShared(&s->lock);
    bool room = s->ring_count < s->out_rate * AUDIO_AHEAD && s->out_rate;
    bool failed = s->audio_failed;
    float rate = s->rate > 0 ? s->rate : 1;
    ReleaseSRWLockShared(&s->lock);
    if (failed) { s->a_done = true; pq_clear(&s->aq); return false; }
    if (!room || s->a_done) return false;
    int r = decode(s->adec, &s->aq, s->demux_eof, &s->a_draining, f);
    if (r == 0) return false;
    if (r < 0) {
        s->a_done = true;
        if (!s->graph || av_buffersrc_add_frame(s->gsrc, NULL) < 0) return true;
    } else {
        AVRational tb = s->adec->pkt_timebase;
        double t = f->best_effort_timestamp == AV_NOPTS_VALUE ? s->seek_floor : media_time(s, f->best_effort_timestamp, tb);
        if (!s->a_started) {
            if (t + (double)f->nb_samples / f->sample_rate <= s->seek_floor) { av_frame_unref(f); return true; }
            s->a_started = true;
            AcquireSRWLockExclusive(&s->lock);
            s->ring_end = t;
            ReleaseSRWLockExclusive(&s->lock);
        }
        if (!s->graph || s->g_rate != f->sample_rate || s->g_format != f->format ||
            s->g_channels != f->ch_layout.nb_channels) {
            if (!make_graph(s, f, rate)) { s->a_done = true; av_frame_unref(f); return false; }
        }
        f->pts = AV_NOPTS_VALUE;
        if (av_buffersrc_add_frame(s->gsrc, f) < 0) { av_frame_unref(f); return true; }
    }
    while (av_buffersink_get_frame(s->gsink, f) >= 0) {
        ring_push(s, (const float *)f->data[0], f->nb_samples, rate);
        av_frame_unref(f);
    }
    return true;
}

static void do_seek(Session *s) {
    AcquireSRWLockExclusive(&s->lock);
    double t = s->seek_target;
    int track = s->active_audio;
    s->seek_request = false;
    s->preroll = true;
    s->frame_count = 0;
    s->ring_count = 0;
    s->flush_serial++;
    ReleaseSRWLockExclusive(&s->lock);

    select_audio(s, track);
    pq_clear(&s->vq);
    pq_clear(&s->aq);
    int64_t ts = (int64_t)(t * AV_TIME_BASE);
    if (s->fmt->start_time != AV_NOPTS_VALUE) ts += s->fmt->start_time;
    int r = av_seek_frame(s->fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
    if (r < 0) logf_("seek to %.3f: %s", t, av_err2str(r));
    if (s->vdec) avcodec_flush_buffers(s->vdec);
    avfilter_graph_free(&s->graph);
    s->demux_eof = s->v_draining = s->a_draining = s->a_started = false;
    s->v_done = !s->vdec;
    s->a_done = !s->adec;
    s->seek_floor = s->next_vpts = t;
}

/* Ends the wait after a seek, and notices the end of the media. Returns true when something changed. */
static bool progress(Session *s) {
    bool changed = false;
    AcquireSRWLockExclusive(&s->lock);
    if (!s->seek_request) {
        if (s->preroll && (s->frame_count || s->v_done) && (s->ring_count > s->out_rate / 10 || s->a_done)) {
            s->preroll = s->seeking = false;
            s->show_now = true;
            clock_set(s, s->seek_target);
            clock_update(s);
            changed = true;
        } else if (!s->preroll && !s->ended) {
            /* pictures may be stamped past the stated duration, so reaching it is enough */
            bool drained = s->v_done && s->a_done && !s->frame_count && !s->ring_count;
            double t = clock_get(s);
            if ((s->duration > 0 && t >= s->duration) || (drained && t >= s->video_end)) {
                if (s->looping && s->duration > 0) {
                    request_seek(s, 0);
                } else {
                    s->ended = true;
                    clock_update(s);
                    clock_set(s, s->duration);
                }
                changed = true;
            }
        }
    }
    ReleaseSRWLockExclusive(&s->lock);
    return changed;
}

static bool read_step(Session *s, AVPacket **p) {
    bool want = (s->vdec && s->vq.n < PACKETS_READY) || (s->adec && s->aq.n < PACKETS_READY);
    if (s->demux_eof || !want || s->vq.bytes + s->aq.bytes > PACKETS_MAX_BYTES) return false;
    if (!*p && !(*p = av_packet_alloc())) return false;
    int r = av_read_frame(s->fmt, *p);
    if (r == AVERROR(EAGAIN)) return false;
    if (r < 0) {
        if (r != AVERROR_EOF) logf_("read: %s", av_err2str(r));
        s->demux_eof = true;
        return true;
    }
    int track = s->active_audio;
    PacketQueue *q = NULL;
    if (s->vdec && (*p)->stream_index == s->video_stream) q = &s->vq;
    else if (s->adec && track >= 0 && (*p)->stream_index == s->tracks[track].stream) q = &s->aq;
    if (q && pq_push(q, *p)) *p = NULL;
    else av_packet_unref(*p);
    return true;
}

static unsigned __stdcall audio_main(void *arg);

static unsigned __stdcall worker_main(void *arg) {
    Session *s = arg;
    AVPacket *pkt = NULL;
    AVFrame *f = av_frame_alloc();
    if (!f || !open_media(s)) {
        AcquireSRWLockExclusive(&s->lock);
        s->error = ERR_LOAD;
        ReleaseSRWLockExclusive(&s->lock);
        while (!s->quit) Sleep(10);   /* the player still uses the session until it closes it */
    } else {
        s->v_done = !s->vdec;
        s->a_done = !s->adec;
        if (s->audio_count) s->audio = (HANDLE)_beginthreadex(NULL, 0, audio_main, s, 0, NULL);
        if (s->audio_count && !s->audio) s->audio_failed = true;
        while (!s->quit) {
            AcquireSRWLockShared(&s->lock);
            bool seek = s->seek_request;
            ReleaseSRWLockShared(&s->lock);
            if (seek) do_seek(s);
            bool busy = false;
            if (s->adec) busy |= audio_step(s, f);
            if (s->vdec) busy |= video_step(s, f);
            busy |= read_step(s, &pkt);
            busy |= progress(s);
            if (!busy) {
                AcquireSRWLockExclusive(&s->lock);
                if (!s->quit && !s->seek_request) SleepConditionVariableSRW(&s->wake, &s->lock, 5, 0);
                ReleaseSRWLockExclusive(&s->lock);
            }
        }
    }
    if (s->audio) {
        WaitForSingleObject(s->audio, INFINITE);
        CloseHandle(s->audio);
    }
    /* The player let go of the session before `quit`, so the worker is the last owner. */
    av_packet_free(&pkt);
    av_frame_free(&f);
    pq_clear(&s->vq);
    pq_clear(&s->aq);
    free(s->vq.v);
    free(s->aq.v);
    avfilter_graph_free(&s->graph);
    sws_freeContext(s->sws);
    avcodec_free_context(&s->vdec);
    avcodec_free_context(&s->adec);
    if (s->fmt) avformat_close_input(&s->fmt);
    for (int i = 0; i < FRAMES; i++) av_free(s->frames[i].data);
    free(s->ring);
    free(s->url);
    SecureZeroMemory(s->key, sizeof s->key);
    free(s);
    return 0;
}

/* ---- sound output ---- */

static unsigned __stdcall audio_main(void *arg) {
    Session *s = arg;
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *ac = NULL;
    IAudioRenderClient *rc = NULL;
    WAVEFORMATEX *mix = NULL;
    UINT32 size = 0;
    bool co = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetMixFormat(ac, &mix);
    int rate = SUCCEEDED(hr) ? (int)mix->nSamplesPerSec : 48000;
    if (SUCCEEDED(hr)) {
        WAVEFORMATEX w = {WAVE_FORMAT_IEEE_FLOAT, 2, rate, rate * 8, 8, 32, 0};
        hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     2000000, 0, &w, NULL);
    }
    if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(ac, &size);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &IID_IAudioRenderClient, (void **)&rc);

    AcquireSRWLockExclusive(&s->lock);
    if (SUCCEEDED(hr)) {
        s->ring_cap = rate * 4;   /* room for a full step of the slowest speed */
        s->ring = calloc(s->ring_cap, 2 * sizeof(float));
        if (s->ring) s->out_rate = rate;
        else hr = E_OUTOFMEMORY;
    }
    if (FAILED(hr)) s->audio_failed = true;
    ReleaseSRWLockExclusive(&s->lock);
    if (FAILED(hr)) logf_("no sound device: %08lx", hr);

    bool started = false;
    unsigned serial = 0;
    float gl = 0, gr = 0;
    while (SUCCEEDED(hr) && !s->quit) {
        AcquireSRWLockShared(&s->lock);
        bool run = s->clock_running;
        bool flush = serial != s->flush_serial;
        serial = s->flush_serial;
        ReleaseSRWLockShared(&s->lock);
        if (started && (!run || flush)) { IAudioClient_Stop(ac); started = false; }
        if (flush) IAudioClient_Reset(ac);
        if (run) {
            UINT32 pad = 0;
            hr = IAudioClient_GetCurrentPadding(ac, &pad);
            if (FAILED(hr)) break;
            UINT32 goal = (UINT32)(rate * DEVICE_AHEAD);
            if (goal > size) goal = size;
            AcquireSRWLockExclusive(&s->lock);
            int n = goal > pad ? (int)(goal - pad) : 0;
            if (n > s->ring_count) n = s->ring_count;
            BYTE *out;
            if (serial == s->flush_serial && n > 0 && SUCCEEDED(IAudioRenderClient_GetBuffer(rc, n, &out))) {
                float v = s->muted ? 0 : s->volume;
                float tl = v * (s->balance > 0 ? 1 - s->balance : 1), tr = v * (s->balance < 0 ? 1 + s->balance : 1);
                float dl = (tl - gl) / n, dr = (tr - gr) / n;   /* ramp, so volume changes do not click */
                for (int i = 0; i < n; i++) {
                    const float *p = s->ring + s->ring_first * 2;
                    ((float *)out)[i * 2] = p[0] * (gl += dl);
                    ((float *)out)[i * 2 + 1] = p[1] * (gr += dr);
                    s->ring_first = (s->ring_first + 1) % s->ring_cap;
                }
                s->ring_count -= n;
                gl = tl, gr = tr;
                IAudioRenderClient_ReleaseBuffer(rc, n, 0);
                pad += n;
            }
            if (started && pad && s->clock_running && serial == s->flush_serial) {
                /* follow the sound: small differences slowly, large ones at once */
                double heard = s->ring_end - (s->ring_count + (double)pad) / rate * s->rate;
                double have = clock_get(s), diff = heard - have;
                clock_set(s, diff > 0.1 || diff < -0.1 ? heard : have + diff * 0.05);
            }
            ReleaseSRWLockExclusive(&s->lock);
            WakeAllConditionVariable(&s->wake);
            if (!started && pad) started = SUCCEEDED(IAudioClient_Start(ac));
        }
        Sleep(run ? 10 : 5);
    }
    if (FAILED(hr)) {
        AcquireSRWLockExclusive(&s->lock);
        s->audio_failed = true;       /* e.g. the device went away: the picture goes on */
        s->ring_count = 0;
        ReleaseSRWLockExclusive(&s->lock);
    }
    if (started) IAudioClient_Stop(ac);
    if (rc) IAudioRenderClient_Release(rc);
    if (ac) IAudioClient_Release(ac);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    CoTaskMemFree(mix);
    if (co) CoUninitialize();
    return 0;
}

/* ---- player ---- */

typedef struct Player {
    struct Player *next;
    Session *s;
    uint8_t key[64];
    int key_len;
    float volume, balance, rate;
    bool muted, looping, playing;
    bool pending[TRACK_TYPES], changed[TRACK_TYPES];
    /* protected by g_lock, used by the render thread */
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    int w, h;
    uint64_t stamp;                   /* 0: nothing shown yet for this media */
} Player;

static SRWLOCK g_lock = SRWLOCK_INIT;
static Player *g_players;
static uint64_t g_stamp;
static ID3D11Device *g_device;
static struct { IUnknown *tex, *srv; int age; } g_trash[64];

/* Unity may still hold commands that use an old texture, so it is released some frames later. */
static void trash(ID3D11Texture2D *t, ID3D11ShaderResourceView *v) {
    if (!t && !v) return;
    for (int i = 0; i < 64; i++)
        if (!g_trash[i].tex && !g_trash[i].srv) {
            g_trash[i].tex = (IUnknown *)t;
            g_trash[i].srv = (IUnknown *)v;
            g_trash[i].age = 0;
            return;
        }
    logf_("texture list full");
}

static void upload(Player *p, const Frame *f, ID3D11DeviceContext *ctx) {
    if (!p->tex || p->w != f->w || p->h != f->h) {
        trash(p->tex, p->srv);
        p->tex = NULL;
        p->srv = NULL;
        D3D11_TEXTURE2D_DESC d = {f->w, f->h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_SHADER_RESOURCE, 0, 0};
        HRESULT hr = ID3D11Device_CreateTexture2D(g_device, &d, NULL, &p->tex);
        if (SUCCEEDED(hr))
            hr = ID3D11Device_CreateShaderResourceView(g_device, (ID3D11Resource *)p->tex, NULL, &p->srv);
        if (FAILED(hr)) {
            logf_("texture %dx%d: %08lx", f->w, f->h, hr);
            if (p->tex) ID3D11Texture2D_Release(p->tex);
            p->tex = NULL;
            return;
        }
        p->w = f->w, p->h = f->h;
    }
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)p->tex, 0, NULL, f->data, f->w * 4, 0);
    p->stamp = ++g_stamp;
}

static void render_player(Player *p, ID3D11DeviceContext *ctx) {
    Session *s = p->s;
    if (!s) return;
    AcquireSRWLockExclusive(&s->lock);
    Frame *show = NULL;
    if (!s->seeking && s->opened) {
        double t = clock_get(s);
        while (s->frame_count && (s->show_now || s->frames[s->frame_first].pts <= t + 0.002)) {
            show = &s->frames[s->frame_first];   /* later pictures that are also due replace it */
            s->show_now = false;
            s->frame_first = (s->frame_first + 1) % FRAMES;
            s->frame_count--;
        }
    }
    if (show) upload(p, show, ctx);
    ReleaseSRWLockExclusive(&s->lock);
    if (show) WakeAllConditionVariable(&s->wake);
}

static void __stdcall on_render_event(int event) {
    AcquireSRWLockExclusive(&g_lock);
    if (g_device) {
        ID3D11DeviceContext *ctx;
        ID3D11Device_GetImmediateContext(g_device, &ctx);
        if (event == 1)
            for (Player *p = g_players; p; p = p->next) render_player(p, ctx);
        ID3D11DeviceContext_Release(ctx);
        for (int i = 0; i < 64; i++)
            if ((g_trash[i].tex || g_trash[i].srv) && ++g_trash[i].age > 120) {
                if (g_trash[i].srv) IUnknown_Release(g_trash[i].srv);
                if (g_trash[i].tex) IUnknown_Release(g_trash[i].tex);
                g_trash[i].srv = g_trash[i].tex = NULL;
            }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

/* ---- Unity plugin interface (IUnityInterface.h, IUnityGraphicsD3D11.h) ---- */

typedef struct { ID3D11Device *(__stdcall *GetDevice)(void); } UnityD3D11;
typedef struct {
    void *(__stdcall *GetInterface)(const GUID *);
    void (__stdcall *RegisterInterface)(const GUID *, void *);
    void *(__stdcall *GetInterfaceSplit)(unsigned long long high, unsigned long long low);
    void (__stdcall *RegisterInterfaceSplit)(unsigned long long, unsigned long long, void *);
} UnityInterfaces;

EXPORT void __stdcall UnityPluginLoad(UnityInterfaces *u) {
    UnityD3D11 *d = u->GetInterfaceSplit(0xAAB37EF87A87D748ULL, 0xBF76967F07EFB177ULL);
    g_device = d ? d->GetDevice() : NULL;
    logf_("plugin loaded, device %p", g_device);
}
EXPORT void __stdcall UnityPluginUnload(void) { g_device = NULL; }
EXPORT void *GetRenderEventFunc(void) { return on_render_event; }
EXPORT void __stdcall UnityRenderEvent(int e) { on_render_event(e); }
EXPORT void OnRenderEvent_BeginRender(void) {}
EXPORT void OnRenderEvent_EndRender(void) {}
EXPORT void OnRenderEvent_FreeTextures(void) {}

/* ---- functions the game calls (WindowsRtMediaPlayer.cs, AVPro Video 3.0.1) ---- */

#define LOCKED(p, ...) do { if ((p) && (p)->s) { Session *s = (p)->s; AcquireSRWLockExclusive(&s->lock); \
    __VA_ARGS__; ReleaseSRWLockExclusive(&s->lock); } } while (0)

EXPORT const char *GetPluginVersion(void) { return "3.0.0f1-ultra"; }

EXPORT Player *CreatePlayer(void) {
    Player *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->volume = p->rate = 1;
    AcquireSRWLockExclusive(&g_lock);
    p->next = g_players;
    g_players = p;
    ReleaseSRWLockExclusive(&g_lock);
    return p;
}

EXPORT void CloseMedia(Player *p) {
    if (!p) return;
    AcquireSRWLockExclusive(&g_lock);
    Session *s = p->s;
    p->s = NULL;
    p->stamp = 0;
    ReleaseSRWLockExclusive(&g_lock);
    p->playing = false;
    for (int i = 0; i < TRACK_TYPES; i++) p->pending[i] = p->changed[i] = false;
    if (!s) return;
    /* The worker frees the session after `quit`: take the handle first and do not touch `s` afterwards. */
    HANDLE w = s->worker;
    InterlockedExchange(&s->quit, 1);
    CloseHandle(w);
}

EXPORT void DestroyPlayer(Player *p) {
    if (!p) return;
    CloseMedia(p);
    AcquireSRWLockExclusive(&g_lock);
    for (Player **q = &g_players; *q; q = &(*q)->next)
        if (*q == p) { *q = p->next; break; }
    trash(p->tex, p->srv);
    ReleaseSRWLockExclusive(&g_lock);
    SecureZeroMemory(p->key, sizeof p->key);
    free(p);
}

#pragma pack(push, 1)
typedef struct { const wchar_t *url, *token; const uint8_t *key; int key_len; } AuthData;
typedef struct { int index, width, height; float fps; uint32_t bitrate; } VideoInfo;
typedef struct { int index; uint32_t channels, rate, bits, bitrate; } AudioInfo;
typedef struct { double time; int mode; } SeekParams;
typedef struct { double start, duration; } TimeRange;
#pragma pack(pop)

EXPORT void SetNextAuthData(Player *p, const AuthData *a) {
    if (!p) return;
    p->key_len = 0;
    if (a && a->key && a->key_len > 0 && a->key_len <= (int)sizeof p->key) {
        memcpy(p->key, a->key, a->key_len);
        p->key_len = a->key_len;
    }
    bool hex = p->key_len == 32;
    for (int i = 0; i < p->key_len; i++) hex = hex && isxdigit(p->key[i]);
    /* the key itself is never written to the log */
    logf_("auth data: key of %d bytes%s, url %d, token %d", p->key_len, hex ? " (hex text)" : "", a && a->url,
          a && a->token);
}

static char *make_url(const wchar_t *path) {
    wchar_t full[4096];
    if (!_wcsnicmp(path, L"file:///", 8)) path += 8;
    if (!wcsstr(path, L"://")) {
        DWORD n = GetFullPathNameW(path, 4096, full, NULL);
        if (n && n < 4096) path = full;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, NULL, 0, NULL, NULL);
    char *u = n > 0 ? malloc(n) : NULL;
    if (!u) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, path, -1, u, n, NULL, NULL);
    for (char *c = u; *c; c++) if (*c == '\\') *c = '/';
    return u;
}

EXPORT int OpenMedia(Player *p, const wchar_t *path, const wchar_t *header, int format, int highest, int ten_bit) {
    (void)header, (void)format, (void)highest, (void)ten_bit;
    if (!p || !path) return 0;
    CloseMedia(p);
    Session *s = calloc(1, sizeof *s);
    if (!s) return 0;
    if (!(s->url = make_url(path))) { free(s); return 0; }
    InitializeSRWLock(&s->lock);
    InitializeConditionVariable(&s->wake);
    memcpy(s->key, p->key, p->key_len);
    s->key_len = p->key_len;
    s->volume = p->volume, s->balance = p->balance, s->rate = p->rate;
    s->muted = p->muted, s->looping = p->looping;
    s->active_audio = -1;
    HANDLE w = (HANDLE)_beginthreadex(NULL, 0, worker_main, s, CREATE_SUSPENDED, NULL);
    if (!w) { free(s->url); free(s); return 0; }
    s->worker = w;
    AcquireSRWLockExclusive(&g_lock);
    p->s = s;
    ReleaseSRWLockExclusive(&g_lock);
    ResumeThread(w);
    return 1;
}

EXPORT void Play(Player *p) {
    if (p) p->playing = true;
    LOCKED(p, s->playing = true; if (s->ended) request_seek(s, 0); clock_update(s));
}
EXPORT void Pause(Player *p) {
    if (p) p->playing = false;
    LOCKED(p, s->playing = false; clock_update(s));
}
EXPORT void Seek(Player *p, const SeekParams *a) {
    logf_("seek %.3f", a->time);
    LOCKED(p, request_seek(s, a->time));
}
EXPORT void SetAudioVolume(Player *p, float v) {
    v = v < 0 ? 0 : v > 1 ? 1 : v;
    if (p) p->volume = v;
    LOCKED(p, s->volume = v);
}
EXPORT void SetAudioBalance(Player *p, float v) {
    v = v < -1 ? -1 : v > 1 ? 1 : v;
    if (p) p->balance = v;
    LOCKED(p, s->balance = v);
}
EXPORT void SetAudioMuted(Player *p, int v) {
    if (p) p->muted = v & 0xff;
    LOCKED(p, s->muted = v & 0xff);
}
EXPORT void SetLooping(Player *p, int v) {
    if (p) p->looping = v & 0xff;
    LOCKED(p, s->looping = v & 0xff);
}
EXPORT void SetPlaybackRate(Player *p, float v) {
    if (v < 0) v = 0;
    if (v > 0 && v < 0.5f) v = 0.5f;
    if (v > 8) v = 8;
    if (!p || p->rate == v) return;
    p->rate = v;
    /* sound already prepared has the old speed, so it is made again from here */
    LOCKED(p, double t = clock_get(s); clock_set(s, t); s->rate = v; clock_update(s);
           if (s->opened && !s->ended && v > 0) request_seek(s, s->seeking ? s->seek_target : t));
}
EXPORT float GetAudioVolume(Player *p) { return p ? p->volume : 0; }
EXPORT float GetAudioBalance(Player *p) { return p ? p->balance : 0; }
EXPORT float GetPlaybackRate(Player *p) { return p ? p->rate : 0; }
EXPORT int IsAudioMuted(Player *p) { return p && p->muted; }
EXPORT int IsLooping(Player *p) { return p && p->looping; }
EXPORT void SetLiveOffset(Player *p, double v) { (void)p, (void)v; }

EXPORT int GetLastErrorCode(Player *p) {
    int e = ERR_NONE;
    LOCKED(p, e = s->error);
    return e;
}
EXPORT double GetDuration(Player *p) {
    double d = 0;
    LOCKED(p, if (s->opened) d = s->duration);
    return d;
}
EXPORT double GetCurrentPosition(Player *p) {
    double t = 0;
    LOCKED(p, if (s->opened) t = clock_get(s));
    return t;
}
EXPORT int GetPlaybackState(Player *p) {
    int r = ST_NONE;
    LOCKED(p, if (s->error) r = ST_NONE;
           else if (!s->opened) r = ST_OPENING;
           else r = (s->playing && !s->ended ? ST_PLAYING : ST_PAUSED) | (s->seeking ? ST_SEEKING : 0));
    return r;
}
EXPORT int GetStereoPacking(Player *p) { (void)p; return 0; }
EXPORT double GetCurrentDateTimeSecondsSince1970(Player *p) { (void)p; return 0; }

EXPORT void Update(Player *p) {
    if (!p) return;
    LOCKED(p, if (s->tracks_changed) {
        s->tracks_changed = false;
        p->pending[TRACK_VIDEO] = p->pending[TRACK_AUDIO] = p->pending[TRACK_TEXT] = true;
    });
    for (int i = 0; i < TRACK_TYPES; i++) {
        p->changed[i] = p->pending[i];
        p->pending[i] = false;
    }
}

EXPORT int GetLatestFrame(Player *p, void **left, void **right, uint64_t *stamp, int *w, int *h) {
    *left = *right = NULL;
    *stamp = 0;
    *w = *h = 0;
    if (!p) return 0;
    AcquireSRWLockShared(&g_lock);
    int ok = p->srv && p->stamp;
    if (ok) {
        *left = p->srv;
        *stamp = p->stamp;
        *w = p->w;
        *h = p->h;
    }
    ReleaseSRWLockShared(&g_lock);
    return ok;
}

EXPORT int IsChangedTracks(Player *p, int type) {
    return p && type >= 0 && type < TRACK_TYPES && p->changed[type];
}
EXPORT int GetTrackCount(Player *p, int type) {
    int n = 0;
    LOCKED(p, if (s->opened) n = type == TRACK_VIDEO ? s->vdec != NULL : type == TRACK_AUDIO ? s->audio_count : 0);
    return n;
}
EXPORT int GetTrackInfo(Player *p, int type, int i, int *uid, int *active, wchar_t *name, int name_cap, wchar_t *lang,
                        int lang_cap) {
    int ok = 0;
    if (i < 0 || name_cap <= 0 || lang_cap <= 0) return 0;
    LOCKED(p, if (s->opened) {
        if (type == TRACK_VIDEO && i == 0 && s->video_stream >= 0) {
            *uid = 0;
            *active = 1;
            name[0] = lang[0] = 0;
            ok = 1;
        } else if (type == TRACK_AUDIO && i < s->audio_count) {
            *uid = i;
            *active = i == s->active_audio;
            lstrcpynW(name, s->tracks[i].name, name_cap);
            lstrcpynW(lang, s->tracks[i].lang, lang_cap);
            ok = 1;
        }
    });
    return ok;
}
EXPORT int SetActiveTrack(Player *p, int type, int uid) {
    int ok = 0;
    logf_("set active track: type %d, uid %d", type, uid);
    if (type == TRACK_VIDEO) return uid == 0;
    if (type != TRACK_AUDIO) return 0;
    LOCKED(p, if (s->opened && uid >= -1 && uid < s->audio_count) {
        if (uid != s->active_audio) {
            double t = s->seeking ? s->seek_target : clock_get(s);
            bool ended = s->ended;
            s->active_audio = uid;
            if (!ended) request_seek(s, t);
        }
        ok = 1;
    });
    return ok;
}
EXPORT int GetActiveVideoTrackInfo(Player *p, VideoInfo *o) {
    int ok = 0;
    memset(o, 0, sizeof *o);
    LOCKED(p, if (s->opened && s->video_stream >= 0) {
        *o = (VideoInfo){0, s->width, s->height, (float)s->fps, (uint32_t)s->bitrate};
        ok = 1;
    });
    return ok;
}
EXPORT int GetActiveAudioTrackInfo(Player *p, AudioInfo *o) {
    int ok = 0;
    memset(o, 0, sizeof *o);
    LOCKED(p, if (s->opened && s->active_audio >= 0) {
        int i = s->active_audio;
        *o = (AudioInfo){i, s->tracks[i].channels, s->tracks[i].rate, 16, (uint32_t)s->tracks[i].bitrate};
        ok = 1;
    });
    return ok;
}
EXPORT int GetTimeRanges(Player *p, TimeRange *r, int n, int type) {
    (void)type;
    double d = GetDuration(p);
    if (d <= 0) return 0;
    if (r && n > 0) *r = (TimeRange){0, d};
    return 1;
}
EXPORT int IsChangedTextCue(Player *p) { (void)p; return 0; }
EXPORT const wchar_t *GetCurrentTextCue(Player *p) { (void)p; return NULL; }
EXPORT void DebugValues(Player *p, int *a, int *b, int *c, int *d, int *e) {
    (void)p;
    *a = *b = *c = *d = *e = 0;
}
