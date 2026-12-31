#include "mfvideo.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <propvarutil.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

#ifndef MFT_ENUM_FLAG_SYNCMFT
#define MFT_ENUM_FLAG_SYNCMFT 0x00000001
#endif
#ifndef MFT_ENUM_FLAG_LOCALMFT
#define MFT_ENUM_FLAG_LOCALMFT 0x00000004
#endif
#ifndef MFT_ENUM_FLAG_SORTANDFILTER
#define MFT_ENUM_FLAG_SORTANDFILTER 0x00000040
#endif

static const GUID RV_MFVideoFormat_H264 = {0x34363248,0x0000,0x0010,{0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71}};
static const GUID RV_MFVideoFormat_HEVC = {0x43564548,0x0000,0x0010,{0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71}};
static const GUID RV_MFVideoFormat_AV1  = {0x31305641,0x0000,0x0010,{0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71}};
static const GUID RV_MFVideoFormat_VP9  = {0x30395056,0x0000,0x0010,{0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71}};
static const GUID RV_MFVideoFormat_NV12 = {0x3231564e,0x0000,0x0010,{0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71}};
static const GUID RV_MFVideoFormat_IYUV = {0x56555949,0x0000,0x0010,{0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71}};
static const GUID RV_MF_MT_MINIMUM_DISPLAY_APERTURE = {0x66758743,0x7E5F,0x400D,{0x98,0x0A,0xAA,0x85,0x96,0xC8,0x56,0x96}};

typedef struct { unsigned short fract; short value; } RV_MFOffset16;
typedef struct { RV_MFOffset16 x; RV_MFOffset16 y; } RV_MFVideoAreaOffset;
typedef struct { long cx; long cy; } RV_SIZE32;
typedef struct { RV_MFVideoAreaOffset Offset; RV_SIZE32 Area; } RV_MFVideoArea;

typedef struct MfVideoPending {
    uint8_t* data;
    int size;
    MfVideoFrameInfo info;
    int64_t pts100;
    struct MfVideoPending* next;
} MfVideoPending;

struct MfVideoDecoder {
    IMFTransform* mft;
    DWORD in_id;
    DWORD out_id;
    int has_stream_ids;
    int output_set;
    int streaming_started;
    int drain_sent;
    DWORD out_stream_info_flags;
    DWORD out_cb_size;
    DWORD out_cb_alignment;
    MfVideoFrameInfo out_info;
    int max_width;   /* codecpar width cap */
    int max_height;  /* codecpar height cap */
    MfVideoPending* pending_head;
    MfVideoPending* pending_tail;
};

static void set_reason(const char** reason_out, const char* reason) { if (reason_out) *reason_out = reason; }
static int set_u32(IMFAttributes* a, const GUID* key, UINT32 v) { return SUCCEEDED(a->lpVtbl->SetUINT32(a, key, v)); }
static int set_guid_attr(IMFAttributes* a, const GUID* key, const GUID* v) { return SUCCEEDED(a->lpVtbl->SetGUID(a, key, v)); }

static int mfvideo_startup(void) {
    HRESULT hr;
    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)hr;
    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    (void)hr;
    return 1;
}

static IMFTransform* activate_first(IMFActivate** acts, UINT32 count) {
    UINT32 i;
    for (i = 0; i < count; i++) {
        IMFTransform* mft = NULL;
        HRESULT hr;
        if (!acts[i]) continue;
        hr = acts[i]->lpVtbl->ActivateObject(acts[i], &IID_IMFTransform, (void**)&mft);
        if (SUCCEEDED(hr) && mft) return mft;
        if (mft) mft->lpVtbl->Release(mft);
    }
    return NULL;
}

static HRESULT rv_get_attr_size(IMFAttributes* a, const GUID* key, UINT32* w, UINT32* h) {
    UINT64 v = 0; HRESULT hr = a->lpVtbl->GetUINT64(a, key, &v);
    if (FAILED(hr)) return hr;
    *w = (UINT32)(v >> 32);
    *h = (UINT32)(v & 0xFFFFFFFFu);
    return S_OK;
}
static HRESULT rv_set_attr_size(IMFAttributes* a, const GUID* key, UINT32 w, UINT32 h) {
    UINT64 v = ((UINT64)w << 32) | (UINT64)h;
    return a->lpVtbl->SetUINT64(a, key, v);
}
static HRESULT rv_set_attr_ratio(IMFAttributes* a, const GUID* key, UINT32 num, UINT32 den) {
    UINT64 v = ((UINT64)num << 32) | (UINT64)den;
    return a->lpVtbl->SetUINT64(a, key, v);
}

static int rv_read_aperture(IMFAttributes* a, const GUID* key, int* out_x, int* out_y, int* out_w, int* out_h) {
    RV_MFVideoArea area;
    UINT32 cb = 0;
    HRESULT hr;
    if (!a || !key || !out_x || !out_y || !out_w || !out_h) return 0;
    hr = a->lpVtbl->GetBlob(a, key, (UINT8*)&area, sizeof(area), &cb);
    if (FAILED(hr) || cb < sizeof(area)) return 0;
    if (area.Area.cx <= 0 || area.Area.cy <= 0) return 0;
    /* MFOffset: fract/value 16.16 fixed point; normal integer offsets have fract==0. */
    *out_x = (int)area.Offset.x.value;
    *out_y = (int)area.Offset.y.value;
    *out_w = (int)area.Area.cx;
    *out_h = (int)area.Area.cy;
    if (*out_x < 0 || *out_y < 0) return 0;
    return 1;
}

static void apply_video_out_info(MfVideoDecoder* dec, IMFMediaType* t) {
    GUID st; UINT32 w=0,h=0; INT32 stride=0;
    int coded_w=0, coded_h=0;
    int vis_x=0, vis_y=0, vis_w=0, vis_h=0;
    int have_ap = 0;
    if (!dec || !t) return;
    memset(&dec->out_info, 0, sizeof(dec->out_info));
    dec->out_info.is_nv12 = 1;
    if (SUCCEEDED(t->lpVtbl->GetGUID(t, &MF_MT_SUBTYPE, &st))) {
        dec->out_info.is_nv12 = IsEqualGUID(&st, &RV_MFVideoFormat_NV12) ? 1 : 0;
    }
    if (SUCCEEDED(rv_get_attr_size((IMFAttributes*)t, &MF_MT_FRAME_SIZE, &w, &h))) { coded_w=(int)w; coded_h=(int)h; }
    if (coded_w < 0) coded_w = 0;
    if (coded_h < 0) coded_h = 0;

    have_ap = rv_read_aperture((IMFAttributes*)t, &RV_MF_MT_MINIMUM_DISPLAY_APERTURE, &vis_x, &vis_y, &vis_w, &vis_h);
    if (!have_ap) { vis_x = 0; vis_y = 0; vis_w = coded_w; vis_h = coded_h; }

    /* Never exceed codecpar dimensions (cap padded width like 854->864). */
    if (dec->max_width > 0 && vis_w > dec->max_width) vis_w = dec->max_width;
    if (dec->max_height > 0 && vis_h > dec->max_height) vis_h = dec->max_height;
    /* Clamp to coded frame. */
    if (coded_w > 0 && vis_x + vis_w > coded_w) {
        if (vis_x >= coded_w) { vis_x = 0; vis_w = coded_w; }
        else vis_w = coded_w - vis_x;
    }
    if (coded_h > 0 && vis_y + vis_h > coded_h) {
        if (vis_y >= coded_h) { vis_y = 0; vis_h = coded_h; }
        else vis_h = coded_h - vis_y;
    }
    if (vis_w <= 0) vis_w = coded_w;
    if (vis_h <= 0) vis_h = coded_h;

    if (SUCCEEDED(t->lpVtbl->GetUINT32(t, &MF_MT_DEFAULT_STRIDE, (UINT32*)&stride))) {
        dec->out_info.stride_y = (int)stride;
    } else {
        dec->out_info.stride_y = coded_w;
    }
    if (dec->out_info.stride_y < 0) dec->out_info.stride_y = -dec->out_info.stride_y;
    if (dec->out_info.stride_y < coded_w) dec->out_info.stride_y = coded_w;
    dec->out_info.stride_uv = dec->out_info.stride_y;

    dec->out_info.width = vis_w;
    dec->out_info.height = vis_h;
    dec->out_info.crop_x = vis_x;
    dec->out_info.crop_y = vis_y;
    dec->out_info.coded_width = coded_w;
    dec->out_info.coded_height = coded_h;
}

static int configure_output_type(IMFTransform* mft, DWORD out_id, MfVideoDecoder* dec) {
    HRESULT hr; DWORD i; IMFMediaType* chosen=NULL;
    for (i=0;i<64;i++) {
        IMFMediaType* t=NULL; GUID subtype;
        hr = mft->lpVtbl->GetOutputAvailableType(mft, out_id, i, &t);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr) || !t) continue;
        if (FAILED(t->lpVtbl->GetGUID(t, &MF_MT_SUBTYPE, &subtype))) { t->lpVtbl->Release(t); continue; }
        if (IsEqualGUID(&subtype, &RV_MFVideoFormat_NV12)) { chosen=t; break; }
        if (IsEqualGUID(&subtype, &RV_MFVideoFormat_IYUV) && !chosen) { chosen=t; continue; }
        t->lpVtbl->Release(t);
    }
    if (!chosen) {
        IMFMediaType* t=NULL;
        hr = MFCreateMediaType(&t);
        if (FAILED(hr) || !t) return 0;
        set_guid_attr((IMFAttributes*)t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        set_guid_attr((IMFAttributes*)t, &MF_MT_SUBTYPE, &RV_MFVideoFormat_NV12);
        hr = mft->lpVtbl->SetOutputType(mft, out_id, t, 0);
        if (FAILED(hr)) { t->lpVtbl->SetGUID(t, &MF_MT_SUBTYPE, &RV_MFVideoFormat_IYUV); hr = mft->lpVtbl->SetOutputType(mft, out_id, t, 0); }
        if (FAILED(hr)) { t->lpVtbl->Release(t); return 0; }
        chosen=t;
    } else {
        hr = mft->lpVtbl->SetOutputType(mft, out_id, chosen, 0);
        if (FAILED(hr)) { chosen->lpVtbl->Release(chosen); return 0; }
    }
    apply_video_out_info(dec, chosen);
    chosen->lpVtbl->Release(chosen);
    return 1;
}

MfVideoDecoder* mfvdec_open(const char* codec, int width, int height,
                            const uint8_t* extradata, int extradata_size,
                            const char** reason_out) {
    IMFActivate** acts=NULL; UINT32 act_count=0; HRESULT hr; IMFTransform* mft=NULL; IMFMediaType* in_type=NULL;
    MfVideoDecoder* dec=NULL; MFT_REGISTER_TYPE_INFO in_info; GUID subtype_in; DWORD in_id=0,out_id=0; DWORD in_ids[1]={0}, out_ids[1]={0};
    if (reason_out) *reason_out=NULL;
    mfvideo_startup();
    if (!codec) { set_reason(reason_out,"unsupported_format"); return NULL; }
    if (strcmp(codec,"h264")==0) subtype_in = RV_MFVideoFormat_H264;
    else if (strcmp(codec,"hevc")==0 || strcmp(codec,"h265")==0) subtype_in = RV_MFVideoFormat_HEVC;
    else if (strcmp(codec,"av1")==0) subtype_in = RV_MFVideoFormat_AV1;
    else if (strcmp(codec,"vp9")==0) subtype_in = RV_MFVideoFormat_VP9;
    else { set_reason(reason_out,"unsupported_format"); return NULL; }

    in_info.guidMajorType = MFMediaType_Video;
    in_info.guidSubtype = subtype_in;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                   &in_info, NULL, &acts, &act_count);
    if (FAILED(hr) || !acts || act_count==0) { if (acts) CoTaskMemFree(acts); set_reason(reason_out,"no_windows_codec"); return NULL; }
    mft = activate_first(acts, act_count);
    { UINT32 i; for(i=0;i<act_count;i++){ if(acts[i]){acts[i]->lpVtbl->Release(acts[i]); acts[i]=NULL;} } CoTaskMemFree(acts); }
    if (!mft) { set_reason(reason_out,"no_windows_codec"); return NULL; }

    hr = mft->lpVtbl->GetStreamIDs(mft, 1, in_ids, 1, out_ids);
    if (hr == E_NOTIMPL) { in_id=0; out_id=0; } else if (SUCCEEDED(hr)) { in_id=in_ids[0]; out_id=out_ids[0]; }

    /* No MF_LOW_LATENCY and no process affinity forcing: they hid a padding bug and
       make long recordings slow. Correctness comes from reading only the visible picture. */

    hr = MFCreateMediaType(&in_type);
    if (FAILED(hr) || !in_type) { mft->lpVtbl->Release(mft); set_reason(reason_out,"no_windows_codec"); return NULL; }
    set_guid_attr((IMFAttributes*)in_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    set_guid_attr((IMFAttributes*)in_type, &MF_MT_SUBTYPE, &subtype_in);
    if (width > 0 && height > 0) rv_set_attr_size((IMFAttributes*)in_type, &MF_MT_FRAME_SIZE, (UINT32)width, (UINT32)height);
    rv_set_attr_ratio((IMFAttributes*)in_type, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    set_u32((IMFAttributes*)in_type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (extradata && extradata_size > 0) {
        in_type->lpVtbl->SetBlob(in_type, &MF_MT_USER_DATA, extradata, (UINT32)extradata_size);
    }
    hr = mft->lpVtbl->SetInputType(mft, in_id, in_type, 0);
    if (FAILED(hr)) { in_type->lpVtbl->Release(in_type); mft->lpVtbl->Release(mft); set_reason(reason_out,"no_windows_codec"); return NULL; }
    in_type->lpVtbl->Release(in_type); in_type=NULL;

    dec = (MfVideoDecoder*)calloc(1, sizeof(MfVideoDecoder));
    if (!dec) { mft->lpVtbl->Release(mft); set_reason(reason_out,"oom"); return NULL; }
    dec->mft=mft; dec->in_id=in_id; dec->out_id=out_id;
    dec->max_width = width;
    dec->max_height = height;

    if (!configure_output_type(mft, out_id, dec)) { mft->lpVtbl->Release(mft); free(dec); set_reason(reason_out,"no_windows_codec"); return NULL; }
    dec->output_set = 1;
    { MFT_OUTPUT_STREAM_INFO si; memset(&si,0,sizeof(si)); hr=mft->lpVtbl->GetOutputStreamInfo(mft,out_id,&si); if(SUCCEEDED(hr)){ dec->out_stream_info_flags=si.dwFlags; dec->out_cb_size=si.cbSize; dec->out_cb_alignment=si.cbAlignment; } }

    hr = mft->lpVtbl->ProcessMessage(mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0); (void)hr;
    hr = mft->lpVtbl->ProcessMessage(mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0); (void)hr;
    dec->streaming_started = 1;
    return dec;
}

static void mfvdec_pending_clear(MfVideoDecoder* dec) {
    MfVideoPending* p;
    if (!dec) return;
    p = dec->pending_head;
    while (p) {
        MfVideoPending* n = p->next;
        if (p->data) free(p->data);
        free(p);
        p = n;
    }
    dec->pending_head = NULL;
    dec->pending_tail = NULL;
}

static int mfvdec_pending_push(MfVideoDecoder* dec, uint8_t* data, int size, const MfVideoFrameInfo* info, int64_t pts100) {
    MfVideoPending* p;
    if (!dec || !data || size <= 0) return 0;
    p = (MfVideoPending*)calloc(1, sizeof(MfVideoPending));
    if (!p) return 0;
    p->data = data;
    p->size = size;
    if (info) p->info = *info; else memset(&p->info, 0, sizeof(p->info));
    p->pts100 = pts100;
    p->next = NULL;
    if (dec->pending_tail) {
        dec->pending_tail->next = p;
        dec->pending_tail = p;
    } else {
        dec->pending_head = p;
        dec->pending_tail = p;
    }
    return 1;
}

static int mfvdec_pending_pop(MfVideoDecoder* dec, uint8_t** out_data, int* out_size, MfVideoFrameInfo* out_info, int64_t* out_pts100ns) {
    MfVideoPending* p;
    if (!dec || !dec->pending_head) return 0;
    p = dec->pending_head;
    dec->pending_head = p->next;
    if (!dec->pending_head) dec->pending_tail = NULL;
    if (out_data) *out_data = p->data; else if (p->data) free(p->data);
    if (out_size) *out_size = p->size;
    if (out_info) *out_info = p->info;
    if (out_pts100ns) *out_pts100ns = p->pts100;
    free(p);
    return 1;
}

static int do_process_output(MfVideoDecoder* dec, uint8_t** out_data, int* out_size, MfVideoFrameInfo* out_info, int64_t* out_pts100ns) {
    HRESULT hr; MFT_OUTPUT_DATA_BUFFER outbuf; MFT_OUTPUT_STREAM_INFO si; IMFSample* sample=NULL; IMFMediaBuffer* buffer=NULL; DWORD status=0; BYTE* ptr=NULL; DWORD maxLen=0, curLen=0;
    if (!dec || !dec->mft) return -1;
    memset(&outbuf,0,sizeof(outbuf)); outbuf.dwStreamID = dec->out_id;
    memset(&si,0,sizeof(si)); hr = dec->mft->lpVtbl->GetOutputStreamInfo(dec->mft, dec->out_id, &si);
    if (SUCCEEDED(hr)) { dec->out_stream_info_flags=si.dwFlags; dec->out_cb_size=si.cbSize; dec->out_cb_alignment=si.cbAlignment; }
    if (!(dec->out_stream_info_flags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
        DWORD cb = dec->out_cb_size; if (cb == 0) cb = (DWORD)(dec->out_info.width * dec->out_info.height * 3 / 2);
        if (cb == 0) cb = 1024 * 1024;
        hr = MFCreateSample(&sample); if (FAILED(hr) || !sample) return -1;
        hr = MFCreateMemoryBuffer(cb, &buffer); if (FAILED(hr) || !buffer) { sample->lpVtbl->Release(sample); return -1; }
        hr = sample->lpVtbl->AddBuffer(sample, buffer); buffer->lpVtbl->Release(buffer); buffer=NULL; if (FAILED(hr)) { sample->lpVtbl->Release(sample); return -1; }
        outbuf.pSample = sample;
    }
    hr = dec->mft->lpVtbl->ProcessOutput(dec->mft, 0, 1, &outbuf, &status);
    if (outbuf.pEvents) { outbuf.pEvents->lpVtbl->Release(outbuf.pEvents); outbuf.pEvents=NULL; }
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { if (outbuf.pSample) outbuf.pSample->lpVtbl->Release(outbuf.pSample); return 0; }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (outbuf.pSample) outbuf.pSample->lpVtbl->Release(outbuf.pSample);
        { IMFMediaType* t=NULL; DWORD i; for (i=0;i<64;i++){ GUID subtype; HRESULT hr2 = dec->mft->lpVtbl->GetOutputAvailableType(dec->mft, dec->out_id, i, &t); if (hr2==MF_E_NO_MORE_TYPES) break; if (FAILED(hr2)||!t) continue; if (FAILED(t->lpVtbl->GetGUID(t,&MF_MT_SUBTYPE,&subtype))){t->lpVtbl->Release(t);t=NULL;continue;} if (IsEqualGUID(&subtype,&RV_MFVideoFormat_NV12)||IsEqualGUID(&subtype,&RV_MFVideoFormat_IYUV)){ hr2=dec->mft->lpVtbl->SetOutputType(dec->mft, dec->out_id, t, 0); if (SUCCEEDED(hr2)){ apply_video_out_info(dec,t); t->lpVtbl->Release(t); t=NULL; break; } } t->lpVtbl->Release(t); t=NULL; } if(t){t->lpVtbl->Release(t);} }
        return 2;
    }
    if (FAILED(hr)) { if (outbuf.pSample) outbuf.pSample->lpVtbl->Release(outbuf.pSample); if (hr == MF_E_NOTACCEPTING) return 0; fprintf(stderr,"[mfvideo] ProcessOutput failed hr=0x%08lX\n",(unsigned long)hr); return -1; }
    if (!outbuf.pSample) return 0;
    if (out_pts100ns) {
        LONGLONG st = 0; HRESULT hrts = outbuf.pSample->lpVtbl->GetSampleTime(outbuf.pSample, &st);
        if (SUCCEEDED(hrts)) *out_pts100ns = (int64_t)st; else *out_pts100ns = -1;
    }
    hr = outbuf.pSample->lpVtbl->ConvertToContiguousBuffer(outbuf.pSample, &buffer);
    if (FAILED(hr) || !buffer) { outbuf.pSample->lpVtbl->Release(outbuf.pSample); return -1; }
    hr = buffer->lpVtbl->Lock(buffer, &ptr, &maxLen, &curLen);
    if (FAILED(hr) || !ptr || curLen==0) { if (SUCCEEDED(hr)) buffer->lpVtbl->Unlock(buffer); buffer->lpVtbl->Release(buffer); outbuf.pSample->lpVtbl->Release(outbuf.pSample); return 0; }
    if (out_data && out_size) {
        MfVideoFrameInfo info = dec->out_info;
        int coded_w = info.coded_width > 0 ? info.coded_width : info.width;
        int coded_h = info.coded_height > 0 ? info.coded_height : info.height;
        int layout_h = coded_h;
        /* Infer stride from buffer size when not provided. Buffer may use coded (padded) height
           e.g. 1088 lines for a 1080 aperture; use the real stride and aperture. */
        if (layout_h > 0 && info.stride_y <= coded_w) {
            int h = layout_h;
            int aligned16 = ((h + 15) / 16) * 16;
            int aligned32 = ((h + 31) / 32) * 32;
            int candidates[4]; int ci; int best = 0;
            candidates[0] = h; candidates[1] = aligned16; candidates[2] = aligned32; candidates[3] = h;
            for (ci = 0; ci < 3; ci++) {
                int ph = candidates[ci];
                if (ph <= 0) continue;
                if ((curLen * 2) % (3 * ph) == 0) {
                    int s = (int)((curLen * 2) / (3 * ph));
                    if (s >= coded_w && s > best) best = s;
                }
            }
            if (best > 0) info.stride_y = best;
            else {
                /* fallback: try common stride alignments */
                int alignedW = ((coded_w + 15) / 16) * 16;
                if (alignedW >= coded_w && (size_t)alignedW * (size_t)h * 3 / 2 <= (size_t)curLen) info.stride_y = alignedW;
                else {
                    int inferred = (int)((curLen * 2) / (3 * h));
                    if (inferred >= coded_w) info.stride_y = inferred;
                }
            }
        }
        if (info.stride_y < coded_w) info.stride_y = coded_w;
        if (info.stride_y > 0 && curLen > 0) {
            int inferred_h = (int)(((size_t)curLen * 2) / (3 * (size_t)info.stride_y));
            if (inferred_h > layout_h) layout_h = inferred_h;
        }
        if (layout_h > 0 && (size_t)info.stride_y * (size_t)layout_h * 3 / 2 > (size_t)curLen) {
            /* fall back to coded width/height */
            info.stride_y = coded_w > 0 ? coded_w : info.width;
            layout_h = coded_h;
        }
        info.stride_uv = info.stride_y;
        if (layout_h > 0) info.coded_height = layout_h;
        if (coded_w > 0) info.coded_width = coded_w;

        /* Clamp visible rect to coded/layout bounds and codecpar max. */
        if (info.crop_x < 0) info.crop_x = 0;
        if (info.crop_y < 0) info.crop_y = 0;
        if (info.coded_width > 0 && info.crop_x + info.width > info.coded_width) {
            if (info.crop_x >= info.coded_width) { info.crop_x = 0; info.width = info.coded_width; }
            else info.width = info.coded_width - info.crop_x;
        }
        if (info.coded_height > 0 && info.crop_y + info.height > info.coded_height) {
            if (info.crop_y >= info.coded_height) { info.crop_y = 0; info.height = info.coded_height; }
            else info.height = info.coded_height - info.crop_y;
        }
        if (dec->max_width > 0 && info.width > dec->max_width) info.width = dec->max_width;
        if (dec->max_height > 0 && info.height > dec->max_height) info.height = dec->max_height;
        if (info.width < 0) info.width = 0;
        if (info.height < 0) info.height = 0;

        {
            uint8_t* copy = (uint8_t*)calloc(1, (size_t)curLen);
            if (!copy) { buffer->lpVtbl->Unlock(buffer); buffer->lpVtbl->Release(buffer); outbuf.pSample->lpVtbl->Release(outbuf.pSample); return -1; }
            memcpy(copy, ptr, curLen);
            *out_data = copy; *out_size = (int)curLen; if (out_info) *out_info = info;
        }
    }
    buffer->lpVtbl->Unlock(buffer); buffer->lpVtbl->Release(buffer); outbuf.pSample->lpVtbl->Release(outbuf.pSample);
    return 1;
}

int mfvdec_send(MfVideoDecoder* dec, const uint8_t* data, int size, int64_t pts_100ns, int keyframe) {
    HRESULT hr; IMFSample* sample=NULL; IMFMediaBuffer* buffer=NULL; BYTE* ptr=NULL; int attempts=0;
    if (!dec || !dec->mft || !data || size <= 0) return 0;
    if (!dec->output_set) return 0;
    hr = MFCreateSample(&sample); if (FAILED(hr) || !sample) return 0;
    hr = MFCreateMemoryBuffer((DWORD)size, &buffer); if (FAILED(hr) || !buffer) { sample->lpVtbl->Release(sample); return 0; }
    hr = buffer->lpVtbl->Lock(buffer, &ptr, NULL, NULL); if (FAILED(hr) || !ptr) { buffer->lpVtbl->Release(buffer); sample->lpVtbl->Release(sample); return 0; }
    memcpy(ptr, data, (size_t)size);
    buffer->lpVtbl->Unlock(buffer);
    buffer->lpVtbl->SetCurrentLength(buffer, (DWORD)size);
    hr = sample->lpVtbl->AddBuffer(sample, buffer); buffer->lpVtbl->Release(buffer); buffer=NULL; if (FAILED(hr)) { sample->lpVtbl->Release(sample); return 0; }
    if (pts_100ns >= 0) sample->lpVtbl->SetSampleTime(sample, (LONGLONG)pts_100ns);
    if (keyframe) sample->lpVtbl->SetUINT32(sample, &MFSampleExtension_CleanPoint, 1);

    for (attempts=0; attempts<32; attempts++) {
        hr = dec->mft->lpVtbl->ProcessInput(dec->mft, dec->in_id, sample, 0);
        if (SUCCEEDED(hr)) { sample->lpVtbl->Release(sample); return 1; }
        if (hr == MF_E_NOTACCEPTING) {
            uint8_t* out=NULL; int out_size=0; MfVideoFrameInfo info; int64_t out_pts100=-1;
            int rr = do_process_output(dec, &out, &out_size, &info, &out_pts100);
            if (rr == 1) {
                if (out && out_size > 0) {
                    if (!mfvdec_pending_push(dec, out, out_size, &info, out_pts100)) {
                        free(out);
                        fprintf(stderr,"[mfvideo] pending frame stash failed\n");
                        sample->lpVtbl->Release(sample);
                        return 0;
                    }
                    /* Keep the frame (in order) and retry ProcessInput. */
                } else if (out) {
                    free(out);
                }
                continue;
            }
            if (out) { free(out); out=NULL; }
            if (rr == 2) continue;
            if (rr == 0) { Sleep(1); continue; }
            fprintf(stderr,"[mfvideo] ProcessInput NOTACCEPTING drain failed rr=%d\n", rr);
            sample->lpVtbl->Release(sample); return 0;
        }
        fprintf(stderr,"[mfvideo] ProcessInput failed hr=0x%08lX\n",(unsigned long)hr);
        sample->lpVtbl->Release(sample); return 0;
    }
    sample->lpVtbl->Release(sample);
    return 0;
}

int mfvdec_receive(MfVideoDecoder* dec, uint8_t** out_data, int* out_size, MfVideoFrameInfo* out_info, int64_t* out_pts100ns) {
    if (out_data) *out_data=NULL;
    if (out_size) *out_size=0;
    if (out_pts100ns) *out_pts100ns = -1;
    if (!dec) return 0;
    if (out_info) *out_info = dec->out_info;
    if (dec->pending_head) {
        return mfvdec_pending_pop(dec, out_data, out_size, out_info, out_pts100ns);
    }
    return do_process_output(dec, out_data, out_size, out_info, out_pts100ns);
}

int mfvdec_drain(MfVideoDecoder* dec) {
    HRESULT hr; if (!dec || !dec->mft) return 0;
    hr = dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0); (void)hr;
    hr = dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_DRAIN, 0); (void)hr;
    dec->drain_sent = 1; return 1;
}

int mfvdec_drain_keyframe(MfVideoDecoder* dec) {
    HRESULT hr; if (!dec || !dec->mft) return 0;
    /* Per-keyframe drain: do not send END_OF_STREAM; we'll FLUSH after receiving. */
    hr = dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_DRAIN, 0); (void)hr;
    return 1;
}

int mfvdec_flush(MfVideoDecoder* dec) {
    HRESULT hr; if (!dec || !dec->mft) return 0;
    hr = dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_FLUSH, 0); (void)hr;
    dec->drain_sent = 0;
    mfvdec_pending_clear(dec);
    return 1;
}

void mfvdec_free_output(uint8_t* data) { if (data) free(data); }

void mfvdec_close(MfVideoDecoder* dec) {
    if (!dec) return;
    if (dec->mft) {
        if (dec->streaming_started && !dec->drain_sent) {
            dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_DRAIN, 0);
        }
        dec->mft->lpVtbl->Release(dec->mft); dec->mft=NULL;
    }
    mfvdec_pending_clear(dec);
    free(dec);
}

static uint8_t* append_bytes(uint8_t* buf, int* len, int* cap, const uint8_t* data, int n) {
    uint8_t* nb; int need;
    if (n <= 0) return buf;
    need = *len + n;
    if (need > *cap) {
        int nc = (*cap > 0) ? (*cap * 2) : 1024;
        while (nc < need) nc *= 2;
        nb = (uint8_t*)realloc(buf, (size_t)nc);
        if (!nb) return buf;
        buf = nb; *cap = nc;
    }
    memcpy(buf + *len, data, (size_t)n);
    *len += n;
    return buf;
}
static uint8_t* append_start_code(uint8_t* buf, int* len, int* cap) {
    static const uint8_t sc[4] = {0,0,0,1};
    return append_bytes(buf, len, cap, sc, 4);
}

static int avcc_nal_len_size(const uint8_t* extradata, int extradata_size) {
    if (!extradata || extradata_size < 7) return 4;
    return (extradata[4] & 3) + 1;
}

static uint8_t* avcc_params_to_annexb(const uint8_t* extradata, int extradata_size, int* out_size) {
    int len=0, cap=0, i, nal_size_len, num_sps, off;
    uint8_t* out=NULL;
    if (!extradata || extradata_size < 7) { *out_size=0; return NULL; }
    nal_size_len = (extradata[4] & 3) + 1;
    (void)nal_size_len;
    num_sps = extradata[5] & 0x1f;
    off = 6;
    for (i=0; i<num_sps; i++) {
        int sps_len;
        if (off + 2 > extradata_size) break;
        sps_len = (extradata[off] << 8) | extradata[off+1]; off += 2;
        if (off + sps_len > extradata_size) break;
        out = append_start_code(out,&len,&cap);
        out = append_bytes(out,&len,&cap, extradata+off, sps_len);
        off += sps_len;
    }
    if (off + 1 <= extradata_size) {
        int num_pps = extradata[off++]; int p;
        for (p=0; p<num_pps; p++) {
            int pps_len;
            if (off + 2 > extradata_size) break;
            pps_len = (extradata[off] << 8) | extradata[off+1]; off += 2;
            if (off + pps_len > extradata_size) break;
            out = append_start_code(out,&len,&cap);
            out = append_bytes(out,&len,&cap, extradata+off, pps_len);
            off += pps_len;
        }
    }
    *out_size = len;
    return out;
}

uint8_t* h264_avcc_to_annexb(const uint8_t* data, int size, const uint8_t* extradata, int extradata_size,
                             int* out_size, int* out_is_key) {
    int nal_size_len = avcc_nal_len_size(extradata, extradata_size);
    int off = 0, len=0, cap=0;
    uint8_t* out=NULL;
    int has_idr = 0;
    if (out_is_key) *out_is_key = 0;
    if (!data || size <= 0) { *out_size=0; return NULL; }
    if (size >= 4 && ((data[0]==0 && data[1]==0 && data[2]==0 && data[3]==1) || (data[0]==0 && data[1]==0 && data[2]==1))) {
        out = (uint8_t*)malloc((size_t)size);
        if (out) { memcpy(out,data,(size_t)size); *out_size=size; }
        else *out_size=0;
        return out;
    }
    while (off + nal_size_len <= size) {
        int nal_len = 0; int k;
        for (k=0;k<nal_size_len;k++) nal_len = (nal_len<<8) | data[off+k];
        off += nal_size_len;
        if (nal_len <= 0 || off + nal_len > size) break;
        { uint8_t nal_type = data[off] & 0x1f; if (nal_type == 5) has_idr = 1; }
        out = append_start_code(out,&len,&cap);
        out = append_bytes(out,&len,&cap, data+off, nal_len);
        off += nal_len;
    }
    if (has_idr) {
        int ps_len=0; uint8_t* ps = avcc_params_to_annexb(extradata, extradata_size, &ps_len);
        if (ps && ps_len > 0) {
            uint8_t* merged = (uint8_t*)malloc((size_t)ps_len + (size_t)len);
            if (merged) {
                memcpy(merged, ps, (size_t)ps_len);
                if (out && len>0) memcpy(merged+ps_len, out, (size_t)len);
                free(out); out = merged; len = ps_len + len;
            }
        }
        if (ps) free(ps);
        if (out_is_key) *out_is_key = 1;
    }
    *out_size = len;
    return out;
}

static int hevc_nal_len_size(const uint8_t* extradata, int extradata_size) {
    if (!extradata || extradata_size < 22) return 4;
    return (extradata[21] & 3) + 1;
}
static uint8_t* hvcc_params_to_annexb(const uint8_t* extradata, int extradata_size, int* out_size) {
    int len=0,cap=0, off=23; uint8_t* out=NULL;
    if (!extradata || extradata_size < 23) { *out_size=0; return NULL; }
    {
        int num_arrays = extradata[22];
        int a;
        for (a=0;a<num_arrays;a++) {
            int num_nalus, n;
            if (off + 3 > extradata_size) break;
            off++; /* array_completeness + nal_unit_type */
            num_nalus = (extradata[off]<<8) | extradata[off+1]; off += 2;
            for (n=0;n<num_nalus;n++) {
                int nal_len;
                if (off + 2 > extradata_size) { *out_size=len; return out; }
                nal_len = (extradata[off]<<8) | extradata[off+1]; off += 2;
                if (off + nal_len > extradata_size) { *out_size=len; return out; }
                out = append_start_code(out,&len,&cap);
                out = append_bytes(out,&len,&cap, extradata+off, nal_len);
                off += nal_len;
            }
        }
    }
    *out_size = len;
    return out;
}

uint8_t* hevc_hvcc_to_annexb(const uint8_t* data, int size, const uint8_t* extradata, int extradata_size,
                             int* out_size, int* out_is_key) {
    int nal_size_len = hevc_nal_len_size(extradata, extradata_size);
    int off=0, len=0, cap=0; uint8_t* out=NULL; int has_irap=0;
    if (out_is_key) *out_is_key=0;
    if (!data || size <= 0) { *out_size=0; return NULL; }
    if (size >= 4 && ((data[0]==0 && data[1]==0 && data[2]==0 && data[3]==1) || (data[0]==0 && data[1]==0 && data[2]==1))) {
        out = (uint8_t*)malloc((size_t)size); if (out) { memcpy(out,data,(size_t)size); *out_size=size; } else *out_size=0; return out;
    }
    while (off + nal_size_len <= size) {
        int nal_len = 0; int k;
        for (k=0;k<nal_size_len;k++) nal_len = (nal_len<<8) | data[off+k];
        off += nal_size_len;
        if (nal_len <= 0 || off + nal_len > size) break;
        { uint8_t nal_type = (data[off] >> 1) & 0x3f; if (nal_type >= 16 && nal_type <= 23) has_irap = 1; }
        out = append_start_code(out,&len,&cap);
        out = append_bytes(out,&len,&cap, data+off, nal_len);
        off += nal_len;
    }
    if (has_irap) {
        int ps_len=0; uint8_t* ps = hvcc_params_to_annexb(extradata, extradata_size, &ps_len);
        if (ps && ps_len > 0) {
            uint8_t* merged = (uint8_t*)malloc((size_t)ps_len + (size_t)len);
            if (merged) { memcpy(merged, ps, (size_t)ps_len); if (out && len>0) memcpy(merged+ps_len, out, (size_t)len); free(out); out=merged; len = ps_len + len; }
        }
        if (ps) free(ps);
        if (out_is_key) *out_is_key = 1;
    }
    *out_size = len;
    return out;
}
