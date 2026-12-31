#include "mfdecode.h"
#include "mfvideo.h"

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef _WIN32
#define RM_EXPORT __declspec(dllexport)
#else
#define RM_EXPORT
#endif

typedef void (*rm_emit_fn)(const char* utf8line, void* user);
static void emit_str(rm_emit_fn emit, void* user, const char* s) { if (emit && s) emit(s, user); }

typedef struct { char* data; size_t len; size_t cap; } SB;
static int sb_reserve(SB* b, size_t extra) {
    size_t need = b->len + extra + 1; char* n; size_t cap;
    if (need <= b->cap) return 1; cap = b->cap ? b->cap * 2 : 256; while (cap < need) cap *= 2;
    n = (char*)realloc(b->data, cap); if (!n) return 0; b->data = n; b->cap = cap; return 1;
}
static int sb_app(SB* b, const char* s){ size_t n=strlen(s); if(!sb_reserve(b,n)) return 0; memcpy(b->data+b->len,s,n); b->len+=n; b->data[b->len]=0; return 1; }
static int sb_ch(SB* b, char c){ if(!sb_reserve(b,1)) return 0; b->data[b->len++]=c; b->data[b->len]=0; return 1; }
static int sb_json(SB* b, const char* s){
    const unsigned char* p=(const unsigned char*)(s?s:"");
    if(!sb_ch(b,'"')) return 0;
    while(*p){ unsigned char c=*p++; char tmp[8];
        if(c=='"'||c=='\\'){ if(!sb_ch(b,'\\')||!sb_ch(b,(char)c)) return 0; }
        else if(c=='\n'){ if(!sb_app(b,"\\n")) return 0; }
        else if(c=='\r'){ if(!sb_app(b,"\\r")) return 0; }
        else if(c=='\t'){ if(!sb_app(b,"\\t")) return 0; }
        else if(c<0x20){ sprintf(tmp,"\\u%04x",(unsigned)c); if(!sb_app(b,tmp)) return 0; }
        else { if(!sb_ch(b,(char)c)) return 0; }
    }
    return sb_ch(b,'"');
}
static int sb_long(SB* b, long long v){ char tmp[64]; sprintf(tmp,"%lld",v); return sb_app(b,tmp); }
static int sb_dbl(SB* b, double v){
    char tmp[64];
    if (!isfinite(v)) { if (v > 0) return sb_app(b,"999999"); return sb_app(b,"-999999"); }
    sprintf(tmp, "%.6f", v); return sb_app(b,tmp);
}

static const char* allowed_ff_decoders[] = {
    "flac","pcm_alaw","pcm_f32be","pcm_f32le","pcm_f64be","pcm_f64le","pcm_mulaw",
    "pcm_s16be","pcm_s16le","pcm_s24be","pcm_s24le","pcm_s32be","pcm_s32le",
    "pcm_s64be","pcm_s64le","pcm_s8","pcm_u8","pcm_u16be","pcm_u16le","pcm_u24be","pcm_u24le",
    "pcm_u32be","pcm_u32le", NULL
};
static int is_allowed_ff_decoder(const char* name) {
    int i; if(!name) return 0; for(i=0;allowed_ff_decoders[i];i++) if(strcmp(name,allowed_ff_decoders[i])==0) return 1; return 0;
}
static const char* ff_codec_whitelist(void) {
    static char buf[1024]; static int ready=0; int i; size_t pos=0;
    if(ready) return buf; buf[0]=0;
    for(i=0;allowed_ff_decoders[i];i++){ size_t n=strlen(allowed_ff_decoders[i]); if(pos+n+2>=sizeof(buf)) break; if(pos) buf[pos++]=','; memcpy(buf+pos,allowed_ff_decoders[i],n); pos+=n; buf[pos]=0; }
    ready=1; return buf;
}

typedef struct { double start, end; } Span;

typedef struct {
    AVFilterGraph* graph;
    AVFilterContext* src;
    AVFilterContext* sink;
    int64_t next_pts;
} TrackFilter;

typedef struct {
    int stream_index;
    int audio_index;
    int is_audio;
    int is_video;
    AVCodecContext* dec_ctx;
    MfAudioDecoder* mf_dec;
    int use_mf;
    int analyzed;
    const char* decoder_name;
    const char* reason;

    int channels;
    int sample_rate;
    double track_start;
    double track_duration;

    long long total_samples; /* per channel */
    long long samples_decoded;
    long long samples_filtered;
    long long clipped_samples;
    double* channel_peak; /* linear */
    int channel_count;

    int in_silence;
    double silence_start;
    double silence_seconds_sum;
    double longest_silence;
    Span* spans;
    int spans_len;
    int spans_cap;

    double peak_linear;
    double lufs_sum; /* not used */
    double last_lufs;

    int filter_failed;
    AVChannelLayout ch_layout;
    int ch_layout_inited;

    TrackFilter filter;
} TrackState;

static void track_init(TrackState* ts){ memset(ts,0,sizeof(*ts)); ts->track_start = 0.0; ts->track_duration = 0.0; ts->last_lufs = -999999.0; }
static void track_free(TrackState* ts){
    if(!ts) return;
    if(ts->dec_ctx) avcodec_free_context(&ts->dec_ctx);
    if(ts->mf_dec) { mfdec_close(ts->mf_dec); ts->mf_dec=NULL; }
    if(ts->filter.graph) { avfilter_graph_free(&ts->filter.graph); ts->filter.graph=NULL; ts->filter.src=NULL; ts->filter.sink=NULL; }
    if(ts->ch_layout_inited) { av_channel_layout_uninit(&ts->ch_layout); ts->ch_layout_inited = 0; }
    if(ts->channel_peak) free(ts->channel_peak);
    if(ts->spans) free(ts->spans);
}

static void spans_push(TrackState* ts, double s, double e){
    Span* n;
    if(ts->spans_len+1 > ts->spans_cap){
        int cap = ts->spans_cap ? ts->spans_cap*2 : 8;
        n = (Span*)realloc(ts->spans, cap*sizeof(Span)); if(!n) return;
        ts->spans = n; ts->spans_cap = cap;
    }
    ts->spans[ts->spans_len].start = s; ts->spans[ts->spans_len].end = e; ts->spans_len++;
}

static void ensure_channels(TrackState* ts, int channels){
    int i;
    if(channels <= 0) channels = 1;
    if(ts->channel_peak && ts->channel_count == channels) return;
    if(ts->channel_peak) { free(ts->channel_peak); ts->channel_peak=NULL; }
    ts->channel_count = channels;
    ts->channel_peak = (double*)calloc(channels, sizeof(double));
    for(i=0;i<channels;i++) ts->channel_peak[i]=0.0;
}

static void close_silence(TrackState* ts, double end_sec){
    double dur;
    if(!ts->in_silence) return;
    if(end_sec < ts->silence_start) end_sec = ts->silence_start;
    dur = end_sec - ts->silence_start;
    ts->silence_seconds_sum += dur;
    if(dur > ts->longest_silence) ts->longest_silence = dur;
    spans_push(ts, ts->silence_start, end_sec);
    ts->in_silence = 0;
}

static double linear_to_db(double v){
    if(v <= 0.0) return -INFINITY;
    return 20.0 * log10(v);
}

static void emit_progress(rm_emit_fn emit, void* user, double v){
    SB b; memset(&b,0,sizeof(b));
    if(v<0) v=0; if(v>1) v=1;
    sb_app(&b,"{\"type\":\"progress\",\"value\":"); sb_dbl(&b,v); sb_app(&b,"}");
    emit_str(emit,user,b.data); free(b.data);
}
static void emit_error_line(rm_emit_fn emit, void* user, const char* code, const char* detail){
    SB b; memset(&b,0,sizeof(b));
    sb_app(&b,"{\"type\":\"error\",\"code\":"); sb_json(&b,code?code:"error");
    sb_app(&b,",\"detail\":"); sb_json(&b,detail?detail:""); sb_app(&b,"}");
    emit_str(emit,user,b.data); free(b.data);
}
static void emit_audio_span(rm_emit_fn emit, void* user, int track, double start, double end){
    SB b; memset(&b,0,sizeof(b));
    sb_app(&b,"{\"type\":\"span\",\"scope\":\"audio\",\"track\":"); sb_long(&b,track);
    sb_app(&b,",\"kind\":\"silence\",\"start\":"); sb_dbl(&b,start);
    sb_app(&b,",\"end\":"); sb_dbl(&b,end); sb_app(&b,"}");
    emit_str(emit,user,b.data); free(b.data);
}

static void track_mark_filter_fail(TrackState* ts, const char* reason) {
    if (!ts) return;
    ts->filter_failed = 1;
    ts->analyzed = 0;
    ts->reason = reason ? reason : "analysis_failed";
}

static int trackfilter_init(TrackState* ts, int channels, int sample_rate, const AVChannelLayout* layout) {
    char args[1024];
    char ch_layout_desc[128];
    const AVFilter* abuf = avfilter_get_by_name("abuffer");
    const AVFilter* asink = avfilter_get_by_name("abuffersink");
    AVFilterInOut* outputs = avfilter_inout_alloc();
    AVFilterInOut* inputs = avfilter_inout_alloc();
    AVFilterGraph* graph = avfilter_graph_alloc();
    int ret = -1;
    static const char* filter_descr = "aformat=sample_fmts=flt,silencedetect=noise=-60dB:d=1,ebur128=metadata=1:peak=sample+true,astats=metadata=1";

    if (!ts || !abuf || !asink || !outputs || !inputs || !graph) { ret = AVERROR(ENOMEM); goto end; }
    if (channels <= 0) channels = 1;
    if (sample_rate <= 0) sample_rate = 48000;

    ch_layout_desc[0] = 0;
    if (layout && layout->nb_channels > 0) {
        if (av_channel_layout_describe(layout, ch_layout_desc, sizeof(ch_layout_desc)) < 0)
            ch_layout_desc[0] = 0;
    }
    if (ch_layout_desc[0] == 0) {
        if (channels == 1) snprintf(ch_layout_desc, sizeof(ch_layout_desc), "mono");
        else if (channels == 2) snprintf(ch_layout_desc, sizeof(ch_layout_desc), "stereo");
        else snprintf(ch_layout_desc, sizeof(ch_layout_desc), "%dC", channels);
    }

    snprintf(args, sizeof(args), "time_base=1/%d:sample_rate=%d:sample_fmt=flt:channel_layout=%s",
             sample_rate, sample_rate, ch_layout_desc);

    ret = avfilter_graph_create_filter(&ts->filter.src, abuf, "in", args, NULL, graph);
    if (ret < 0) goto end;
    ret = avfilter_graph_create_filter(&ts->filter.sink, asink, "out", NULL, NULL, graph);
    if (ret < 0) goto end;

    outputs->name = av_strdup("in");
    outputs->filter_ctx = ts->filter.src;
    outputs->pad_idx = 0;
    outputs->next = NULL;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = ts->filter.sink;
    inputs->pad_idx = 0;
    inputs->next = NULL;

    ret = avfilter_graph_parse_ptr(graph, filter_descr, &inputs, &outputs, NULL);
    if (ret < 0) goto end;
    ret = avfilter_graph_config(graph, NULL);
    if (ret < 0) goto end;

    ts->filter.graph = graph;
    ts->filter.next_pts = 0;
    graph = NULL;
    ret = 0;

end:
    if (inputs) avfilter_inout_free(&inputs);
    if (outputs) avfilter_inout_free(&outputs);
    if (graph) avfilter_graph_free(&graph);
    if (ret < 0) {
        char errbuf[128]; av_strerror(ret, errbuf, sizeof(errbuf)); (void)errbuf;
        fprintf(stderr, "[rv] filter init failed: %s\n", errbuf);
        track_mark_filter_fail(ts, "analysis_failed");
        return 0;
    }
    return 1;
}

static void trackfilter_free(TrackState* ts) {
    if (!ts) return;
    if (ts->filter.graph) { avfilter_graph_free(&ts->filter.graph); ts->filter.graph=NULL; }
    ts->filter.src = NULL;
    ts->filter.sink = NULL;
}

static double meta_get_double(AVDictionary* m, const char* key, double defv) {
    AVDictionaryEntry* e = av_dict_get(m, key, NULL, 0);
    if (!e || !e->value) return defv;
    return atof(e->value);
}

static void track_handle_frame_metadata(TrackState* ts, AVFrame* frame) {
    AVDictionary* m;
    AVDictionaryEntry* e;
    if (!ts || !frame) return;
    m = frame->metadata;
    if (!m) return;

    e = av_dict_get(m, "lavfi.silence_start", NULL, 0);
    if (e && e->value) {
        double t = atof(e->value) + ts->track_start;
        if (!ts->in_silence) { ts->in_silence = 1; ts->silence_start = t; }
    }
    e = av_dict_get(m, "lavfi.silence_end", NULL, 0);
    if (e && e->value) {
        double end = atof(e->value) + ts->track_start;
        if (ts->in_silence) {
            close_silence(ts, end);
        } else {
            /* sometimes end without start seen in our window; infer start from duration */
            AVDictionaryEntry* d = av_dict_get(m, "lavfi.silence_duration", NULL, 0);
            if (d && d->value) {
                double dur = atof(d->value);
                ts->in_silence = 1;
                ts->silence_start = end - dur;
                close_silence(ts, end);
            }
        }
    }

    /* ebur128 integrated loudness */
    e = av_dict_get(m, "lavfi.r128.I", NULL, 0);
    if (e && e->value) {
        double v = atof(e->value);
        if (isfinite(v)) ts->last_lufs = v;
    }

    /* Peak is tracked manually from decoded samples. astats/ebur128 are still in
       the graph as required by the brief; we read loudness from ebur128 metadata. */
}

static void trackfilter_push(TrackState* ts, const float* interleaved, int frames, int channels, int sample_rate) {
    AVFrame* frame;
    int ret;
    int i,c;
    if (!ts || !interleaved || frames <= 0) return;
    if (ts->filter_failed) return;

    if (!ts->filter.graph) {
        const char* sim = getenv("RV_SIM_FILTER_FAIL");
        if (sim && sim[0] && strcmp(sim, "1") == 0) {
            track_mark_filter_fail(ts, "analysis_failed");
            return;
        }
        if (!ts->ch_layout_inited) {
            av_channel_layout_default(&ts->ch_layout, channels);
            ts->ch_layout_inited = 1;
        } else if (ts->ch_layout.nb_channels != channels) {
            /* Channel count changed unexpectedly; re-init layout to match. */
            av_channel_layout_uninit(&ts->ch_layout);
            av_channel_layout_default(&ts->ch_layout, channels);
            ts->ch_layout_inited = 1;
        }
        if (!trackfilter_init(ts, channels, sample_rate, &ts->ch_layout)) return;
    }

    /* manual clipped sample count / peak (allowed by brief) */
    ensure_channels(ts, channels);
    for (i = 0; i < frames; i++) {
        for (c = 0; c < channels; c++) {
            float v = interleaved[i * channels + c];
            double av = fabs((double)v);
            if (av >= 1.0) ts->clipped_samples++;
            if (av > ts->channel_peak[c]) ts->channel_peak[c] = av;
            if (av > ts->peak_linear) ts->peak_linear = av;
        }
    }
    ts->total_samples += frames;
    ts->samples_decoded += frames;
    ts->channels = channels;
    ts->sample_rate = sample_rate;

    frame = av_frame_alloc();
    if (!frame) { track_mark_filter_fail(ts, "analysis_failed"); return; }
    frame->nb_samples = frames;
    frame->format = AV_SAMPLE_FMT_FLT;
    frame->sample_rate = sample_rate;
    if (ts->ch_layout_inited) {
        ret = av_channel_layout_copy(&frame->ch_layout, &ts->ch_layout);
        if (ret < 0) { av_frame_free(&frame); track_mark_filter_fail(ts, "analysis_failed"); return; }
    } else {
        av_channel_layout_default(&frame->ch_layout, channels);
    }
    frame->pts = ts->filter.next_pts;
    ts->filter.next_pts += frames;
    ret = av_frame_get_buffer(frame, 0);
    if (ret < 0) { av_frame_free(&frame); track_mark_filter_fail(ts, "analysis_failed"); return; }
    memcpy(frame->data[0], interleaved, (size_t)frames * (size_t)channels * sizeof(float));
    ret = av_buffersrc_add_frame_flags(ts->filter.src, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
    av_frame_free(&frame);
    if (ret < 0) { fprintf(stderr, "[rv] buffersrc_add_frame failed: %d\n", ret); track_mark_filter_fail(ts, "analysis_failed"); return; }

    for (;;) {
        AVFrame* of = av_frame_alloc();
        if (!of) { track_mark_filter_fail(ts, "analysis_failed"); return; }
        ret = av_buffersink_get_frame(ts->filter.sink, of);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { av_frame_free(&of); break; }
        if (ret < 0) { fprintf(stderr, "[rv] buffersink_get_frame failed: %d\n", ret); av_frame_free(&of); track_mark_filter_fail(ts, "analysis_failed"); return; }
        ts->samples_filtered += of->nb_samples;
        track_handle_frame_metadata(ts, of);
        av_frame_free(&of);
    }
}

static void trackfilter_flush(TrackState* ts) {
    int ret;
    if (!ts || !ts->filter.graph || !ts->filter.src) return;
    if (ts->filter_failed) return;
    ret = av_buffersrc_add_frame_flags(ts->filter.src, NULL, 0);
    if (ret < 0) { fprintf(stderr, "[rv] buffersrc flush failed: %d\n", ret); track_mark_filter_fail(ts, "analysis_failed"); return; }
    for (;;) {
        AVFrame* of = av_frame_alloc();
        if (!of) { track_mark_filter_fail(ts, "analysis_failed"); return; }
        ret = av_buffersink_get_frame(ts->filter.sink, of);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { av_frame_free(&of); break; }
        if (ret < 0) { fprintf(stderr, "[rv] buffersink flush get_frame failed: %d\n", ret); av_frame_free(&of); track_mark_filter_fail(ts, "analysis_failed"); return; }
        ts->samples_filtered += of->nb_samples;
        track_handle_frame_metadata(ts, of);
        av_frame_free(&of);
    }
}


static void feed_float_to_track(TrackState* ts, const float* interleaved, int frames, int channels, int sample_rate, double pts_sec) {
    /* Adjust filter timing: we use sample-count PTS but note packet start.
       For simplicity we push sequentially; the filter sees contiguous samples.
       This keeps analysis stable and uses the decoder output format. */
    (void)pts_sec;
    trackfilter_push(ts, interleaved, frames, channels, sample_rate);
}

typedef struct { double start, end; } VSpan;

typedef struct {
    AVFilterGraph* graph;
    AVFilterContext* src;
    AVFilterContext* sink;
    int w;
    int h;
    int stride_y;
    int stride_uv;
} VideoFilter;

typedef struct {
    int analyzed;
    const char* reason;
    const char* decoder_name;
    MfVideoDecoder* dec;
    int is_h264;
    int is_hevc;

    double duration;

    /* span results from filter metadata */
    int in_black;
    double black_start;
    double black_sum;
    double longest_black;
    VSpan* blacks; int blacks_len; int blacks_cap;

    int in_freeze;
    double freeze_start;
    double freeze_sum;
    double longest_freeze;
    VSpan* freezes; int freezes_len; int freezes_cap;

    long long frames_seen;
    long long frames_decoded;
    long long frames_into_graph;

    double first_pts;
    double last_pts;
    int have_first_pts;
    int have_last_pts;
    double first_pkt_pts;
    double last_pkt_pts;
    int have_first_pkt_pts;
    int have_last_pkt_pts;
    double frame_dur_est;
    double dbg_first_avg_y;
    int dbg_have_first_avg_y;
    double dbg_first_frame_pts;
    int64_t dbg_last_raw_pts100;
    int dbg_have_first_frame_pts;
    double pts_offset;
    int have_pts_offset;

    /* FIFO of packet PTSes for thorough mode (1:1 packet->frame). */
    double* pkt_pts_q;
    int pkt_pts_q_len;
    int pkt_pts_q_cap;
    int pkt_pts_q_head;

    /* Keyframe PTSes recorded during fast keyframe-only pass. */
    double* kf_pts;
    int kf_n;
    int kf_cap;

    VideoFilter vf;
    int filter_failed;
} VideoState;

static void vspan_push(VSpan** arr, int* len, int* cap, double s, double e) {
    VSpan* n; int c;
    if (*len + 1 > *cap) { c = (*cap) ? (*cap * 2) : 8; n = (VSpan*)realloc(*arr, c*sizeof(VSpan)); if (!n) return; *arr=n; *cap=c; }
    (*arr)[*len].start = s; (*arr)[*len].end = e; (*len)++;
}
static void v_close_black(VideoState* vs, double end) {
    double dur; if (!vs->in_black) return; if (end < vs->black_start) end = vs->black_start; dur = end - vs->black_start;
    vs->black_sum += dur; if (dur > vs->longest_black) vs->longest_black = dur; vspan_push(&vs->blacks,&vs->blacks_len,&vs->blacks_cap,vs->black_start,end); vs->in_black=0;
}
static void v_close_freeze(VideoState* vs, double end) {
    double dur; if (!vs->in_freeze) return; if (end < vs->freeze_start) end = vs->freeze_start; dur = end - vs->freeze_start;
    vs->freeze_sum += dur; if (dur > vs->longest_freeze) vs->longest_freeze = dur; vspan_push(&vs->freezes,&vs->freezes_len,&vs->freezes_cap,vs->freeze_start,end); vs->in_freeze=0;
}

static void video_mark_filter_fail(VideoState* vs, const char* reason) {
    if (!vs) return;
    vs->filter_failed = 1;
    vs->analyzed = 0;
    vs->reason = reason ? reason : "analysis_failed";
}

static void vq_push(VideoState* vs, double pts) {
    int tail;
    if (!vs) return;
    if (vs->pkt_pts_q_len >= vs->pkt_pts_q_cap) {
        int newCap = vs->pkt_pts_q_cap ? vs->pkt_pts_q_cap * 2 : 256;
        double* n = (double*)malloc((size_t)newCap * sizeof(double));
        if (!n) return;
        /* compact */
        {
            int i;
            for (i = 0; i < vs->pkt_pts_q_len; i++) n[i] = vs->pkt_pts_q[(vs->pkt_pts_q_head + i) % (vs->pkt_pts_q_cap > 0 ? vs->pkt_pts_q_cap : 1)];
        }
        if (vs->pkt_pts_q) free(vs->pkt_pts_q);
        vs->pkt_pts_q = n;
        vs->pkt_pts_q_cap = newCap;
        vs->pkt_pts_q_head = 0;
    }
    tail = (vs->pkt_pts_q_head + vs->pkt_pts_q_len) % vs->pkt_pts_q_cap;
    vs->pkt_pts_q[tail] = pts;
    vs->pkt_pts_q_len++;
}
static int vq_pop(VideoState* vs, double* out) {
    if (!vs || vs->pkt_pts_q_len <= 0) return 0;
    if (out) *out = vs->pkt_pts_q[vs->pkt_pts_q_head];
    vs->pkt_pts_q_head = (vs->pkt_pts_q_head + 1) % vs->pkt_pts_q_cap;
    vs->pkt_pts_q_len--;
    return 1;
}
static int vq_peek(const VideoState* vs, double* out) {
    if (!vs || vs->pkt_pts_q_len <= 0) return 0;
    if (out) *out = vs->pkt_pts_q[vs->pkt_pts_q_head];
    return 1;
}

static void video_filter_free(VideoState* vs) {
    if (!vs) return;
    if (vs->vf.graph) { avfilter_graph_free(&vs->vf.graph); vs->vf.graph = NULL; }
    vs->vf.src = NULL;
    vs->vf.sink = NULL;
}

static int video_filter_init(VideoState* vs, int w, int h, int stride_y, int stride_uv) {
    char args[512];
    const AVFilter* buffersrc = avfilter_get_by_name("buffer");
    const AVFilter* buffersink = avfilter_get_by_name("buffersink");
    AVFilterInOut* outputs = avfilter_inout_alloc();
    AVFilterInOut* inputs = avfilter_inout_alloc();
    AVFilterGraph* graph = avfilter_graph_alloc();
    int ret = AVERROR(ENOMEM);
    static const char* descr = "scale=320:-2,blackdetect=d=0.5:pix_th=0.10,freezedetect=n=-60dB:d=2";

    if (!vs || !buffersrc || !buffersink || !outputs || !inputs || !graph) goto end;
    if (w <= 0 || h <= 0 || stride_y <= 0) { ret = AVERROR(EINVAL); goto end; }

    snprintf(args, sizeof(args),
        "video_size=%dx%d:pix_fmt=nv12:time_base=1/1000000:pixel_aspect=1/1",
        w, h);

    ret = avfilter_graph_create_filter(&vs->vf.src, buffersrc, "in", args, NULL, graph);
    if (ret < 0) goto end;
    ret = avfilter_graph_create_filter(&vs->vf.sink, buffersink, "out", NULL, NULL, graph);
    if (ret < 0) goto end;

    outputs->name = av_strdup("in");
    outputs->filter_ctx = vs->vf.src;
    outputs->pad_idx = 0;
    outputs->next = NULL;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = vs->vf.sink;
    inputs->pad_idx = 0;
    inputs->next = NULL;

    ret = avfilter_graph_parse_ptr(graph, descr, &inputs, &outputs, NULL);
    if (ret < 0) goto end;
    ret = avfilter_graph_config(graph, NULL);
    if (ret < 0) goto end;

    vs->vf.graph = graph;
    vs->vf.w = w;
    vs->vf.h = h;
    vs->vf.stride_y = stride_y;
    vs->vf.stride_uv = stride_uv;
    graph = NULL;
    ret = 0;

end:
    if (inputs) avfilter_inout_free(&inputs);
    if (outputs) avfilter_inout_free(&outputs);
    if (graph) avfilter_graph_free(&graph);
    if (ret < 0) {
        char errbuf[128]; av_strerror(ret, errbuf, sizeof(errbuf));
        fprintf(stderr, "[rv] video filter init failed: %s\n", errbuf);
        video_mark_filter_fail(vs, "analysis_failed");
        return 0;
    }
    return 1;
}

static void video_handle_metadata(VideoState* vs, AVFrame* frame) {
    AVDictionary* m;
    AVDictionaryEntry* e;
    if (!vs || !frame) return;
    m = frame->metadata;
    if (!m) return;

    e = av_dict_get(m, "lavfi.black_start", NULL, 0);
    if (e && e->value) {
        double t = atof(e->value);
        if (isfinite(t)) { if (!vs->in_black) { vs->in_black = 1; vs->black_start = t; } /* duplicate start: keep existing */ }
    }
    e = av_dict_get(m, "lavfi.black_end", NULL, 0);
    if (e && e->value) {
        double end = atof(e->value);
        if (isfinite(end)) {
            if (vs->in_black) {
                /* Ignore bogus end that does not advance past start; keep span open to close at video end. */
                if (end > vs->black_start + 0.001) v_close_black(vs, end);
            } else {
                AVDictionaryEntry* d = av_dict_get(m, "lavfi.black_duration", NULL, 0);
                if (d && d->value) { double dur = atof(d->value); if (isfinite(dur) && dur > 0.001) { vs->in_black = 1; vs->black_start = end - dur; v_close_black(vs, end); } }
            }
        }
    }

    e = av_dict_get(m, "lavfi.freezedetect.freeze_start", NULL, 0);
    if (e && e->value) {
        double t = atof(e->value);
        if (isfinite(t)) { if (!vs->in_freeze) { vs->in_freeze = 1; vs->freeze_start = t; } }
    }
    e = av_dict_get(m, "lavfi.freezedetect.freeze_end", NULL, 0);
    if (e && e->value) {
        double end = atof(e->value);
        if (isfinite(end)) {
            if (vs->in_freeze) {
                if (end > vs->freeze_start + 0.001) v_close_freeze(vs, end);
            } else {
                AVDictionaryEntry* d = av_dict_get(m, "lavfi.freezedetect.freeze_duration", NULL, 0);
                if (d && d->value) { double dur = atof(d->value); if (isfinite(dur) && dur > 0.001) { vs->in_freeze = 1; vs->freeze_start = end - dur; v_close_freeze(vs, end); } }
            }
        }
    }
}

static double pts100ns_to_sec_or_nan(int64_t pts100ns) {
    /* 0 is a valid PTS. Only negative values (GetSampleTime failure = -1) mean "no time". */
    if (pts100ns < 0) return NAN;
    return (double)pts100ns / 10000000.0;
}

static int rv_test_hooks_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char* v = getenv("RV_TEST_HOOKS");
        cached = (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
    }
    return cached;
}

static unsigned int rv_crc32_update(unsigned int crc, const uint8_t* data, size_t len) {
    size_t i;
    crc = ~crc;
    for (i = 0; i < len; i++) {
        unsigned int bit;
        crc ^= (unsigned int)data[i];
        for (bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void rv_debug_video_frame(const VideoState* vs, const uint8_t* data, int size,
                                 const MfVideoFrameInfo* info, double pts_sec, long long frame_no) {
    int w, h, stride_y, stride_uv, coded_h, crop_x, crop_y;
    unsigned int crc_y = 0;
    double sum_y = 0.0;
    int i;
    if (!rv_test_hooks_enabled() || !vs || !data || !info) return;
    w = info->width; h = info->height; stride_y = info->stride_y; stride_uv = info->stride_uv;
    crop_x = info->crop_x; crop_y = info->crop_y;
    coded_h = info->coded_height > 0 ? info->coded_height : h;
    if (w <= 0 || h <= 0 || stride_y <= 0) return;
    if (stride_uv <= 0) stride_uv = stride_y;
    if (crop_x < 0) crop_x = 0;
    if (crop_y < 0) crop_y = 0;
    /* CRC of the visible Y plane only (w*h bytes, row by row, no stride padding). */
    for (i = 0; i < h; i++) {
        int src_y = crop_y + i;
        size_t off = (size_t)src_y * (size_t)stride_y + (size_t)crop_x;
        if (off + (size_t)w > (size_t)size) break;
        crc_y = rv_crc32_update(crc_y, data + off, (size_t)w);
    }
    for (i = 0; i < h; i++) {
        int j;
        int src_y = crop_y + i;
        const uint8_t* row = data + (size_t)src_y * (size_t)stride_y + (size_t)crop_x;
        if ((size_t)src_y * (size_t)stride_y + (size_t)crop_x + (size_t)w > (size_t)size) break;
        for (j = 0; j < w; j++) sum_y += (double)row[j];
    }
    if (w > 0 && h > 0) sum_y /= (double)w * (double)h;
    fprintf(stderr, "[rvtest] frame=%lld pts=%.6f crc_y=%08X crc_uv=%08X mean_y=%.4f size=%d stride=%d padded_h=%d w=%d h=%d\n",
        frame_no, pts_sec, crc_y, 0u, sum_y, size, stride_y, coded_h, w, h);
    fflush(stderr);
}

static int video_filter_push_frame(VideoState* vs, const uint8_t* data, int size, const MfVideoFrameInfo* info, double pts_sec) {
    AVFrame* frame;
    int ret;
    int w, h, stride_y, stride_uv, coded_h, crop_x, crop_y;
    if (!vs || !data || !info) return 0;
    if (vs->filter_failed) return 0;
    rv_debug_video_frame(vs, data, size, info, pts_sec, vs->frames_seen);
    w = info->width;
    h = info->height;
    stride_y = info->stride_y;
    stride_uv = info->stride_uv > 0 ? info->stride_uv : stride_y;
    crop_x = info->crop_x;
    crop_y = info->crop_y;
    coded_h = info->coded_height > 0 ? info->coded_height : h;
    if (w <= 0 || h <= 0 || stride_y <= 0) { video_mark_filter_fail(vs, "analysis_failed"); return 0; }
    if (crop_x < 0) crop_x = 0;
    if (crop_y < 0) crop_y = 0;

    /* Use coded/padded layout height for plane addressing (padded rows are never copied to graph). */
    if (stride_y > 0 && size > 0) {
        int inferred = (int)((size * 2) / (3 * stride_y));
        if (inferred > coded_h) coded_h = inferred;
    }
    if ((size_t)stride_y * (size_t)coded_h + (size_t)stride_uv * (size_t)((coded_h + 1) / 2) > (size_t)size) {
        int inferred = (stride_y > 0) ? (int)(((size_t)size * 2) / (3 * (size_t)stride_y)) : 0;
        if (inferred >= crop_y + h) coded_h = inferred;
        else {
            video_mark_filter_fail(vs, "analysis_failed");
            return 0;
        }
    }
    if ((size_t)(crop_y + h - 1) * (size_t)stride_y + (size_t)crop_x + (size_t)w > (size_t)size) { video_mark_filter_fail(vs, "analysis_failed"); return 0; }
    if ((size_t)stride_y * (size_t)coded_h + (size_t)(crop_y / 2 + ((h + 1) / 2) - 1) * (size_t)stride_uv + (size_t)crop_x + (size_t)w > (size_t)size) { video_mark_filter_fail(vs, "analysis_failed"); return 0; }

    if (!vs->vf.graph || vs->vf.w != w || vs->vf.h != h) {
        /* Rebuild graph on visible format change (or first frame). Flush old graph first. */
        if (vs->vf.graph) {
            int fret = av_buffersrc_add_frame_flags(vs->vf.src, NULL, 0);
            if (fret >= 0) {
                for (;;) {
                    AVFrame* of = av_frame_alloc();
                    if (!of) break;
                    fret = av_buffersink_get_frame(vs->vf.sink, of);
                    if (fret == AVERROR(EAGAIN) || fret == AVERROR_EOF) { av_frame_free(&of); break; }
                    if (fret < 0) { av_frame_free(&of); break; }
                    video_handle_metadata(vs, of);
                    av_frame_free(&of);
                }
            }
            video_filter_free(vs);
        }
        if (!video_filter_init(vs, w, h, stride_y, stride_uv)) return 0;
    }

    frame = av_frame_alloc();
    if (!frame) { video_mark_filter_fail(vs, "analysis_failed"); return 0; }
    frame->format = AV_PIX_FMT_NV12;
    frame->width = w;
    frame->height = h;
    /* PTS in microseconds (time_base 1/1000000) */
    {
        double pts = pts_sec;
        if (!isfinite(pts) || pts < 0) pts = 0;
        frame->pts = (int64_t)(pts * 1000000.0);
    }
    ret = av_frame_get_buffer(frame, 32);
    if (ret < 0) { av_frame_free(&frame); video_mark_filter_fail(vs, "analysis_failed"); return 0; }
    /* Copy only the visible Y plane. */
    {
        int row;
        for (row = 0; row < h; row++) {
            const uint8_t* src = data + (size_t)(crop_y + row) * (size_t)stride_y + (size_t)crop_x;
            uint8_t* dst = frame->data[0] + (size_t)row * (size_t)frame->linesize[0];
            memcpy(dst, src, (size_t)w);
        }
        /* Copy only the visible UV plane (interleaved NV12). */
        for (row = 0; row < (h + 1) / 2; row++) {
            const uint8_t* src = data + (size_t)stride_y * (size_t)coded_h + (size_t)(crop_y / 2 + row) * (size_t)stride_uv + (size_t)crop_x;
            uint8_t* dst = frame->data[1] + (size_t)row * (size_t)frame->linesize[1];
            memcpy(dst, src, (size_t)w);
        }
    }

    ret = av_buffersrc_add_frame_flags(vs->vf.src, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
    av_frame_free(&frame);
    if (ret < 0) { fprintf(stderr, "[rv] video buffersrc_add_frame failed: %d\n", ret); video_mark_filter_fail(vs, "analysis_failed"); return 0; }
    vs->frames_into_graph++;

    for (;;) {
        AVFrame* of = av_frame_alloc();
        if (!of) { video_mark_filter_fail(vs, "analysis_failed"); return 0; }
        ret = av_buffersink_get_frame(vs->vf.sink, of);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { av_frame_free(&of); break; }
        if (ret < 0) { av_frame_free(&of); video_mark_filter_fail(vs, "analysis_failed"); return 0; }
        video_handle_metadata(vs, of);
        av_frame_free(&of);
    }
    return 1;
}

static void video_filter_flush(VideoState* vs) {
    int ret;
    if (!vs || !vs->vf.graph || !vs->vf.src) return;
    if (vs->filter_failed) return;
    ret = av_buffersrc_add_frame_flags(vs->vf.src, NULL, 0);
    if (ret < 0) { fprintf(stderr, "[rv] video buffersrc flush failed: %d\n", ret); video_mark_filter_fail(vs, "analysis_failed"); return; }
    for (;;) {
        AVFrame* of = av_frame_alloc();
        if (!of) { video_mark_filter_fail(vs, "analysis_failed"); return; }
        ret = av_buffersink_get_frame(vs->vf.sink, of);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { av_frame_free(&of); break; }
        if (ret < 0) { av_frame_free(&of); video_mark_filter_fail(vs, "analysis_failed"); return; }
        video_handle_metadata(vs, of);
        av_frame_free(&of);
    }
}

static void video_finalize(VideoState* vs, double file_duration) {
    double endSec;
    if (!vs) return;
    endSec = vs->duration > 0 ? vs->duration : file_duration;
    if (endSec <= 0 && vs->have_last_pts) endSec = vs->last_pts + (vs->frame_dur_est > 0 ? vs->frame_dur_est : (1.0/30.0));
    if (endSec < 0) endSec = 0;

    /* Flush filter graph so end-of-stream metadata is emitted. */
    video_filter_flush(vs);

    if (vs->in_black) v_close_black(vs, endSec);
    if (vs->in_freeze) v_close_freeze(vs, endSec);

    if (endSec > 0) {
        if (vs->black_sum > endSec) vs->black_sum = endSec;
        if (vs->freeze_sum > endSec) vs->freeze_sum = endSec;
    }

    /* Frame accounting rule: frames into graph == frames decoded. */
    if (vs->frames_decoded <= 0 || vs->frames_into_graph != vs->frames_decoded || vs->filter_failed) {
        vs->analyzed = 0;
        if (!vs->reason) vs->reason = "analysis_failed";
    }
}

static int decode_ff_frame_to_float(AVFrame* frame, float** out, int* out_frames, int* out_channels, int* out_rate){
    int channels, frames, i, c;
    float* buf;
    if(!frame || !out) return 0;
    channels = frame->ch_layout.nb_channels;
    if(channels <= 0) channels = 2;
    frames = frame->nb_samples;
    if(frames <= 0) return 0;
    buf = (float*)malloc((size_t)frames * (size_t)channels * sizeof(float));
    if(!buf) return 0;
    if(frame->format == AV_SAMPLE_FMT_FLT || frame->format == AV_SAMPLE_FMT_FLTP){
        if(frame->format == AV_SAMPLE_FMT_FLT){
            memcpy(buf, frame->data[0], (size_t)frames*(size_t)channels*sizeof(float));
        } else {
            for(i=0;i<frames;i++) for(c=0;c<channels;c++) buf[i*channels+c] = ((float*)frame->extended_data[c])[i];
        }
    } else if(frame->format == AV_SAMPLE_FMT_S16 || frame->format == AV_SAMPLE_FMT_S16P){
        if(frame->format == AV_SAMPLE_FMT_S16){
            const int16_t* s=(const int16_t*)frame->data[0];
            for(i=0;i<frames*channels;i++) buf[i] = (float)s[i] / 32768.0f;
        } else {
            for(i=0;i<frames;i++) for(c=0;c<channels;c++) buf[i*channels+c] = (float)((int16_t*)frame->extended_data[c])[i] / 32768.0f;
        }
    } else if(frame->format == AV_SAMPLE_FMT_S32 || frame->format == AV_SAMPLE_FMT_S32P){
        if(frame->format == AV_SAMPLE_FMT_S32){
            const int32_t* s=(const int32_t*)frame->data[0];
            for(i=0;i<frames*channels;i++) buf[i] = (float)((double)s[i] / 2147483648.0);
        } else {
            for(i=0;i<frames;i++) for(c=0;c<channels;c++) buf[i*channels+c] = (float)((double)((int32_t*)frame->extended_data[c])[i] / 2147483648.0);
        }
    } else {
        free(buf); return 0;
    }
    *out = buf; *out_frames = frames; *out_channels = channels; *out_rate = frame->sample_rate;
    return 1;
}

RM_EXPORT int rm_analyze(const char* utf8path, int thorough, rm_emit_fn emit, void* user) {
    AVFormatContext* fmt = NULL;
    AVDictionary* opts = NULL;
    TrackState* tracks = NULL;
    AVPacket* pkt = NULL;
    int rc;
    unsigned i;
    int nb_tracks = 0;
    int audio_count = 0;
    int video_index = -1;
    long long video_packets = 0;
    long long decode_errors = 0;
    double duration = 0.0;
    long long seen_packets = 0;
    VideoState vs;
    memset(&vs, 0, sizeof(vs));

    if (!utf8path) utf8path = "";
    av_log_set_level(AV_LOG_ERROR);

    av_dict_set(&opts, "codec_whitelist", ff_codec_whitelist(), 0);
    rc = avformat_open_input(&fmt, utf8path, NULL, &opts);
    av_dict_free(&opts);
    if (rc < 0) { emit_error_line(emit,user,"open_failed","Could not open file"); return 1; }
    fmt->codec_whitelist = av_strdup(ff_codec_whitelist());
    avformat_find_stream_info(fmt, NULL);

    if (fmt->duration > 0) duration = (double)fmt->duration / (double)AV_TIME_BASE;

    nb_tracks = (int)fmt->nb_streams;
    tracks = (TrackState*)calloc(nb_tracks > 0 ? nb_tracks : 1, sizeof(TrackState));
    if (!tracks) { avformat_close_input(&fmt); emit_error_line(emit,user,"oom",""); return 2; }
    for(i=0;i<(unsigned)nb_tracks;i++) track_init(&tracks[i]);

    for(i=0;i<fmt->nb_streams;i++){
        AVStream* st = fmt->streams[i];
        AVCodecParameters* par = st->codecpar;
        TrackState* ts = &tracks[i];
        ts->stream_index = (int)i;
        ts->track_start = 0.0;
        ts->track_duration = 0.0;
        if (st->start_time != AV_NOPTS_VALUE && st->time_base.den) {
            double s = (double)st->start_time * (double)st->time_base.num / (double)st->time_base.den;
            if (isfinite(s) && s > 0) ts->track_start = s;
        }
        if (st->duration > 0 && st->time_base.den) {
            double d = (double)st->duration * (double)st->time_base.num / (double)st->time_base.den;
            if (isfinite(d) && d > 0) ts->track_duration = d;
        }
        if (!par) continue;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (video_index < 0 && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
                const char* cname = avcodec_get_name(par->codec_id);
                const char* reason = NULL;
                video_index = (int)i; ts->is_video = 1; ts->analyzed = 0; ts->reason = "not_supported";
                vs.duration = ts->track_duration > 0 ? ts->track_duration : duration;
                if (strcmp(cname, "h264") == 0 || strcmp(cname, "hevc") == 0 || strcmp(cname, "av1") == 0 || strcmp(cname, "vp9") == 0) {
                    const char* sim = getenv("RV_SIM_MISSING_MF_VIDEO_CODEC");
                    if (sim && sim[0] && strcmp(sim, cname) == 0) { ts->reason = "no_windows_codec"; }
                    else {
                        vs.dec = mfvdec_open(cname, par->width, par->height, par->extradata, par->extradata_size, &reason);
                        if (vs.dec) {
                            const char* mfname = "mf:video";
                            if (strcmp(cname, "h264") == 0) mfname = "mf:h264";
                            else if (strcmp(cname, "hevc") == 0 || strcmp(cname, "h265") == 0) mfname = "mf:hevc";
                            else if (strcmp(cname, "av1") == 0) mfname = "mf:av1";
                            else if (strcmp(cname, "vp9") == 0) mfname = "mf:vp9";
                            ts->analyzed = 1; ts->reason = NULL; ts->decoder_name = mfname;
                            vs.analyzed = 1; vs.decoder_name = mfname;
                            vs.is_h264 = (strcmp(cname,"h264")==0);
                            vs.is_hevc = (strcmp(cname,"hevc")==0 || strcmp(cname,"h265")==0);
                        } else {
                            ts->reason = reason ? reason : "no_windows_codec";
                            ts->analyzed = 0;
                        }
                    }
                } else {
                    ts->reason = "unsupported_format";
                }
            }
            continue;
        }
        if (par->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        ts->is_audio = 1;
        ts->audio_index = ++audio_count; /* 1-based */
        ts->channels = par->ch_layout.nb_channels > 0 ? par->ch_layout.nb_channels : 2;
        ts->sample_rate = par->sample_rate > 0 ? par->sample_rate : 48000;
        ensure_channels(ts, ts->channels);

        {
            const char* cname = avcodec_get_name(par->codec_id);
            int is_pcm = (strncmp(cname, "pcm_", 4) == 0);
            int is_flac = (strcmp(cname, "flac") == 0);
            int is_aac = (strcmp(cname, "aac") == 0);
            int is_mp3 = (strcmp(cname, "mp3") == 0);
            int is_opus = (strcmp(cname, "opus") == 0);

            if (is_pcm || is_flac) {
                const AVCodec* dec = avcodec_find_decoder(par->codec_id);
                if (!dec || !is_allowed_ff_decoder(dec->name)) { ts->reason = "unsupported_format"; continue; }
                ts->dec_ctx = avcodec_alloc_context3(dec);
                if (!ts->dec_ctx) { ts->reason = "unsupported_format"; continue; }
                avcodec_parameters_to_context(ts->dec_ctx, par);
                ts->dec_ctx->thread_count = 1;
                if (avcodec_open2(ts->dec_ctx, dec, NULL) < 0) { avcodec_free_context(&ts->dec_ctx); ts->reason="unsupported_format"; continue; }
                ts->analyzed = 1; ts->decoder_name = dec->name; ts->use_mf = 0;
            } else if (is_aac || is_mp3 || is_opus) {
                const char* reason = NULL;
                const char* mname = is_aac ? "aac" : (is_mp3 ? "mp3" : "opus");
                const char* sim = getenv("RV_SIM_MISSING_MF_CODEC");
                if (sim && sim[0] && strcmp(sim, mname) == 0) { ts->analyzed = 0; ts->reason = "no_windows_codec"; continue; }
                ts->mf_dec = mfdec_open(mname, ts->channels, ts->sample_rate, par->extradata, par->extradata_size, &reason);
                if (!ts->mf_dec) { ts->analyzed = 0; ts->reason = reason ? reason : "no_windows_codec"; continue; }
                ts->analyzed = 1; ts->decoder_name = is_aac?"mf:aac":(is_mp3?"mf:mp3":"mf:opus"); ts->use_mf = 1;
            } else {
                ts->reason = "unsupported_format";
            }
        }
    }

    int fast_decode_all = 0;
    if (!thorough && video_index >= 0 && vs.dec) {
        /* Fast mode fallback: if only one key frame or gaps > 10s between key frames,
           decode completely. Determined by a lightweight pre-scan. */
        AVFormatContext* scan_fmt = NULL;
        AVDictionary* scan_opts = NULL;
        av_dict_set(&scan_opts, "codec_whitelist", ff_codec_whitelist(), 0);
        if (avformat_open_input(&scan_fmt, utf8path, NULL, &scan_opts) >= 0) {
            AVPacket* sp = av_packet_alloc();
            int kcount = 0; double last_kpts = 0.0; int have_last_k = 0; double max_gap = 0.0;
            if (scan_fmt->codec_whitelist) { av_free(scan_fmt->codec_whitelist); scan_fmt->codec_whitelist = NULL; }
            scan_fmt->codec_whitelist = av_strdup(ff_codec_whitelist());
            avformat_find_stream_info(scan_fmt, NULL);
            if (sp) {
                while (av_read_frame(scan_fmt, sp) >= 0) {
                    if (sp->stream_index == video_index) {
                        if (sp->flags & AV_PKT_FLAG_KEY) {
                            double kpts = 0.0; int have_kpts = 0;
                            AVStream* vst = (scan_fmt->nb_streams > (unsigned)video_index) ? scan_fmt->streams[video_index] : NULL;
                            if (vst && vst->time_base.den) {
                                if (sp->pts != AV_NOPTS_VALUE) { kpts = (double)sp->pts * (double)vst->time_base.num / (double)vst->time_base.den; have_kpts = 1; }
                                else if (sp->dts != AV_NOPTS_VALUE) { kpts = (double)sp->dts * (double)vst->time_base.num / (double)vst->time_base.den; have_kpts = 1; }
                            }
                            kcount++;
                            if (have_last_k && have_kpts) { double gap = kpts - last_kpts; if (gap > max_gap) max_gap = gap; }
                            if (have_kpts) { last_kpts = kpts; have_last_k = 1; }
                        }
                    }
                    av_packet_unref(sp);
                }
                av_packet_free(sp);
            }
            if (kcount <= 1 || max_gap > 10.0) fast_decode_all = 1;
            avformat_close_input(&scan_fmt);
        }
    }

    pkt = av_packet_alloc();
    if (!pkt) { emit_error_line(emit,user,"oom",""); goto cleanup; }

    for (;;) {
        int read_rc = av_read_frame(fmt, pkt);
        if (read_rc < 0) {
            if (read_rc != AVERROR_EOF) { decode_errors++; fprintf(stderr, "[rv] av_read_frame error %d\n", read_rc); }
            break;
        }
        AVStream* st; TrackState* ts;
        if (pkt->stream_index < 0 || pkt->stream_index >= nb_tracks) { av_packet_unref(pkt); continue; }
        st = fmt->streams[pkt->stream_index];
        ts = &tracks[pkt->stream_index];
        seen_packets++;

        if (ts->is_video) {
            /* Count all packets for AverageFps. */
            video_packets++;
            /* Track video packet PTS for average FPS (use video's own first/last packet time + one frame). */
            {
                double pkt_pts = NAN;
                if (pkt->pts != AV_NOPTS_VALUE && st->time_base.den) pkt_pts = (double)pkt->pts * (double)st->time_base.num / (double)st->time_base.den;
                else if (pkt->dts != AV_NOPTS_VALUE && st->time_base.den) pkt_pts = (double)pkt->dts * (double)st->time_base.num / (double)st->time_base.den;
                if (isfinite(pkt_pts)) {
                    if (!vs.have_first_pkt_pts) { vs.first_pkt_pts = pkt_pts; vs.have_first_pkt_pts = 1; }
                    vs.last_pkt_pts = pkt_pts; vs.have_last_pkt_pts = 1;
                }
            }
            if (ts->analyzed && vs.dec) {
                int is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
                int do_decode = thorough ? 1 : (is_key || fast_decode_all);
                if (do_decode) {
                    uint8_t* send_data = pkt->data;
                    int send_size = pkt->size;
                    uint8_t* conv = NULL; int conv_size = 0; int conv_key = 0;
                    if (vs.is_h264) {
                        conv = h264_avcc_to_annexb(pkt->data, pkt->size, st->codecpar->extradata, st->codecpar->extradata_size, &conv_size, &conv_key);
                        if (conv && conv_size > 0) { send_data = conv; send_size = conv_size; if (conv_key) is_key = 1; }
                    } else if (vs.is_hevc) {
                        conv = hevc_hvcc_to_annexb(pkt->data, pkt->size, st->codecpar->extradata, st->codecpar->extradata_size, &conv_size, &conv_key);
                        if (conv && conv_size > 0) { send_data = conv; send_size = conv_size; if (conv_key) is_key = 1; }
                    }
                    if (send_data && send_size > 0) {
                        double pts_sec = 0.0;
                        if (pkt->pts != AV_NOPTS_VALUE && st->time_base.den) pts_sec = (double)pkt->pts * (double)st->time_base.num / (double)st->time_base.den;
                        else if (pkt->dts != AV_NOPTS_VALUE && st->time_base.den) pts_sec = (double)pkt->dts * (double)st->time_base.num / (double)st->time_base.den;
                        if (!isfinite(pts_sec) || pts_sec < 0) pts_sec = 0.0;
                        {
                            int64_t pts100 = (int64_t)(pts_sec * 10000000.0);
                            if (!mfvdec_send(vs.dec, send_data, send_size, pts100, is_key)) {
                                decode_errors++;
                            } else {
                                /* Fast mode (keyframe-only, no gap/one-key fallback): drain+flush per key frame.
                                   One key frame in = one picture out; use the PACKET time. */
                                if (!thorough && !fast_decode_all) {
                                    int got_pic = 0;
                                    mfvdec_drain_keyframe(vs.dec);
                                    for (;;) {
                                        uint8_t* out=NULL; int out_size=0; MfVideoFrameInfo info; int64_t out_pts100 = -1;
                                        int rr = mfvdec_receive(vs.dec, &out, &out_size, &info, &out_pts100);
                                        if (rr == 2) continue;
                                        if (rr == 1 && out && out_size>0) {
                                            double fpts = pts_sec; /* take the time of the PACKET */
                                            if (!isfinite(fpts) || fpts < 0) fpts = 0.0;
                                            vs.frames_seen++;
                                            vs.frames_decoded++;
                                            if (vs.have_last_pts) { double d = fpts - vs.last_pts; if (d > 0 && d < 10.0) vs.frame_dur_est = d; }
                                            else { vs.have_first_pts = 1; vs.first_pts = fpts; }
                                            vs.last_pts = fpts; vs.have_last_pts = 1;
                                            if (!video_filter_push_frame(&vs, out, out_size, &info, fpts)) { /* filter_failed set inside */ }
                                            mfvdec_free_output(out);
                                            got_pic++;
                                            continue;
                                        }
                                        if (out) mfvdec_free_output(out);
                                        if (rr < 0) { decode_errors++; }
                                        break;
                                    }
                                    if (got_pic == 0) {
                                        /* key frame gave no picture: count it */
                                        decode_errors++;
                                    } else {
                                        /* Record keyframe PTS for span-support verification. */
                                        if (vs.kf_n >= vs.kf_cap) {
                                            int nc = vs.kf_cap ? vs.kf_cap * 2 : 64;
                                            double* nn = (double*)realloc(vs.kf_pts, (size_t)nc * sizeof(double));
                                            if (nn) { vs.kf_pts = nn; vs.kf_cap = nc; }
                                        }
                                        if (vs.kf_pts && vs.kf_n < vs.kf_cap) vs.kf_pts[vs.kf_n++] = pts_sec;
                                    }
                                    mfvdec_flush(vs.dec);
                                } else {
                                    /* Thorough mode (or fast fallback): time of each picture is the time of its own packet (decoder PTS corrected for constant MF delay). */
                                    vq_push(&vs, pts_sec);
                                    for (;;) {
                                        uint8_t* out=NULL; int out_size=0; MfVideoFrameInfo info; int64_t out_pts100= -1;
                                        int rr = mfvdec_receive(vs.dec, &out, &out_size, &info, &out_pts100);
                                        if (rr == 2) continue;
                                        if (rr == 1 && out && out_size>0) {
                                            double fpts;
                                            vs.dbg_last_raw_pts100 = out_pts100;
                                            if (rv_test_hooks_enabled()) { fprintf(stderr, "[rvtest] raw_pts100=%lld\n", (long long)out_pts100); fflush(stderr); }
                                            double fpts_dec = pts100ns_to_sec_or_nan(out_pts100);
                                            if (isfinite(fpts_dec)) {
                                                if (!vs.have_pts_offset) {
                                                    double ref = NAN;
                                                    /* Use the packet PTS for THIS frame (queue head), not the first packet.
                                                       The first decoder output can have no PTS (-1); learning offset from a
                                                       later frame against first_pkt_pts shifts everything by one frame. */
                                                    if (!vq_peek(&vs, &ref) && vs.have_first_pkt_pts) ref = vs.first_pkt_pts;
                                                    if (isfinite(ref)) {
                                                        double off = fpts_dec - ref;
                                                        vs.pts_offset = (off > 0.01) ? off : 0.0;
                                                    } else {
                                                        vs.pts_offset = 0.0;
                                                    }
                                                    vs.have_pts_offset = 1;
                                                }
                                                fpts = fpts_dec - vs.pts_offset;
                                                /* Keep queue in sync with decoded output. */
                                                { double dummy; vq_pop(&vs, &dummy); }
                                            } else {
                                                if (!vq_pop(&vs, &fpts)) fpts = vs.have_last_pts ? (vs.last_pts + (vs.frame_dur_est>0?vs.frame_dur_est:1.0/30.0)) : pts_sec;
                                            }
                                            if (!isfinite(fpts) || fpts < 0) fpts = 0.0;
                                            vs.frames_seen++;
                                            vs.frames_decoded++;
                                            if (vs.have_last_pts) { double d = fpts - vs.last_pts; if (d > 0 && d < 10.0) vs.frame_dur_est = d; }
                                            else { vs.first_pts = fpts; vs.have_first_pts = 1; }
                                            vs.last_pts = fpts; vs.have_last_pts = 1;
                                            if (!video_filter_push_frame(&vs, out, out_size, &info, fpts)) { /* filter_failed set inside */ }
                                            mfvdec_free_output(out);
                                            continue;
                                        }
                                        if (out) mfvdec_free_output(out);
                                        if (rr < 0) { decode_errors++; }
                                        break;
                                    }
                                }
                            }
                        }
                    } else {
                        decode_errors++;
                    }
                    if (conv) free(conv);
                }
            }
            av_packet_unref(pkt);
        } else if (ts->is_audio && ts->analyzed) {
            /* C: Fast mode skips frames only for video; every audio packet is decoded in both modes. */
            if (ts->use_mf && ts->mf_dec) {
                int64_t pts100 = -1;
                double pts_sec = 0.0;
                if (pkt->pts != AV_NOPTS_VALUE && st->time_base.den) {
                    pts_sec = (double)pkt->pts * (double)st->time_base.num / (double)st->time_base.den;
                    pts100 = (int64_t)(pts_sec * 10000000.0);
                } else if (pkt->dts != AV_NOPTS_VALUE && st->time_base.den) {
                    pts_sec = (double)pkt->dts * (double)st->time_base.num / (double)st->time_base.den;
                    pts100 = (int64_t)(pts_sec * 10000000.0);
                }
                if (!mfdec_send(ts->mf_dec, pkt->data, pkt->size, pts100)) {
                    /* Send failed: count but keep draining output to avoid stalling. */
                    decode_errors++;
                }
                for(;;){
                    uint8_t* out=NULL; int out_size=0; MfPcmInfo info; int rr = mfdec_receive(ts->mf_dec, &out, &out_size, &info);
                    if (rr == 2) continue;
                    if (rr == 1 && out && out_size>0) {
                        int spc=0; float* f = mfdec_to_float(out, out_size, &info, &spc);
                        if (f && spc>0) {
                            int ch = info.channels > 0 ? info.channels : ts->channels;
                            int sr = info.sample_rate > 0 ? info.sample_rate : ts->sample_rate;
                            feed_float_to_track(ts, f, spc, ch, sr, pts_sec);
                            free(f);
                        }
                        mfdec_free_output(out);
                        continue;
                    }
                    if (out) mfdec_free_output(out);
                    if (rr < 0) { decode_errors++; fprintf(stderr, "[rv] mf receive error\n"); }
                    break;
                }
            } else if (ts->dec_ctx) {
                AVFrame* frame = av_frame_alloc();
                int ret;
                if (!frame) { av_packet_unref(pkt); break; }
                ret = avcodec_send_packet(ts->dec_ctx, pkt);
                if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) decode_errors++;
                for (;;) {
                    ret = avcodec_receive_frame(ts->dec_ctx, frame);
                    if (ret == 0) {
                        float* buf=NULL; int out_frames=0, out_ch=0, out_rate=0;
                        if (decode_ff_frame_to_float(frame, &buf, &out_frames, &out_ch, &out_rate)) {
                            double pts_sec = 0.0;
                            if (frame->pts != AV_NOPTS_VALUE && st->time_base.den) pts_sec = (double)frame->pts * (double)st->time_base.num / (double)st->time_base.den;
                            feed_float_to_track(ts, buf, out_frames, out_ch, out_rate > 0 ? out_rate : ts->sample_rate, pts_sec);
                            free(buf);
                        }
                        av_frame_unref(frame);
                        continue;
                    }
                    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
                    decode_errors++;
                    break;
                }
                av_frame_free(&frame);
            }
            av_packet_unref(pkt);
        } else {
            av_packet_unref(pkt);
        }

        if ((seen_packets % 200) == 0) {
            double p = 0.0;
            if (fmt->pb) {
                int64_t pos = avio_tell(fmt->pb);
                int64_t sz = avio_size(fmt->pb);
                if (sz > 0 && pos > 0) p = (double)pos / (double)sz;
            }
            if (p < 0) p = 0;
            if (p > 0.99) p = 0.99;
            emit_progress(emit, user, p);
        }
    }
    av_packet_free(&pkt); pkt = NULL;

    /* drain decoders */
    for(i=0;i<(unsigned)nb_tracks;i++){
        TrackState* ts = &tracks[i];
        if (!ts->analyzed) continue;
        if (ts->use_mf && ts->mf_dec) {
            mfdec_drain(ts->mf_dec);
            for(;;){
                uint8_t* out=NULL; int out_size=0; MfPcmInfo info; int rr = mfdec_receive(ts->mf_dec, &out, &out_size, &info);
                if (rr == 2) continue;
                if (rr == 1 && out && out_size>0) {
                    int spc=0; float* f = mfdec_to_float(out, out_size, &info, &spc);
                    if (f && spc>0) {
                        int ch = info.channels > 0 ? info.channels : ts->channels;
                        int sr = info.sample_rate > 0 ? info.sample_rate : ts->sample_rate;
                        feed_float_to_track(ts, f, spc, ch, sr, 0.0);
                        free(f);
                    }
                    mfdec_free_output(out);
                    continue;
                }
                if (rr < 0) decode_errors++;
                if (out) mfdec_free_output(out);
                break;
            }
        } else if (ts->dec_ctx) {
            AVFrame* frame = av_frame_alloc();
            if(frame){
                int ret = avcodec_send_packet(ts->dec_ctx, NULL);
                if (ret < 0 && ret != AVERROR_EOF) decode_errors++;
                while ((ret = avcodec_receive_frame(ts->dec_ctx, frame)) == 0) {
                    float* buf=NULL; int out_frames=0, out_ch=0, out_rate=0;
                    if (decode_ff_frame_to_float(frame, &buf, &out_frames, &out_ch, &out_rate)) {
                        feed_float_to_track(ts, buf, out_frames, out_ch, out_rate > 0 ? out_rate : ts->sample_rate, 0.0);
                        free(buf);
                    }
                    av_frame_unref(frame);
                }
                if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) decode_errors++;
                av_frame_free(&frame);
            }
        }
        /* flush filter graph to collect final metadata (silence end etc.) */
        trackfilter_flush(ts);

        /* A track is analyzed only if filters received every decoded sample. */
        if (ts->filter_failed || ts->samples_filtered != ts->samples_decoded) {
            if (ts->analyzed) {
                fprintf(stderr, "[rv] track %d analysis incomplete: decoded=%lld filtered=%lld failed=%d\n",
                    ts->audio_index, ts->samples_decoded, ts->samples_filtered, ts->filter_failed);
            }
            ts->analyzed = 0;
            if (!ts->reason) ts->reason = "analysis_failed";
        }
    }

    /* drain video decoder */
    if (vs.dec && vs.analyzed) {
        if (thorough || fast_decode_all) {
            /* Thorough / full-decode fast fallback: drain once at end and collect all frames. */
            mfvdec_drain(vs.dec);
            for (;;) {
                uint8_t* out=NULL; int out_size=0; MfVideoFrameInfo info; int64_t out_pts100 = -1;
                int rr = mfvdec_receive(vs.dec, &out, &out_size, &info, &out_pts100);
                if (rr == 2) continue;
                if (rr == 1 && out && out_size>0) {
                    double fpts;
                    vs.dbg_last_raw_pts100 = out_pts100;
                    if (rv_test_hooks_enabled()) { fprintf(stderr, "[rvtest] raw_pts100=%lld\n", (long long)out_pts100); fflush(stderr); }
                    double fpts_dec = pts100ns_to_sec_or_nan(out_pts100);
                    if (isfinite(fpts_dec)) {
                        if (!vs.have_pts_offset) {
                            double ref = NAN;
                            if (!vq_peek(&vs, &ref) && vs.have_first_pkt_pts) ref = vs.first_pkt_pts;
                            if (isfinite(ref)) {
                                double off = fpts_dec - ref;
                                vs.pts_offset = (off > 0.01) ? off : 0.0;
                            } else {
                                vs.pts_offset = 0.0;
                            }
                            vs.have_pts_offset = 1;
                        }
                        fpts = fpts_dec - vs.pts_offset;
                        { double dummy; vq_pop(&vs, &dummy); }
                    } else {
                        if (!vq_pop(&vs, &fpts)) {
                            double frameDur = (vs.frame_dur_est > 0 ? vs.frame_dur_est : (1.0/30.0));
                            if (vs.have_last_pts) fpts = vs.last_pts + frameDur;
                            else fpts = (vs.have_first_pkt_pts ? vs.first_pkt_pts : 0.0) + (double)vs.frames_decoded * frameDur;
                        }
                    }
                    if (!isfinite(fpts) || fpts < 0) fpts = 0.0;
                    vs.frames_seen++;
                    vs.frames_decoded++;
                    if (vs.have_last_pts) { double d = fpts - vs.last_pts; if (d > 0 && d < 10.0) vs.frame_dur_est = d; }
                    else { vs.first_pts = fpts; vs.have_first_pts = 1; }
                    vs.last_pts = fpts; vs.have_last_pts = 1;
                    if (!video_filter_push_frame(&vs, out, out_size, &info, fpts)) { /* filter_failed set inside */ }
                    mfvdec_free_output(out);
                    continue;
                }
                if (out) mfvdec_free_output(out);
                if (rr < 0) { decode_errors++; }
                break;
            }
            /* Thorough mode: every packet that is a frame must come out after the final drain.
               Compare counts, report the difference as decode errors. */
            if (thorough && video_packets > vs.frames_decoded) {
                long long diff = video_packets - vs.frames_decoded;
                if (diff > 0) decode_errors += (int)diff;
            }
        } else {
            /* Fast keyframe-only mode: already drained/flushed per keyframe. Nothing to do. */
            /* But if none at all decoded, mark not analyzed (handled below). */
        }

        /* Finalize: flush filter graph, close open spans at end, validate frame accounting. */
        video_finalize(&vs, duration);

        /* Fast keyframe-only: if candidates lack enough keyframe proof, decode section completely before reporting. */
        if (!thorough && !fast_decode_all && vs.analyzed && (vs.blacks_len > 0 || vs.freezes_len > 0)) {
            int need_redo = 0;
            int bi, fi;
            for (bi = 0; bi < vs.blacks_len && !need_redo; bi++) {
                int support = 0; int ki;
                for (ki = 0; ki < vs.kf_n; ki++) { if (vs.kf_pts[ki] >= vs.blacks[bi].start - 0.5 && vs.kf_pts[ki] <= vs.blacks[bi].end + 0.5) support++; }
                if (support < 2) need_redo = 1;
            }
            for (fi = 0; fi < vs.freezes_len && !need_redo; fi++) {
                int support = 0; int ki; double last = -1e30; int in_row = 0; int max_row = 0;
                for (ki = 0; ki < vs.kf_n; ki++) {
                    if (vs.kf_pts[ki] >= vs.freezes[fi].start - 0.5 && vs.kf_pts[ki] <= vs.freezes[fi].end + 0.5) {
                        if (in_row && (vs.kf_pts[ki] - last) > 10.5) { if (in_row > max_row) max_row = in_row; in_row = 1; }
                        else in_row++;
                        last = vs.kf_pts[ki];
                    } else {
                        if (in_row > max_row) max_row = in_row;
                        in_row = 0;
                    }
                }
                if (in_row > max_row) max_row = in_row;
                if (max_row < 3) need_redo = 1;
            }
            if (need_redo) {
                /* Redo video decode fully (section-complete proof). */
                AVFormatContext* fmt2 = NULL;
                AVDictionary* opts2 = NULL;
                AVPacket* pkt2 = NULL;
                AVStream* vst2 = NULL;
                int v_idx2 = video_index;
                /* reset video results */
                video_filter_free(&vs);
                if (vs.blacks) { free(vs.blacks); vs.blacks = NULL; } vs.blacks_len = 0; vs.blacks_cap = 0;
                if (vs.freezes) { free(vs.freezes); vs.freezes = NULL; } vs.freezes_len = 0; vs.freezes_cap = 0;
                vs.in_black = 0; vs.black_start = 0; vs.black_sum = 0; vs.longest_black = 0;
                vs.in_freeze = 0; vs.freeze_start = 0; vs.freeze_sum = 0; vs.longest_freeze = 0;
                vs.frames_seen = 0; vs.frames_decoded = 0; vs.frames_into_graph = 0;
                vs.have_first_pts = 0; vs.have_last_pts = 0; vs.first_pts = 0; vs.last_pts = 0; vs.frame_dur_est = 0;
                vs.have_first_pkt_pts = 0; vs.have_last_pkt_pts = 0; vs.first_pkt_pts = 0; vs.last_pkt_pts = 0;
                vs.pts_offset = 0; vs.have_pts_offset = 0;
                if (vs.pkt_pts_q) { free(vs.pkt_pts_q); vs.pkt_pts_q = NULL; } vs.pkt_pts_q_len = 0; vs.pkt_pts_q_cap = 0; vs.pkt_pts_q_head = 0;
                vs.analyzed = 1; vs.filter_failed = 0; vs.reason = NULL;
                if (vs.dec) { mfvdec_close(vs.dec); vs.dec = NULL; }
                /* reopen decoder */
                av_dict_set(&opts2, "codec_whitelist", ff_codec_whitelist(), 0);
                if (avformat_open_input(&fmt2, utf8path, NULL, &opts2) >= 0) {
                    if (fmt2->codec_whitelist) { av_free(fmt2->codec_whitelist); fmt2->codec_whitelist = NULL; }
                    fmt2->codec_whitelist = av_strdup(ff_codec_whitelist());
                    avformat_find_stream_info(fmt2, NULL);
                    if (v_idx2 >= 0 && (unsigned)v_idx2 < fmt2->nb_streams) {
                        AVCodecParameters* par2 = fmt2->streams[v_idx2]->codecpar;
                        const char* cname2 = avcodec_get_name(par2->codec_id);
                        const char* reason2 = NULL;
                        vst2 = fmt2->streams[v_idx2];
                        vs.dec = mfvdec_open(cname2, par2->width, par2->height, par2->extradata, par2->extradata_size, &reason2);
                        if (vs.dec) {
                            vs.analyzed = 1; vs.is_h264 = (strcmp(cname2,"h264")==0); vs.is_hevc = (strcmp(cname2,"hevc")==0 || strcmp(cname2,"h265")==0);
                            pkt2 = av_packet_alloc();
                            if (pkt2) {
                                while (av_read_frame(fmt2, pkt2) >= 0) {
                                    if (pkt2->stream_index == v_idx2) {
                                        double pkt_pts2 = NAN;
                                        if (pkt2->pts != AV_NOPTS_VALUE && vst2->time_base.den) pkt_pts2 = (double)pkt2->pts * (double)vst2->time_base.num / (double)vst2->time_base.den;
                                        else if (pkt2->dts != AV_NOPTS_VALUE && vst2->time_base.den) pkt_pts2 = (double)pkt2->dts * (double)vst2->time_base.num / (double)vst2->time_base.den;
                                        if (isfinite(pkt_pts2)) { if (!vs.have_first_pkt_pts) { vs.first_pkt_pts = pkt_pts2; vs.have_first_pkt_pts = 1; } vs.last_pkt_pts = pkt_pts2; vs.have_last_pkt_pts = 1; }
                                        {
                                            uint8_t* send_data2 = pkt2->data; int send_size2 = pkt2->size;
                                            uint8_t* conv2 = NULL; int conv_size2=0, conv_key2=0;
                                            if (vs.is_h264) { conv2 = h264_avcc_to_annexb(pkt2->data, pkt2->size, par2->extradata, par2->extradata_size, &conv_size2, &conv_key2); if (conv2 && conv_size2>0) { send_data2=conv2; send_size2=conv_size2; } }
                                            else if (vs.is_hevc) { conv2 = hevc_hvcc_to_annexb(pkt2->data, pkt2->size, par2->extradata, par2->extradata_size, &conv_size2, &conv_key2); if (conv2 && conv_size2>0) { send_data2=conv2; send_size2=conv_size2; } }
                                            if (send_data2 && send_size2>0) {
                                                double pts_sec2 = 0.0;
                                                if (pkt2->pts != AV_NOPTS_VALUE && vst2->time_base.den) pts_sec2 = (double)pkt2->pts * (double)vst2->time_base.num / (double)vst2->time_base.den;
                                                else if (pkt2->dts != AV_NOPTS_VALUE && vst2->time_base.den) pts_sec2 = (double)pkt2->dts * (double)vst2->time_base.num / (double)vst2->time_base.den;
                                                if (!isfinite(pts_sec2) || pts_sec2 < 0) pts_sec2 = 0.0;
                                                vq_push(&vs, pts_sec2);
                                                if (mfvdec_send(vs.dec, send_data2, send_size2, (int64_t)(pts_sec2*10000000.0), (pkt2->flags & AV_PKT_FLAG_KEY)!=0)) {
                                                    for (;;) {
                                                        uint8_t* out2=NULL; int out_size2=0; MfVideoFrameInfo info2; int64_t out_pts100_2=-1;
                                                        int rr2 = mfvdec_receive(vs.dec, &out2, &out_size2, &info2, &out_pts100_2);
                                                        if (rr2 == 2) continue;
                                                        if (rr2 == 1 && out2 && out_size2>0) {
                                                            double fpts2;
                                                            if (!vq_pop(&vs, &fpts2)) { double fd=(vs.frame_dur_est>0?vs.frame_dur_est:1.0/30.0); fpts2 = vs.have_last_pts ? (vs.last_pts+fd) : (vs.have_first_pkt_pts?vs.first_pkt_pts:0.0); }
                                                            if (!isfinite(fpts2) || fpts2 < 0) fpts2 = 0.0;
                                                            vs.frames_seen++; vs.frames_decoded++;
                                                            if (vs.have_last_pts) { double d=fpts2-vs.last_pts; if (d>0 && d<10.0) vs.frame_dur_est=d; } else { vs.first_pts=fpts2; vs.have_first_pts=1; }
                                                            vs.last_pts=fpts2; vs.have_last_pts=1;
                                                            video_filter_push_frame(&vs, out2, out_size2, &info2, fpts2);
                                                            mfvdec_free_output(out2);
                                                            continue;
                                                        }
                                                        if (out2) mfvdec_free_output(out2);
                                                        if (rr2 < 0) decode_errors++;
                                                        break;
                                                    }
                                                } else { decode_errors++; }
                                            } else { decode_errors++; }
                                            if (conv2) free(conv2);
                                        }
                                    }
                                    av_packet_unref(pkt2);
                                }
                                av_packet_free(pkt2);
                                pkt2 = NULL;
                            }
                            /* drain */
                            mfvdec_drain(vs.dec);
                            for (;;) {
                                uint8_t* out2=NULL; int out_size2=0; MfVideoFrameInfo info2; int64_t out_pts100_2=-1;
                                int rr2 = mfvdec_receive(vs.dec, &out2, &out_size2, &info2, &out_pts100_2);
                                if (rr2 == 2) continue;
                                if (rr2 == 1 && out2 && out_size2>0) {
                                    double fpts2; double fd=(vs.frame_dur_est>0?vs.frame_dur_est:1.0/30.0);
                                    if (!vq_pop(&vs, &fpts2)) { fpts2 = vs.have_last_pts ? (vs.last_pts+fd) : 0.0; }
                                    if (!isfinite(fpts2) || fpts2 < 0) fpts2 = 0.0;
                                    vs.frames_seen++; vs.frames_decoded++;
                                    if (vs.have_last_pts) { double d=fpts2-vs.last_pts; if (d>0 && d<10.0) vs.frame_dur_est=d; } else { vs.first_pts=fpts2; vs.have_first_pts=1; }
                                    vs.last_pts=fpts2; vs.have_last_pts=1;
                                    video_filter_push_frame(&vs, out2, out_size2, &info2, fpts2);
                                    mfvdec_free_output(out2);
                                    continue;
                                }
                                if (out2) mfvdec_free_output(out2);
                                if (rr2 < 0) decode_errors++;
                                break;
                            }
                        } else {
                            vs.analyzed = 0; vs.reason = reason2 ? reason2 : "no_windows_codec";
                        }
                    }
                    avformat_close_input(&fmt2);
                } else {
                    vs.analyzed = 0; vs.reason = "analysis_failed";
                }
                video_finalize(&vs, duration);
            }
        }

        /* if we decoded no frames at all, mark not analyzed */
        if (vs.frames_decoded <= 0) {
            vs.analyzed = 0;
            vs.reason = "analysis_failed";
        }
        if (!vs.analyzed) {
            if (video_index >= 0) { tracks[video_index].analyzed = 0; tracks[video_index].reason = vs.reason ? vs.reason : "analysis_failed"; }
        }
    } else if (vs.dec && !vs.analyzed) {
        /* ensure closed */
    }

    /* finalize per-track results */
    for(i=0;i<(unsigned)nb_tracks;i++){
        TrackState* ts = &tracks[i];
        double trackDur = ts->track_duration;
        double endSec;
        if (trackDur <= 0 && ts->sample_rate > 0 && ts->total_samples > 0) trackDur = (double)ts->total_samples / (double)ts->sample_rate;
        if (trackDur <= 0 && duration > 0) {
            trackDur = duration - ts->track_start;
            if (trackDur <= 0) trackDur = duration;
        }
        endSec = ts->track_start + trackDur;
        if (ts->is_audio && ts->analyzed) {
            if (ts->in_silence) {
                double durSil = endSec - ts->silence_start;
                if (durSil >= 1.0) close_silence(ts, endSec);
                else ts->in_silence = 0;
            }
            {
                int si; double sum=0; for(si=0;si<ts->spans_len;si++){ double d=ts->spans[si].end-ts->spans[si].start; if(d>0) sum+=d; }
                ts->silence_seconds_sum = sum;
            }
            if (trackDur > 0) ts->silence_seconds_sum = (ts->silence_seconds_sum / trackDur) * 100.0;
            else ts->silence_seconds_sum = 0.0;
            if (ts->silence_seconds_sum < 0) ts->silence_seconds_sum = 0;
            if (ts->silence_seconds_sum > 100) ts->silence_seconds_sum = 100;
            /* if peak is extremely low, treat as silent */
            if (ts->peak_linear <= 0.000001) {
                ts->silence_seconds_sum = 100.0;
                if (ts->longest_silence < trackDur) ts->longest_silence = trackDur;
                if (ts->spans_len == 0 && trackDur >= 1.0) { spans_push(ts, ts->track_start, endSec); }
            }
        }
    }

    /* emit video spans */
    if (video_index >= 0 && tracks[video_index].analyzed && vs.analyzed) {
        int si;
        for (si=0; si<vs.blacks_len; si++) {
            SB b; memset(&b,0,sizeof(b));
            sb_app(&b,"{\"type\":\"span\",\"scope\":\"video\",\"kind\":\"black\",\"start\":"); sb_dbl(&b, vs.blacks[si].start);
            sb_app(&b,",\"end\":"); sb_dbl(&b, vs.blacks[si].end); sb_app(&b,"}");
            emit_str(emit,user,b.data); free(b.data);
        }
        for (si=0; si<vs.freezes_len; si++) {
            SB b; memset(&b,0,sizeof(b));
            sb_app(&b,"{\"type\":\"span\",\"scope\":\"video\",\"kind\":\"freeze\",\"start\":"); sb_dbl(&b, vs.freezes[si].start);
            sb_app(&b,",\"end\":"); sb_dbl(&b, vs.freezes[si].end); sb_app(&b,"}");
            emit_str(emit,user,b.data); free(b.data);
        }
    }

    /* emit video result */
    {
        SB b; memset(&b,0,sizeof(b));
        int v_analyzed = (video_index >= 0 && tracks[video_index].analyzed && vs.analyzed) ? 1 : 0;
        const char* v_reason = (video_index >= 0) ? tracks[video_index].reason : "not_supported";
        double vdur = (video_index >= 0 && tracks[video_index].track_duration > 0) ? tracks[video_index].track_duration : duration;
        double fpsDur = vdur;
        /* AverageFps uses the video's own first and last packet time plus one frame (not file length). */
        if (vs.have_first_pkt_pts && vs.have_last_pkt_pts && video_packets > 0) {
            double span = vs.last_pkt_pts - vs.first_pkt_pts;
            double frameDur = 0.0;
            if (video_packets > 1 && span > 0) frameDur = span / (double)(video_packets - 1);
            else if (vs.frame_dur_est > 0) frameDur = vs.frame_dur_est;
            else frameDur = 1.0 / 30.0;
            fpsDur = span + frameDur;
            if (fpsDur <= 0) fpsDur = vdur;
        }
        double black_pct = 0.0, frozen_pct = 0.0;
        if (v_analyzed && vdur > 0) { black_pct = (vs.black_sum / vdur) * 100.0; frozen_pct = (vs.freeze_sum / vdur) * 100.0; }
        if (black_pct < 0) black_pct = 0; if (black_pct > 100) black_pct = 100;
        if (frozen_pct < 0) frozen_pct = 0; if (frozen_pct > 100) frozen_pct = 100;
        sb_app(&b,"{\"type\":\"video_result\",\"analyzed\":"); sb_app(&b, v_analyzed?"true":"false");
        if (!v_analyzed && v_reason) { sb_app(&b,",\"reason\":"); sb_json(&b, v_reason); }
        if (video_index >= 0 && tracks[video_index].decoder_name) { sb_app(&b,",\"decoder\":"); sb_json(&b, tracks[video_index].decoder_name); }
        sb_app(&b,",\"packets\":"); sb_long(&b, video_packets);
        sb_app(&b,",\"averageFps\":"); sb_dbl(&b, fpsDur > 0 ? ((double)video_packets / fpsDur) : 0.0);
        sb_app(&b,",\"blackPercent\":"); sb_dbl(&b, black_pct);
        sb_app(&b,",\"longestBlack\":"); sb_dbl(&b, v_analyzed ? vs.longest_black : 0.0);
        sb_app(&b,",\"frozenPercent\":"); sb_dbl(&b, frozen_pct);
        sb_app(&b,",\"longestFrozen\":"); sb_dbl(&b, v_analyzed ? vs.longest_freeze : 0.0);
        sb_app(&b,"}");
        emit_str(emit,user,b.data); free(b.data);
    }

    /* emit audio spans then results */
    for(i=0;i<(unsigned)nb_tracks;i++){
        TrackState* ts=&tracks[i]; int si;
        if(!ts->is_audio) continue;
        if(!ts->analyzed) continue;
        for(si=0; si<ts->spans_len; si++) emit_audio_span(emit,user, ts->audio_index, ts->spans[si].start, ts->spans[si].end);
    }
    for(i=0;i<(unsigned)nb_tracks;i++){
        TrackState* ts=&tracks[i]; SB b; int c;
        double lufs;
        if(!ts->is_audio) continue;
        memset(&b,0,sizeof(b));
        sb_app(&b,"{\"type\":\"audio_result\",\"track\":"); sb_long(&b, ts->audio_index);
        sb_app(&b,",\"analyzed\":"); sb_app(&b, ts->analyzed?"true":"false");
        if(ts->decoder_name){ sb_app(&b,",\"decoder\":"); sb_json(&b, ts->decoder_name); }
        if(!ts->analyzed && ts->reason){ sb_app(&b,",\"reason\":"); sb_json(&b, ts->reason); }
        sb_app(&b,",\"silencePercent\":"); sb_dbl(&b, ts->analyzed ? ts->silence_seconds_sum : 0.0);
        sb_app(&b,",\"longestSilence\":"); sb_dbl(&b, ts->analyzed ? ts->longest_silence : 0.0);
        sb_app(&b,",\"peakDb\":"); sb_dbl(&b, ts->analyzed ? linear_to_db(ts->peak_linear) : -INFINITY);
        /* Use filter-derived integrated loudness (ebur128) when available. */
        if (ts->analyzed && isfinite(ts->last_lufs) && ts->last_lufs > -900000.0) lufs = ts->last_lufs;
        else lufs = -999999.0;
        sb_app(&b,",\"lufs\":"); sb_dbl(&b, lufs);
        sb_app(&b,",\"clippedSamples\":"); sb_long(&b, ts->analyzed ? ts->clipped_samples : 0);
        sb_app(&b,",\"channels\":"); sb_long(&b, ts->channel_count > 0 ? ts->channel_count : ts->channels);
        sb_app(&b,",\"channelPeakDb\":[");
        if(ts->analyzed && ts->channel_count>0){
            for(c=0;c<ts->channel_count;c++){ if(c) sb_app(&b,","); sb_dbl(&b, linear_to_db(ts->channel_peak[c])); }
        }
        sb_app(&b,"]}");
        emit_str(emit,user,b.data); free(b.data);
    }

    /* final */
    {
        SB b; memset(&b,0,sizeof(b));
        sb_app(&b,"{\"type\":\"result\",\"decodeErrors\":"); sb_long(&b, decode_errors);
        sb_app(&b,",\"videoPackets\":"); sb_long(&b, video_packets);
        sb_app(&b,"}");
        emit_str(emit,user,b.data); free(b.data);
    }
    emit_progress(emit,user,1.0);

cleanup:
    if(tracks){
        for(i=0;i<(unsigned)nb_tracks;i++) track_free(&tracks[i]);
        free(tracks);
    }
    if (vs.dec) mfvdec_close(vs.dec);
    video_filter_free(&vs);
    if (vs.blacks) free(vs.blacks);
    if (vs.freezes) free(vs.freezes);
    if (vs.pkt_pts_q) free(vs.pkt_pts_q);
    if (vs.kf_pts) free(vs.kf_pts);
    if(fmt) avformat_close_input(&fmt);
    return 0;
}
