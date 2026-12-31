#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/rational.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#endif

#ifdef _WIN32
#define RM_EXPORT __declspec(dllexport)
#else
#define RM_EXPORT
#endif

typedef void (*rm_emit_fn)(const char* utf8line, void* user);

static void emit_str(rm_emit_fn emit, void* user, const char* s) {
    if (emit && s) emit(s, user);
}

typedef struct {
    char* data;
    size_t len;
    size_t cap;
} StrBuf;

static int sb_reserve(StrBuf* b, size_t extra) {
    size_t need = b->len + extra + 1;
    char* n;
    size_t ncap;
    if (need <= b->cap) return 1;
    ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < need) ncap *= 2;
    n = (char*)realloc(b->data, ncap);
    if (!n) return 0;
    b->data = n;
    b->cap = ncap;
    return 1;
}

static int sb_append(StrBuf* b, const char* s) {
    size_t n = strlen(s);
    if (!sb_reserve(b, n)) return 0;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
    return 1;
}

static int sb_append_char(StrBuf* b, char c) {
    if (!sb_reserve(b, 1)) return 0;
    b->data[b->len++] = c;
    b->data[b->len] = 0;
    return 1;
}

static int sb_append_json_string(StrBuf* b, const char* s) {
    const unsigned char* p = (const unsigned char*)(s ? s : "");
    if (!sb_append_char(b, '"')) return 0;
    while (*p) {
        unsigned char c = *p++;
        if (c == '"') { if (!sb_append(b, "\\\"")) return 0; }
        else if (c == '\\') { if (!sb_append(b, "\\\\")) return 0; }
        else if (c == '\b') { if (!sb_append(b, "\\b")) return 0; }
        else if (c == '\f') { if (!sb_append(b, "\\f")) return 0; }
        else if (c == '\n') { if (!sb_append(b, "\\n")) return 0; }
        else if (c == '\r') { if (!sb_append(b, "\\r")) return 0; }
        else if (c == '\t') { if (!sb_append(b, "\\t")) return 0; }
        else if (c < 0x20) {
            char tmp[8];
            sprintf(tmp, "\\u%04x", (unsigned)c);
            if (!sb_append(b, tmp)) return 0;
        } else {
            if (!sb_append_char(b, (char)c)) return 0;
        }
    }
    return sb_append_char(b, '"');
}

static int sb_append_int(StrBuf* b, int v) {
    char tmp[32];
    sprintf(tmp, "%d", v);
    return sb_append(b, tmp);
}

static int sb_append_double_str(StrBuf* b, double v) {
    /* ffprobe emits duration/start_time as quoted strings */
    char tmp[64];
    if (!sb_append_char(b, '"')) return 0;
    sprintf(tmp, "%.6f", v);
    if (!sb_append(b, tmp)) return 0;
    return sb_append_char(b, '"');
}

static int append_tags(StrBuf* b, AVDictionary* tags) {
    AVDictionaryEntry* t = NULL;
    int first = 1;
    if (!sb_append(b, "\"tags\":{")) return 0;
    while ((t = av_dict_get(tags, "", t, AV_DICT_IGNORE_SUFFIX))) {
        if (!first) { if (!sb_append_char(b, ',')) return 0; }
        first = 0;
        if (!sb_append_json_string(b, t->key ? t->key : "")) return 0;
        if (!sb_append_char(b, ':')) return 0;
        if (!sb_append_json_string(b, t->value ? t->value : "")) return 0;
    }
    return sb_append_char(b, '}');
}

static double ts_to_seconds(int64_t ts, AVRational tb) {
    if (ts == AV_NOPTS_VALUE) return 0.0;
    if (tb.num == 0 || tb.den == 0) return 0.0;
    return (double)ts * (double)tb.num / (double)tb.den;
}

static double duration_to_seconds(int64_t dur, AVRational tb) {
    if (dur <= 0) return 0.0;
    if (tb.num == 0 || tb.den == 0) return 0.0;
    return (double)dur * (double)tb.num / (double)tb.den;
}

static int rate_is_valid(AVRational r) {
    /* 100000/1 is FFmpeg's "unknown" nominal rate sentinel. */
    if (r.num <= 0 || r.den <= 0) return 0;
    {
        double v = (double)r.num / (double)r.den;
        return v > 0.0 && v <= 1000.0;
    }
}

/* Gate 10: only these decoders may be opened, even if a user's DLL set contains others.
   FFmpeg codec_whitelist takes exact names (no wildcards), so we keep one explicit list. */
static const char* const kAllowedDecoders[] = {
    "flac",
    "pcm_alaw",
    "pcm_f32be",
    "pcm_f32le",
    "pcm_f64be",
    "pcm_f64le",
    "pcm_mulaw",
    "pcm_s16be",
    "pcm_s16le",
    "pcm_s24be",
    "pcm_s24le",
    "pcm_s32be",
    "pcm_s32le",
    "pcm_s64be",
    "pcm_s64le",
    "pcm_s8",
    "pcm_u8",
    "pcm_u16be",
    "pcm_u16le",
    "pcm_u24be",
    "pcm_u24le",
    "pcm_u32be",
    "pcm_u32le",
    NULL
};

RM_EXPORT int rm_decoder_allowed(const char* name) {
    int i;
    if (!name || !name[0]) return 0;
    for (i = 0; kAllowedDecoders[i]; i++) {
        if (strcmp(name, kAllowedDecoders[i]) == 0) return 1;
    }
    return 0;
}

static char g_codec_whitelist[1024];
static int g_codec_whitelist_ready = 0;

static const char* rm_codec_whitelist(void) {
    if (!g_codec_whitelist_ready) {
        size_t pos = 0;
        int i;
        g_codec_whitelist[0] = 0;
        for (i = 0; kAllowedDecoders[i]; i++) {
            size_t n = strlen(kAllowedDecoders[i]);
            size_t need = n + (pos ? 1 : 0);
            if (pos + need + 1 >= sizeof(g_codec_whitelist)) break;
            if (pos) g_codec_whitelist[pos++] = ',';
            memcpy(g_codec_whitelist + pos, kAllowedDecoders[i], n);
            pos += n;
            g_codec_whitelist[pos] = 0;
        }
        g_codec_whitelist_ready = 1;
    }
    return g_codec_whitelist;
}



static int append_rate(StrBuf* b, const char* key, AVRational r) {
    char tmp[64];
    if (!sb_append_char(b, '"')) return 0;
    if (!sb_append(b, key)) return 0;
    if (!sb_append(b, "\":")) return 0;
    if (r.num <= 0 || r.den <= 0) return sb_append(b, "\"0/0\"");
    sprintf(tmp, "\"%d/%d\"", r.num, r.den);
    return sb_append(b, tmp);
}

static int append_stream(StrBuf* b, AVStream* st, AVRational pre_avg_open, AVRational pre_r_open) {
    AVCodecParameters* par = st->codecpar;
    const char* codec_type = "unknown";
    const char* codec_name = NULL;
    double start_sec;
    double dur_sec;
    int audio_channels = 0;

    if (!par) return 1;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) codec_type = "video";
    else if (par->codec_type == AVMEDIA_TYPE_AUDIO) codec_type = "audio";
    else if (par->codec_type == AVMEDIA_TYPE_SUBTITLE) codec_type = "subtitle";
    else if (par->codec_type == AVMEDIA_TYPE_DATA) codec_type = "data";
    else if (par->codec_type == AVMEDIA_TYPE_ATTACHMENT) codec_type = "attachment";

    codec_name = avcodec_get_name(par->codec_id);
    start_sec = ts_to_seconds(st->start_time, st->time_base);
    dur_sec = duration_to_seconds(st->duration, st->time_base);

    if (!sb_append(b, "{")) return 0;
    if (!sb_append(b, "\"codec_type\":")) return 0;
    if (!sb_append_json_string(b, codec_type)) return 0;
    if (!sb_append(b, ",\"codec_name\":")) return 0;
    if (!sb_append_json_string(b, codec_name ? codec_name : "")) return 0;

    if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
        AVRational avg_rate = st->avg_frame_rate;
        AVRational r_rate;
        r_rate.num = 0;
        r_rate.den = 0;
        if (rate_is_valid(pre_avg_open)) r_rate = pre_avg_open;
        else if (rate_is_valid(pre_r_open)) r_rate = pre_r_open;
        else if (rate_is_valid(st->avg_frame_rate)) r_rate = st->avg_frame_rate;
        if (!rate_is_valid(avg_rate)) avg_rate = r_rate;
        if (!sb_append(b, ",\"width\":")) return 0;
        if (!sb_append_int(b, par->width)) return 0;
        if (!sb_append(b, ",\"height\":")) return 0;
        if (!sb_append_int(b, par->height)) return 0;
        if (!sb_append_char(b, ',')) return 0;
        if (!append_rate(b, "r_frame_rate", r_rate)) return 0;
        if (!sb_append_char(b, ',')) return 0;
        if (!append_rate(b, "avg_frame_rate", avg_rate)) return 0;
    } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
        audio_channels = par->ch_layout.nb_channels;
        if (audio_channels <= 0) audio_channels = 0;
        if (!sb_append(b, ",\"channels\":")) return 0;
        if (!sb_append_int(b, audio_channels)) return 0;
        if (!sb_append(b, ",\"sample_rate\":")) return 0;
        if (!sb_append_int(b, par->sample_rate)) return 0;
    }

    if (!sb_append(b, ",\"start_time\":")) return 0;
    if (st->start_time != AV_NOPTS_VALUE && st->time_base.num != 0 && st->time_base.den != 0) {
        if (!sb_append_double_str(b, start_sec)) return 0;
    } else {
        if (!sb_append(b, "\"N/A\"")) return 0;
    }

    if (!sb_append(b, ",\"duration\":")) return 0;
    if (dur_sec > 0.0) { if (!sb_append_double_str(b, dur_sec)) return 0; }
    else { if (!sb_append(b, "\"N/A\"")) return 0; }

    if (!sb_append(b, ",\"disposition\":{\"attached_pic\":")) return 0;
    if (!sb_append_int(b, (st->disposition & AV_DISPOSITION_ATTACHED_PIC) ? 1 : 0)) return 0;
    if (!sb_append_char(b, '}')) return 0;

    if (!sb_append_char(b, ',')) return 0;
    if (!append_tags(b, st->metadata)) return 0;

    if (!sb_append_char(b, '}')) return 0;
    return 1;
}

RM_EXPORT int rm_probe(const char* utf8path, rm_emit_fn emit, void* user) {
    AVFormatContext* fmt = NULL;
    AVDictionary* opts = NULL;
    StrBuf b;
    int rc;
    unsigned i;
    int first_stream = 1;
    char errbuf[256];

    memset(&b, 0, sizeof(b));
    if (!utf8path) utf8path = "";

    av_dict_set(&opts, "codec_whitelist", rm_codec_whitelist(), 0);
    rc = avformat_open_input(&fmt, utf8path, NULL, &opts);
    av_dict_free(&opts);
    if (rc < 0) {
        av_strerror(rc, errbuf, sizeof(errbuf));
        if (!sb_append(&b, "{\"error\":\"open_failed\",\"detail\":")) goto oom;
        if (!sb_append_json_string(&b, errbuf)) goto oom;
        if (!sb_append(&b, "}")) goto oom;
        emit_str(emit, user, b.data);
        free(b.data);
        return 1;
    }

    /* Enforce allow-list for any decoder opened by stream info probing as well. */
    fmt->codec_whitelist = av_strdup(rm_codec_whitelist());

    /* Save frame rate before find_stream_info: Matroska may expose DefaultDuration as avg_frame_rate. */
    {
        AVRational* pre_avg = NULL;
        AVRational* pre_r = NULL;
        pre_avg = (AVRational*)av_malloc_array(fmt->nb_streams, sizeof(AVRational));
        pre_r = (AVRational*)av_malloc_array(fmt->nb_streams, sizeof(AVRational));
        if (pre_avg && pre_r) {
            for (i = 0; i < fmt->nb_streams; i++) {
                AVStream* st = fmt->streams[i];
                pre_avg[i].num = 0; pre_avg[i].den = 0;
                pre_r[i].num = 0; pre_r[i].den = 0;
                if (st) {
                    pre_avg[i] = st->avg_frame_rate;
                    pre_r[i] = st->r_frame_rate;
                }
            }
        } else {
            av_freep(&pre_avg);
            av_freep(&pre_r);
        }

        avformat_find_stream_info(fmt, NULL);

        if (!sb_append(&b, "{\"format\":{")) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        if (!sb_append(&b, "\"format_name\":")) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        if (!sb_append_json_string(&b, fmt->iformat && fmt->iformat->name ? fmt->iformat->name : "")) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        if (!sb_append(&b, ",\"duration\":")) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
            char tmp[64];
            double sec = (double)fmt->duration / (double)AV_TIME_BASE;
            sprintf(tmp, "\"%.6f\"", sec);
            if (!sb_append(&b, tmp)) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        } else {
            if (!sb_append(&b, "\"N/A\"")) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        }
        if (!sb_append_char(&b, '}')) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }

        if (!sb_append(&b, ",\"streams\":[")) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        for (i = 0; i < fmt->nb_streams; i++) {
            AVStream* st = fmt->streams[i];
            AVRational pre_a;
            AVRational pre_rv;
            pre_a.num = 0; pre_a.den = 0;
            pre_rv.num = 0; pre_rv.den = 0;
            if (pre_avg && i < fmt->nb_streams) pre_a = pre_avg[i];
            if (pre_r && i < fmt->nb_streams) pre_rv = pre_r[i];
            if (!st || !st->codecpar) continue;
            if (!first_stream) { if (!sb_append_char(&b, ',')) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; } }
            first_stream = 0;
            if (!append_stream(&b, st, pre_a, pre_rv)) { av_freep(&pre_avg); av_freep(&pre_r); goto oom; }
        }
        av_freep(&pre_avg);
        av_freep(&pre_r);
    }
    if (!sb_append(&b, "]}")) goto oom;

    emit_str(emit, user, b.data);
    avformat_close_input(&fmt);
    free(b.data);
    return 0;

oom:
    if (fmt) avformat_close_input(&fmt);
    emit_str(emit, user, "{\"error\":\"oom\"}");
    free(b.data);
    return 2;
}

RM_EXPORT int rm_versions(rm_emit_fn emit, void* user) {
    StrBuf b;
    unsigned ver;
    char tmp[64];
    memset(&b, 0, sizeof(b));

    if (!sb_append(&b, "{\"type\":\"versions\"")) goto oom;

    if (!sb_append(&b, ",\"avutil_version\":\"")) goto oom;
    ver = avutil_version();
    sprintf(tmp, "%u.%u.%u", AV_VERSION_MAJOR(ver), AV_VERSION_MINOR(ver), AV_VERSION_MICRO(ver));
    if (!sb_append(&b, tmp)) goto oom;
    if (!sb_append_char(&b, '"')) goto oom;

    if (!sb_append(&b, ",\"avformat_version\":\"")) goto oom;
    ver = avformat_version();
    sprintf(tmp, "%u.%u.%u", AV_VERSION_MAJOR(ver), AV_VERSION_MINOR(ver), AV_VERSION_MICRO(ver));
    if (!sb_append(&b, tmp)) goto oom;
    if (!sb_append_char(&b, '"')) goto oom;

    if (!sb_append(&b, ",\"avcodec_version\":\"")) goto oom;
    ver = avcodec_version();
    sprintf(tmp, "%u.%u.%u", AV_VERSION_MAJOR(ver), AV_VERSION_MINOR(ver), AV_VERSION_MICRO(ver));
    if (!sb_append(&b, tmp)) goto oom;
    if (!sb_append_char(&b, '"')) goto oom;

    if (!sb_append(&b, ",\"avutil_license\":")) goto oom;
    if (!sb_append_json_string(&b, avutil_license())) goto oom;
    if (!sb_append(&b, ",\"avutil_configuration\":")) goto oom;
    if (!sb_append_json_string(&b, avutil_configuration())) goto oom;
    if (!sb_append_char(&b, '}')) goto oom;

    emit_str(emit, user, b.data);
    free(b.data);
    return 0;
oom:
    emit_str(emit, user, "{\"error\":\"oom\"}");
    free(b.data);
    return 2;
}
