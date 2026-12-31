#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <mfapi.h>
#include <mferror.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>

#include "../bridge/mfdecode.h"

#ifndef MF_VERSION
#define MF_VERSION MF_SDK_VERSION
#endif
#ifndef MFSTARTUP_LITE
#define MFSTARTUP_LITE 0x1
#endif

static LONG WINAPI veh(EXCEPTION_POINTERS* ep) {
    DWORD code = 0;
    void* addr = NULL;
    HMODULE mod = NULL;
    char modName[MAX_PATH];
    DWORD64 base = 0;
    DWORD64 offset = 0;

    if (ep && ep->ExceptionRecord) {
        code = (DWORD)ep->ExceptionRecord->ExceptionCode;
        addr = ep->ExceptionRecord->ExceptionAddress;
    }

    if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)addr, &mod) && mod) {
        DWORD n = GetModuleFileNameA(mod, modName, MAX_PATH);
        if (n == 0) { modName[0] = '?'; modName[1] = 0; }
        base = (DWORD64)(uintptr_t)mod;
        offset = (DWORD64)(uintptr_t)addr - base;
        fprintf(stderr, "CRASH code=0x%08lX addr=%p module=%s offset=0x%llX\n",
                (unsigned long)code, addr, modName, (unsigned long long)offset);
    } else {
        fprintf(stderr, "CRASH code=0x%08lX addr=%p module=<unknown> offset=0x%llX\n",
                (unsigned long)code, addr, (unsigned long long)0);
    }
    fflush(stderr);
    /* Let process terminate normally with crash code */
    return EXCEPTION_CONTINUE_SEARCH;
}

static void print_hr(const char* label, HRESULT hr) {
    printf("%s hr=0x%08lX\n", label, (unsigned long)hr);
    fflush(stdout);
}

static double to_db(double v) {
    if (v <= 0.0) return -INFINITY;
    return 20.0 * log10(v);
}

int main(int argc, char** argv) {
    const char* path;
    int want_audio = 1; /* 1-based among audio tracks */
    AVFormatContext* fmt = NULL;
    AVDictionary* opts = NULL;
    int rc;
    unsigned i;
    int audio_seen = 0;
    int target_stream = -1;
    AVStream* st = NULL;
    AVCodecParameters* par = NULL;
    const char* codec_name = NULL;
    MfAudioDecoder* dec = NULL;
    const char* reason = NULL;
    AVPacket* pkt = NULL;
    long long total_samples = 0;
    double peak = 0.0;
    int out_channels = 0;
    int out_rate = 0;
    int64_t packet_count = 0;
    int64_t decoded_frames = 0;

    AddVectoredExceptionHandler(1, veh);

    if (argc < 2) {
        fprintf(stderr, "Usage: mftest.exe <file> [audio_track_number]\n");
        return 2;
    }
    path = argv[1];
    if (argc >= 3) want_audio = atoi(argv[2]);
    if (want_audio < 1) want_audio = 1;

    printf("file: %s\n", path);
    printf("want_audio_track: %d\n", want_audio);
    fflush(stdout);

    av_log_set_level(AV_LOG_ERROR);

    rc = avformat_open_input(&fmt, path, NULL, &opts);
    printf("avformat_open_input rc=%d\n", rc);
    if (rc < 0) { char e[256]; av_strerror(rc,e,sizeof(e)); printf("open_error: %s\n", e); return 1; }

    rc = avformat_find_stream_info(fmt, NULL);
    printf("avformat_find_stream_info rc=%d\n", rc);

    for (i = 0; i < fmt->nb_streams; i++) {
        AVStream* s = fmt->streams[i];
        if (!s || !s->codecpar) continue;
        if (s->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_seen++;
            printf("audio_stream index=%u track=%d codec=%s channels=%d sample_rate=%d\n",
                   i, audio_seen, avcodec_get_name(s->codecpar->codec_id),
                   s->codecpar->ch_layout.nb_channels, s->codecpar->sample_rate);
            if (audio_seen == want_audio) {
                target_stream = (int)i;
                st = s;
                par = s->codecpar;
            }
        }
    }

    if (target_stream < 0 || !st || !par) {
        printf("ERROR: requested audio track not found (found %d audio tracks)\n", audio_seen);
        avformat_close_input(&fmt);
        return 1;
    }

    codec_name = avcodec_get_name(par->codec_id);
    printf("selected stream=%d codec=%s\n", target_stream, codec_name);
    fflush(stdout);

    /* Step: MF startup */
    {
        HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        print_hr("CoInitializeEx(COINIT_MULTITHREADED)", hr);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
            printf("FATAL: CoInitializeEx failed\n");
            avformat_close_input(&fmt);
            return 1;
        }
        hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        print_hr("MFStartup(MFSTARTUP_LITE)", hr);
        if (FAILED(hr)) {
            printf("FATAL: MFStartup failed\n");
            CoUninitialize();
            avformat_close_input(&fmt);
            return 1;
        }
    }

    /* Use mfdec_open which does enum+open; but we also want step visibility.
       We call mfdec_open and report result. */
    {
        const char* mname = NULL;
        if (strcmp(codec_name, "aac") == 0) mname = "aac";
        else if (strcmp(codec_name, "mp3") == 0) mname = "mp3";
        else if (strcmp(codec_name, "opus") == 0) mname = "opus";
        else mname = codec_name;

        printf("mfdec_open codec=%s channels=%d rate=%d extradata=%d\n",
               mname,
               par->ch_layout.nb_channels > 0 ? par->ch_layout.nb_channels : 0,
               par->sample_rate,
               par->extradata_size);
        fflush(stdout);

        dec = mfdec_open(mname, par->ch_layout.nb_channels, par->sample_rate,
                         par->extradata, par->extradata_size, &reason);
        if (!dec) {
            printf("mfdec_open FAILED reason=%s\n", reason ? reason : "(null)");
            MFShutdown();
            CoUninitialize();
            avformat_close_input(&fmt);
            return 1;
        }
        printf("mfdec_open OK\n");
    }

    {
        MfPcmInfo info;
        memset(&info, 0, sizeof(info));
        mfdec_get_info(dec, &info);
        printf("decoder_output channels=%d sample_rate=%d bits=%d float=%d\n",
               info.channels, info.sample_rate, info.bits_per_sample, info.is_float);
        out_channels = info.channels;
        out_rate = info.sample_rate;
    }

    pkt = av_packet_alloc();
    if (!pkt) { printf("OOM packet\n"); mfdec_close(dec); MFShutdown(); CoUninitialize(); avformat_close_input(&fmt); return 1; }

    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index != target_stream) { av_packet_unref(pkt); continue; }
        packet_count++;
        {
            int64_t pts100 = -1;
            if (pkt->pts != AV_NOPTS_VALUE && st->time_base.den) {
                double sec = (double)pkt->pts * (double)st->time_base.num / (double)st->time_base.den;
                pts100 = (int64_t)(sec * 10000000.0);
            }
            int sr = mfdec_send(dec, pkt->data, pkt->size, pts100);
            if (!sr) {
                printf("mfdec_send FAILED at packet=%lld\n", (long long)packet_count);
            }
        }
        av_packet_unref(pkt);

        for (;;) {
            uint8_t* out = NULL; int out_size = 0; MfPcmInfo info;
            int rr = mfdec_receive(dec, &out, &out_size, &info);
            if (rr == 2) continue;
            if (rr == 1 && out && out_size > 0) {
                int spc = 0;
                float* f = mfdec_to_float(out, out_size, &info, &spc);
                if (f && spc > 0) {
                    int n = spc * (info.channels > 0 ? info.channels : 1);
                    int k;
                    for (k = 0; k < n; k++) {
                        double av = fabs((double)f[k]);
                        if (av > peak) peak = av;
                    }
                    total_samples += spc;
                    out_channels = info.channels;
                    out_rate = info.sample_rate;
                    decoded_frames++;
                }
                if (f) free(f);
                mfdec_free_output(out);
                continue;
            }
            if (out) mfdec_free_output(out);
            if (rr < 0) { printf("mfdec_receive ERROR\n"); }
            break;
        }
    }
    av_packet_free(&pkt);

    printf("drain...\n");
    fflush(stdout);
    mfdec_drain(dec);
    for (;;) {
        uint8_t* out = NULL; int out_size = 0; MfPcmInfo info;
        int rr = mfdec_receive(dec, &out, &out_size, &info);
        if (rr == 2) continue;
        if (rr == 1 && out && out_size > 0) {
            int spc = 0;
            float* f = mfdec_to_float(out, out_size, &info, &spc);
            if (f && spc > 0) {
                int n = spc * (info.channels > 0 ? info.channels : 1);
                int k;
                for (k = 0; k < n; k++) { double av = fabs((double)f[k]); if (av > peak) peak = av; }
                total_samples += spc;
                out_channels = info.channels;
                out_rate = info.sample_rate;
                decoded_frames++;
            }
            if (f) free(f);
            mfdec_free_output(out);
            continue;
        }
        if (out) mfdec_free_output(out);
        break;
    }

    printf("packets=%lld decoded_frames=%lld total_samples_per_channel=%lld channels=%d rate=%d peak=%.6f peak_db=%.2f\n",
           (long long)packet_count, (long long)decoded_frames, (long long)total_samples,
           out_channels, out_rate, peak, to_db(peak));
    fflush(stdout);

    mfdec_close(dec);
    MFShutdown();
    CoUninitialize();
    avformat_close_input(&fmt);
    printf("DONE\n");
    return 0;
}
