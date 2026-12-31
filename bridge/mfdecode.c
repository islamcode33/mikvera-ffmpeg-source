#include "mfdecode.h"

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

#ifndef MF_MT_AAC_PAYLOAD_TYPE
#define MF_MT_AAC_PAYLOAD_TYPE (MF_MT_USER_DATA) /* fallback, not used */
#endif
/* MF_MT_AAC_PAYLOAD_TYPE is {BFBABE79-7434-4d1c-94F0-72A3B9E17188} */
static const GUID RV_GUID_MF_MT_AAC_PAYLOAD_TYPE = { 0xBFBABE79, 0x7434, 0x4d1c, { 0x94,0xF0,0x72,0xA3,0xB9,0xE1,0x71,0x88 } };
/* MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION */
static const GUID RV_GUID_MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION = { 0x7632F0E6, 0x9538, 0x4d61, { 0xAC,0xDA,0xEA,0xA5,0x5C,0xC3,0xCC,0xB7 } };

#ifndef MFT_ENUM_FLAG_SYNCMFT
#define MFT_ENUM_FLAG_SYNCMFT 0x00000001
#endif
#ifndef MFT_ENUM_FLAG_LOCALMFT
#define MFT_ENUM_FLAG_LOCALMFT 0x00000004
#endif
#ifndef MFT_ENUM_FLAG_SORTANDFILTER
#define MFT_ENUM_FLAG_SORTANDFILTER 0x00000040
#endif

struct MfAudioDecoder {
    IMFTransform* mft;
    DWORD in_id;
    DWORD out_id;
    int has_stream_ids;
    int input_set;
    int output_set;
    int streaming_started;
    int draining;
    int drain_sent;
    MfPcmInfo out_info;
    DWORD out_stream_info_flags;
    DWORD out_cb_size;
    DWORD out_cb_alignment;
    /* pending output (from NOTACCEPTING drain) */
    uint8_t* pending;
    int pending_size;
    MfPcmInfo pending_info;
};

static LONG g_mf_started = 0;
static LONG g_com_inited = 0;
static DWORD g_com_mode = 0; /* 0 = not done */

static void rv_dbg(const char* msg) {
    const char* v = getenv("RV_MF_DEBUG");
    if (v && v[0]) {
        fprintf(stderr, "[mfdecode] %s\n", msg);
        fflush(stderr);
    }
}

int mfdec_startup(void) {
    HRESULT hr;
    if (!g_com_inited) {
        hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            g_com_inited = 1;
            g_com_mode = COINIT_MULTITHREADED;
        } else if (hr == RPC_E_CHANGED_MODE) {
            /* Accept: COM already initialized in a different mode. */
            g_com_inited = 1;
            g_com_mode = 0;
        } else {
            return 0;
        }
    }
    if (!g_mf_started) {
        hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) return 0;
        g_mf_started = 1;
    }
    return 1;
}

void mfdec_shutdown(void) {
    if (g_mf_started) {
        MFShutdown();
        g_mf_started = 0;
    }
    if (g_com_inited) {
        CoUninitialize();
        g_com_inited = 0;
        g_com_mode = 0;
    }
}

static void set_reason(const char** reason_out, const char* reason) {
    if (reason_out) *reason_out = reason;
}

static int set_u32(IMFAttributes* a, const GUID* key, UINT32 v) {
    return SUCCEEDED(a->lpVtbl->SetUINT32(a, key, v));
}
static int set_guid_attr(IMFAttributes* a, const GUID* key, const GUID* v) {
    return SUCCEEDED(a->lpVtbl->SetGUID(a, key, v));
}
static int set_blob(IMFAttributes* a, const GUID* key, const UINT8* data, UINT32 size) {
    return SUCCEEDED(a->lpVtbl->SetBlob(a, key, data, size));
}

static IMFMediaType* make_aac_input_type(int channels, int sample_rate, const uint8_t* asc, int asc_size) {
    IMFMediaType* t = NULL;
    HRESULT hr;
    UINT8* user = NULL;
    UINT32 user_size = 0;

    hr = MFCreateMediaType(&t);
    if (FAILED(hr) || !t) return NULL;

    set_guid_attr((IMFAttributes*)t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    set_guid_attr((IMFAttributes*)t, &MF_MT_SUBTYPE, &MFAudioFormat_AAC);
    if (channels > 0) set_u32((IMFAttributes*)t, &MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
    if (sample_rate > 0) set_u32((IMFAttributes*)t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)sample_rate);
    set_u32((IMFAttributes*)t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    /* MF_MT_AAC_PAYLOAD_TYPE = 0 (raw AAC) */
    t->lpVtbl->SetUINT32(t, &RV_GUID_MF_MT_AAC_PAYLOAD_TYPE, 0);
    /* profile level indication: 0xFE = no specific profile */
    t->lpVtbl->SetUINT32(t, &RV_GUID_MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0xFE);

    /* User data = HEAACWAVEINFO fields after WAVEFORMATEX (12 bytes) + AudioSpecificConfig */
    user_size = 12 + (asc_size > 0 ? (UINT32)asc_size : 0);
    user = (UINT8*)CoTaskMemAlloc(user_size);
    if (user) {
        memset(user, 0, user_size);
        /* wPayloadType = 0 (raw AAC) */
        user[0] = 0; user[1] = 0;
        /* wAudioProfileLevelIndication = 0xFE */
        user[2] = 0xFE; user[3] = 0x00;
        /* wStructType = 0 */
        user[4] = 0; user[5] = 0;
        /* wReserved1 = 0 */
        user[6] = 0; user[7] = 0;
        /* dwReserved2 = 0 */
        user[8] = 0; user[9] = 0; user[10] = 0; user[11] = 0;
        if (asc && asc_size > 0) memcpy(user + 12, asc, (size_t)asc_size);
        set_blob((IMFAttributes*)t, &MF_MT_USER_DATA, user, user_size);
        CoTaskMemFree(user);
        user = NULL;
    }

    /* Also set block alignment / avg bytes if possible (some decoders like them) */
    if (channels > 0) set_u32((IMFAttributes*)t, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);

    return t;
}

static IMFMediaType* make_mp3_input_type(int channels, int sample_rate) {
    IMFMediaType* t = NULL;
    HRESULT hr = MFCreateMediaType(&t);
    if (FAILED(hr) || !t) return NULL;
    set_guid_attr((IMFAttributes*)t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    set_guid_attr((IMFAttributes*)t, &MF_MT_SUBTYPE, &MFAudioFormat_MP3);
    if (channels > 0) set_u32((IMFAttributes*)t, &MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
    if (sample_rate > 0) set_u32((IMFAttributes*)t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)sample_rate);
    return t;
}

static IMFMediaType* make_opus_input_type(int channels, int sample_rate) {
    /* Opus subtype GUID is not always in mingw headers; define it.
       MFAudioFormat_Opus = {0000704f-0000-0010-8000-00aa00389b71} */
    static const GUID RV_MFAudioFormat_Opus = { 0x0000704f, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
    IMFMediaType* t = NULL;
    HRESULT hr = MFCreateMediaType(&t);
    if (FAILED(hr) || !t) return NULL;
    set_guid_attr((IMFAttributes*)t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    set_guid_attr((IMFAttributes*)t, &MF_MT_SUBTYPE, &RV_MFAudioFormat_Opus);
    if (channels > 0) set_u32((IMFAttributes*)t, &MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
    if (sample_rate > 0) set_u32((IMFAttributes*)t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)sample_rate);
    return t;
}

static int configure_output_type(IMFTransform* mft, DWORD out_id, MfPcmInfo* out_info) {
    HRESULT hr;
    DWORD i;
    IMFMediaType* chosen = NULL;
    int chosen_is_float = 0;

    /* Prefer float32, then 16-bit PCM */
    for (i = 0; i < 64; i++) {
        IMFMediaType* t = NULL;
        GUID subtype;
        hr = mft->lpVtbl->GetOutputAvailableType(mft, out_id, i, &t);
        if (hr == MF_E_NO_MORE_TYPES) break;
        if (FAILED(hr) || !t) continue;
        if (FAILED(t->lpVtbl->GetGUID(t, &MF_MT_SUBTYPE, &subtype))) { t->lpVtbl->Release(t); continue; }
        if (IsEqualGUID(&subtype, &MFAudioFormat_Float)) {
            chosen = t; chosen_is_float = 1; break;
        }
        if (IsEqualGUID(&subtype, &MFAudioFormat_PCM) && !chosen) {
            /* keep looking for float but remember PCM */
            chosen = t; chosen_is_float = 0; continue;
        }
        t->lpVtbl->Release(t);
    }

    if (!chosen) {
        /* Try to set a reasonable output type ourselves */
        IMFMediaType* t = NULL;
        hr = MFCreateMediaType(&t);
        if (FAILED(hr) || !t) return 0;
        set_guid_attr((IMFAttributes*)t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        set_guid_attr((IMFAttributes*)t, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
        set_u32((IMFAttributes*)t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
        hr = mft->lpVtbl->SetOutputType(mft, out_id, t, 0);
        if (FAILED(hr)) {
            /* try PCM 16 */
            t->lpVtbl->SetGUID(t, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
            t->lpVtbl->SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            hr = mft->lpVtbl->SetOutputType(mft, out_id, t, 0);
        }
        if (FAILED(hr)) { t->lpVtbl->Release(t); return 0; }
        chosen = t; chosen_is_float = 1; /* assume float if first succeeded, else adjusted below */
        /* read back actual subtype */
        {
            GUID st;
            if (SUCCEEDED(chosen->lpVtbl->GetGUID(chosen, &MF_MT_SUBTYPE, &st))) {
                chosen_is_float = IsEqualGUID(&st, &MFAudioFormat_Float);
            }
        }
    } else {
        hr = mft->lpVtbl->SetOutputType(mft, out_id, chosen, 0);
        if (FAILED(hr)) {
            /* If float was chosen but couldn't be set, try PCM */
            if (chosen_is_float) {
                GUID st;
                chosen->lpVtbl->SetGUID(chosen, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
                chosen->lpVtbl->SetUINT32(chosen, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                hr = mft->lpVtbl->SetOutputType(mft, out_id, chosen, 0);
                if (FAILED(hr)) { chosen->lpVtbl->Release(chosen); return 0; }
                chosen_is_float = 0;
            } else {
                chosen->lpVtbl->Release(chosen);
                return 0;
            }
        }
    }

    /* Read back info */
    {
        GUID st;
        UINT32 v = 0;
        out_info->channels = 0;
        out_info->sample_rate = 0;
        out_info->bits_per_sample = 0;
        out_info->is_float = chosen_is_float ? 1 : 0;
        if (SUCCEEDED(chosen->lpVtbl->GetGUID(chosen, &MF_MT_SUBTYPE, &st))) {
            if (IsEqualGUID(&st, &MFAudioFormat_Float)) out_info->is_float = 1;
            else if (IsEqualGUID(&st, &MFAudioFormat_PCM)) out_info->is_float = 0;
        }
        if (SUCCEEDED(chosen->lpVtbl->GetUINT32(chosen, &MF_MT_AUDIO_NUM_CHANNELS, &v))) out_info->channels = (int)v;
        v = 0;
        if (SUCCEEDED(chosen->lpVtbl->GetUINT32(chosen, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &v))) out_info->sample_rate = (int)v;
        v = 0;
        if (SUCCEEDED(chosen->lpVtbl->GetUINT32(chosen, &MF_MT_AUDIO_BITS_PER_SAMPLE, &v))) out_info->bits_per_sample = (int)v;
        if (out_info->bits_per_sample == 0) out_info->bits_per_sample = out_info->is_float ? 32 : 16;
        if (out_info->channels <= 0) out_info->channels = 1;
        if (out_info->sample_rate <= 0) out_info->sample_rate = 44100;
    }

    chosen->lpVtbl->Release(chosen);
    return 1;
}

static void apply_output_type_info(MfAudioDecoder* dec, IMFMediaType* t) {
    GUID st;
    UINT32 v = 0;
    if (!dec || !t) return;
    dec->out_info.channels = 0;
    dec->out_info.sample_rate = 0;
    dec->out_info.bits_per_sample = 0;
    dec->out_info.is_float = 0;
    if (SUCCEEDED(t->lpVtbl->GetGUID(t, &MF_MT_SUBTYPE, &st))) {
        if (IsEqualGUID(&st, &MFAudioFormat_Float)) dec->out_info.is_float = 1;
        else dec->out_info.is_float = 0;
    }
    if (SUCCEEDED(t->lpVtbl->GetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, &v))) dec->out_info.channels = (int)v;
    v = 0;
    if (SUCCEEDED(t->lpVtbl->GetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &v))) dec->out_info.sample_rate = (int)v;
    v = 0;
    if (SUCCEEDED(t->lpVtbl->GetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, &v))) dec->out_info.bits_per_sample = (int)v;
    if (dec->out_info.bits_per_sample == 0) dec->out_info.bits_per_sample = dec->out_info.is_float ? 32 : 16;
    if (dec->out_info.channels <= 0) dec->out_info.channels = 1;
    if (dec->out_info.sample_rate <= 0) dec->out_info.sample_rate = 44100;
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

MfAudioDecoder* mfdec_open(const char* codec, int channels, int sample_rate,
                           const uint8_t* extradata, int extradata_size,
                           const char** reason_out) {
    IMFActivate** acts = NULL;
    UINT32 act_count = 0;
    HRESULT hr;
    IMFTransform* mft = NULL;
    IMFMediaType* in_type = NULL;
    MfAudioDecoder* dec = NULL;
    MFT_REGISTER_TYPE_INFO in_info;
    GUID subtype_in;
    DWORD in_id = 0, out_id = 0;
    DWORD in_ids[1] = {0};
    DWORD out_ids[1] = {0};
    int has_stream_ids = 1;

    if (reason_out) *reason_out = NULL;

    if (!mfdec_startup()) { set_reason(reason_out, "mf_startup_failed"); return NULL; }

    if (!codec) { set_reason(reason_out, "unsupported_format"); return NULL; }

    if (strcmp(codec, "aac") == 0) subtype_in = MFAudioFormat_AAC;
    else if (strcmp(codec, "mp3") == 0) subtype_in = MFAudioFormat_MP3;
    else if (strcmp(codec, "opus") == 0) {
        static const GUID RV_MFAudioFormat_Opus = { 0x0000704f, 0x0000, 0x0010, { 0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71 } };
        subtype_in = RV_MFAudioFormat_Opus;
    } else { set_reason(reason_out, "unsupported_format"); return NULL; }

    in_info.guidMajorType = MFMediaType_Audio;
    in_info.guidSubtype = subtype_in;

    /* MFTEnumEx: mingw takes GUID by value for first arg. */
    hr = MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER,
                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                   &in_info, NULL, &acts, &act_count);
    if (FAILED(hr) || !acts || act_count == 0) {
        if (acts) {
            /* free the array; no objects activated yet */
            CoTaskMemFree(acts);
            acts = NULL;
        }
        set_reason(reason_out, "no_windows_codec");
        return NULL;
    }

    mft = activate_first(acts, act_count);

    /* Release all activate objects, then free the array with CoTaskMemFree (per brief). */
    {
        UINT32 i;
        for (i = 0; i < act_count; i++) {
            if (acts[i]) { acts[i]->lpVtbl->Release(acts[i]); acts[i] = NULL; }
        }
        CoTaskMemFree(acts);
        acts = NULL;
        act_count = 0;
    }

    if (!mft) { set_reason(reason_out, "no_windows_codec"); return NULL; }

    /* Get stream IDs (may return E_NOTIMPL) */
    hr = mft->lpVtbl->GetStreamIDs(mft, 1, in_ids, 1, out_ids);
    if (hr == E_NOTIMPL) {
        has_stream_ids = 0;
        in_id = 0; out_id = 0;
    } else if (SUCCEEDED(hr)) {
        has_stream_ids = 1;
        in_id = in_ids[0];
        out_id = out_ids[0];
    } else {
        /* Some implementations return other errors; fall back to 0/0 */
        has_stream_ids = 0;
        in_id = 0; out_id = 0;
    }

    /* Build input type */
    if (strcmp(codec, "aac") == 0) {
        in_type = make_aac_input_type(channels, sample_rate, extradata, extradata_size);
    } else if (strcmp(codec, "mp3") == 0) {
        in_type = make_mp3_input_type(channels, sample_rate);
    } else {
        in_type = make_opus_input_type(channels, sample_rate);
    }
    if (!in_type) {
        mft->lpVtbl->Release(mft);
        set_reason(reason_out, "unsupported_format");
        return NULL;
    }

    /* Input type first */
    hr = mft->lpVtbl->SetInputType(mft, in_id, in_type, 0);
    if (FAILED(hr)) {
        in_type->lpVtbl->Release(in_type);
        mft->lpVtbl->Release(mft);
        set_reason(reason_out, "no_windows_codec");
        return NULL;
    }
    in_type->lpVtbl->Release(in_type);
    in_type = NULL;

    dec = (MfAudioDecoder*)calloc(1, sizeof(MfAudioDecoder));
    if (!dec) {
        mft->lpVtbl->Release(mft);
        set_reason(reason_out, "oom");
        return NULL;
    }
    dec->mft = mft;
    dec->in_id = in_id;
    dec->out_id = out_id;
    dec->has_stream_ids = has_stream_ids;
    dec->input_set = 1;

    /* Output type next */
    if (!configure_output_type(mft, out_id, &dec->out_info)) {
        mft->lpVtbl->Release(mft);
        free(dec);
        set_reason(reason_out, "no_windows_codec");
        return NULL;
    }
    dec->output_set = 1;

    /* Query output stream info */
    {
        MFT_OUTPUT_STREAM_INFO si;
        memset(&si, 0, sizeof(si));
        hr = mft->lpVtbl->GetOutputStreamInfo(mft, out_id, &si);
        if (SUCCEEDED(hr)) {
            dec->out_stream_info_flags = si.dwFlags;
            dec->out_cb_size = si.cbSize;
            dec->out_cb_alignment = si.cbAlignment;
        } else {
            dec->out_stream_info_flags = 0;
            dec->out_cb_size = 0;
            dec->out_cb_alignment = 0;
        }
    }

    /* Begin streaming */
    hr = mft->lpVtbl->ProcessMessage(mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    (void)hr;
    hr = mft->lpVtbl->ProcessMessage(mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    (void)hr;
    dec->streaming_started = 1;

    return dec;
}


static void stash_pending(MfAudioDecoder* dec, const uint8_t* data, int size, const MfPcmInfo* info) {
    uint8_t* n;
    if (!dec || !data || size <= 0) return;
    if (dec->pending) {
        n = (uint8_t*)realloc(dec->pending, (size_t)dec->pending_size + (size_t)size);
        if (!n) return;
        memcpy(n + dec->pending_size, data, (size_t)size);
        dec->pending = n;
        dec->pending_size += size;
    } else {
        n = (uint8_t*)malloc((size_t)size);
        if (!n) return;
        memcpy(n, data, (size_t)size);
        dec->pending = n;
        dec->pending_size = size;
    }
    if (info) dec->pending_info = *info;
}

static int do_process_output(MfAudioDecoder* dec, uint8_t** out_data, int* out_size, MfPcmInfo* out_info) {
    HRESULT hr;
    MFT_OUTPUT_DATA_BUFFER outbuf;
    MFT_OUTPUT_STREAM_INFO si;
    IMFSample* sample = NULL;
    IMFMediaBuffer* buffer = NULL;
    DWORD status = 0;
    BYTE* ptr = NULL;
    DWORD maxLen = 0, curLen = 0;

    if (!dec || !dec->mft) return -1;

    memset(&outbuf, 0, sizeof(outbuf));
    outbuf.dwStreamID = dec->out_id;
    outbuf.pSample = NULL;
    outbuf.dwStatus = 0;
    outbuf.pEvents = NULL;

    memset(&si, 0, sizeof(si));
    hr = dec->mft->lpVtbl->GetOutputStreamInfo(dec->mft, dec->out_id, &si);
    if (SUCCEEDED(hr)) {
        dec->out_stream_info_flags = si.dwFlags;
        dec->out_cb_size = si.cbSize;
        dec->out_cb_alignment = si.cbAlignment;
    }

    if (!(dec->out_stream_info_flags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
        DWORD cb = dec->out_cb_size;
        if (cb == 0) cb = 8192;
        if (dec->out_cb_alignment > 0) {
            DWORD a = dec->out_cb_alignment + 1;
            DWORD aligned = ((cb + a - 1) / a) * a;
            if (aligned >= cb) cb = aligned;
            else cb = dec->out_cb_size;
        }
        hr = MFCreateSample(&sample);
        if (FAILED(hr) || !sample) return -1;
        hr = MFCreateMemoryBuffer(cb, &buffer);
        if (FAILED(hr) || !buffer) { sample->lpVtbl->Release(sample); return -1; }
        hr = sample->lpVtbl->AddBuffer(sample, buffer);
        buffer->lpVtbl->Release(buffer);
        buffer = NULL;
        if (FAILED(hr)) { sample->lpVtbl->Release(sample); return -1; }
        outbuf.pSample = sample;
    }

    hr = dec->mft->lpVtbl->ProcessOutput(dec->mft, 0, 1, &outbuf, &status);

    if (outbuf.pEvents) {
        outbuf.pEvents->lpVtbl->Release(outbuf.pEvents);
        outbuf.pEvents = NULL;
    }

    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        if (outbuf.pSample) outbuf.pSample->lpVtbl->Release(outbuf.pSample);
        return 0;
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        if (outbuf.pSample) outbuf.pSample->lpVtbl->Release(outbuf.pSample);
        {
            IMFMediaType* t = NULL;
            HRESULT hr2;
            DWORD i;
            dec->output_set = 0;
            for (i = 0; i < 64; i++) {
                GUID subtype;
                hr2 = dec->mft->lpVtbl->GetOutputAvailableType(dec->mft, dec->out_id, i, &t);
                if (hr2 == MF_E_NO_MORE_TYPES) break;
                if (FAILED(hr2) || !t) continue;
                if (FAILED(t->lpVtbl->GetGUID(t, &MF_MT_SUBTYPE, &subtype))) { t->lpVtbl->Release(t); t=NULL; continue; }
                if (IsEqualGUID(&subtype, &MFAudioFormat_Float) || IsEqualGUID(&subtype, &MFAudioFormat_PCM)) {
                    hr2 = dec->mft->lpVtbl->SetOutputType(dec->mft, dec->out_id, t, 0);
                    if (SUCCEEDED(hr2)) {
                        apply_output_type_info(dec, t);
                        dec->output_set = 1;
                        t->lpVtbl->Release(t);
                        t = NULL;
                        break;
                    }
                }
                t->lpVtbl->Release(t); t = NULL;
            }
            if (t) { t->lpVtbl->Release(t); t = NULL; }
            memset(&si, 0, sizeof(si));
            hr2 = dec->mft->lpVtbl->GetOutputStreamInfo(dec->mft, dec->out_id, &si);
            if (SUCCEEDED(hr2)) { dec->out_stream_info_flags = si.dwFlags; dec->out_cb_size = si.cbSize; dec->out_cb_alignment = si.cbAlignment; }
        }
        return 2;
    }
    if (FAILED(hr)) {
        if (outbuf.pSample) outbuf.pSample->lpVtbl->Release(outbuf.pSample);
        if (hr == MF_E_NOTACCEPTING) return 0;
        fprintf(stderr, "[mfdecode] ProcessOutput failed hr=0x%08lX\n", (unsigned long)hr);
        return -1;
    }

    if (!outbuf.pSample) return 0;

    hr = outbuf.pSample->lpVtbl->ConvertToContiguousBuffer(outbuf.pSample, &buffer);
    if (FAILED(hr) || !buffer) { outbuf.pSample->lpVtbl->Release(outbuf.pSample); return -1; }

    hr = buffer->lpVtbl->Lock(buffer, &ptr, &maxLen, &curLen);
    if (FAILED(hr) || !ptr || curLen == 0) {
        if (SUCCEEDED(hr)) buffer->lpVtbl->Unlock(buffer);
        buffer->lpVtbl->Release(buffer);
        outbuf.pSample->lpVtbl->Release(outbuf.pSample);
        return 0;
    }

    if (out_data && out_size) {
        uint8_t* copy = (uint8_t*)malloc(curLen);
        if (!copy) {
            buffer->lpVtbl->Unlock(buffer);
            buffer->lpVtbl->Release(buffer);
            outbuf.pSample->lpVtbl->Release(outbuf.pSample);
            return -1;
        }
        memcpy(copy, ptr, curLen);
        *out_data = copy;
        *out_size = (int)curLen;
        if (out_info) *out_info = dec->out_info;
    }

    buffer->lpVtbl->Unlock(buffer);
    buffer->lpVtbl->Release(buffer);
    outbuf.pSample->lpVtbl->Release(outbuf.pSample);
    return 1;
}

int mfdec_send(MfAudioDecoder* dec, const uint8_t* data, int size, int64_t pts_100ns) {
    HRESULT hr;
    IMFSample* sample = NULL;
    IMFMediaBuffer* buffer = NULL;
    BYTE* ptr = NULL;
    int attempts = 0;

    if (!dec || !dec->mft || !data || size <= 0) return 0;
    if (!dec->output_set) return 0;

    hr = MFCreateSample(&sample);
    if (FAILED(hr) || !sample) return 0;
    hr = MFCreateMemoryBuffer((DWORD)size, &buffer);
    if (FAILED(hr) || !buffer) { sample->lpVtbl->Release(sample); return 0; }
    hr = buffer->lpVtbl->Lock(buffer, &ptr, NULL, NULL);
    if (FAILED(hr) || !ptr) { buffer->lpVtbl->Release(buffer); sample->lpVtbl->Release(sample); return 0; }
    memcpy(ptr, data, (size_t)size);
    buffer->lpVtbl->Unlock(buffer);
    hr = buffer->lpVtbl->SetCurrentLength(buffer, (DWORD)size);
    if (FAILED(hr)) { buffer->lpVtbl->Release(buffer); sample->lpVtbl->Release(sample); return 0; }
    hr = sample->lpVtbl->AddBuffer(sample, buffer);
    buffer->lpVtbl->Release(buffer);
    buffer = NULL;
    if (FAILED(hr)) { sample->lpVtbl->Release(sample); return 0; }

    if (pts_100ns >= 0) {
        sample->lpVtbl->SetSampleTime(sample, (LONGLONG)pts_100ns);
    }

    for (attempts = 0; attempts < 32; attempts++) {
        hr = dec->mft->lpVtbl->ProcessInput(dec->mft, dec->in_id, sample, 0);
        if (SUCCEEDED(hr)) {
            sample->lpVtbl->Release(sample);
            return 1;
        }
        if (hr == MF_E_NOTACCEPTING) {
            uint8_t* out = NULL; int out_size = 0; MfPcmInfo info;
            int rr = do_process_output(dec, &out, &out_size, &info);
            if (rr == 1) {
                if (out && out_size > 0) {
                    stash_pending(dec, out, out_size, &info);
                }
                if (out) free(out);
                /* Keep drained output (if any) and retry ProcessInput. */
                continue;
            }
            if (rr == 2) { if (out) free(out); continue; }
            if (out) free(out);
            if (rr == 0) { Sleep(1); continue; }
            fprintf(stderr, "[mfdecode] ProcessInput NOTACCEPTING drain failed rr=%d\n", rr);
            sample->lpVtbl->Release(sample);
            return 0;
        }
        fprintf(stderr, "[mfdecode] ProcessInput failed hr=0x%08lX\n", (unsigned long)hr);
        sample->lpVtbl->Release(sample);
        return 0;
    }

    sample->lpVtbl->Release(sample);
    return 0;
}

int mfdec_receive(MfAudioDecoder* dec, uint8_t** out_data, int* out_size, MfPcmInfo* out_info) {
    if (out_data) *out_data = NULL;
    if (out_size) *out_size = 0;
    if (!dec) return 0;
    if (out_info) *out_info = dec->out_info;

    if (dec->pending && dec->pending_size > 0) {
        if (out_data) *out_data = dec->pending;
        else free(dec->pending);
        if (out_size) *out_size = dec->pending_size;
        if (out_info) *out_info = dec->pending_info;
        dec->pending = NULL;
        dec->pending_size = 0;
        return 1;
    }

    return do_process_output(dec, out_data, out_size, out_info);
}

int mfdec_drain(MfAudioDecoder* dec) {
    HRESULT hr;
    if (!dec || !dec->mft) return 0;
    if (dec->drain_sent) return 1;
    hr = dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    (void)hr;
    hr = dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_DRAIN, 0);
    (void)hr;
    dec->drain_sent = 1;
    dec->draining = 1;
    return 1;
}

void mfdec_get_info(MfAudioDecoder* dec, MfPcmInfo* out_info) {
    if (!out_info) return;
    if (!dec) { memset(out_info, 0, sizeof(*out_info)); return; }
    *out_info = dec->out_info;
}

void mfdec_free_output(uint8_t* data) {
    if (data) free(data);
}

void mfdec_close(MfAudioDecoder* dec) {
    if (!dec) return;
    if (dec->mft) {
        if (dec->streaming_started && !dec->drain_sent) {
            dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            dec->mft->lpVtbl->ProcessMessage(dec->mft, MFT_MESSAGE_COMMAND_DRAIN, 0);
        }
        dec->mft->lpVtbl->Release(dec->mft);
        dec->mft = NULL;
    }
    if (dec->pending) { free(dec->pending); dec->pending = NULL; dec->pending_size = 0; }
    free(dec);
}

float* mfdec_to_float(const uint8_t* data, int size, const MfPcmInfo* info, int* out_samples_per_channel) {
    int bytes_per_sample;
    int channels;
    int total_samples;
    int n;
    int i;
    float* out;
    if (!data || size <= 0 || !info) return NULL;
    channels = info->channels > 0 ? info->channels : 1;
    if (info->is_float && info->bits_per_sample == 32) bytes_per_sample = 4;
    else if (info->bits_per_sample == 32) bytes_per_sample = 4;
    else bytes_per_sample = 2;
    total_samples = size / bytes_per_sample;
    n = total_samples / channels;
    if (n <= 0) return NULL;
    out = (float*)malloc((size_t)n * (size_t)channels * sizeof(float));
    if (!out) return NULL;
    if (info->is_float && info->bits_per_sample == 32) {
        memcpy(out, data, (size_t)n * (size_t)channels * sizeof(float));
    } else if (info->bits_per_sample == 16) {
        const int16_t* s = (const int16_t*)data;
        for (i = 0; i < n * channels; i++) out[i] = (float)s[i] / 32768.0f;
    } else if (info->bits_per_sample == 32) {
        const int32_t* s = (const int32_t*)data;
        for (i = 0; i < n * channels; i++) out[i] = (float)((double)s[i] / 2147483648.0);
    } else {
        free(out);
        return NULL;
    }
    if (out_samples_per_channel) *out_samples_per_channel = n;
    return out;
}
