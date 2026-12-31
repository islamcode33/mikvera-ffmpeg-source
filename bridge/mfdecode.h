#ifndef MFDECODE_H
#define MFDECODE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MfAudioDecoder MfAudioDecoder;

typedef struct {
    int channels;
    int sample_rate;
    int bits_per_sample; /* 16 or 32 */
    int is_float;
} MfPcmInfo;

/* Returns 1 if MF startup succeeded (or was already done). */
int mfdec_startup(void);
void mfdec_shutdown(void);

/* Create decoder for compressed audio. codec: "aac", "mp3", "opus".
   extradata/extradata_size: codec-specific (AAC AudioSpecificConfig). May be NULL/0.
   Returns NULL on failure. reason_out receives a static string like "no_windows_codec" or "unsupported_format". */
MfAudioDecoder* mfdec_open(const char* codec, int channels, int sample_rate,
                           const uint8_t* extradata, int extradata_size,
                           const char** reason_out);

/* Feed one compressed packet. Returns 1 on success, 0 on failure. */
int mfdec_send(MfAudioDecoder* dec, const uint8_t* data, int size, int64_t pts_100ns);

/* Receive decoded PCM. Returns: 1 = output produced, 0 = need more input / no output, -1 = fatal error, 2 = format changed (call mfdec_get_info). */
int mfdec_receive(MfAudioDecoder* dec, uint8_t** out_data, int* out_size, MfPcmInfo* out_info);

/* Drain at end of stream. After drain, call receive until it returns 0. */
int mfdec_drain(MfAudioDecoder* dec);

void mfdec_get_info(MfAudioDecoder* dec, MfPcmInfo* out_info);
void mfdec_free_output(uint8_t* data);
void mfdec_close(MfAudioDecoder* dec);

/* Utility: convert common PCM buffer to interleaved float (caller frees with av_free). */
float* mfdec_to_float(const uint8_t* data, int size, const MfPcmInfo* info, int* out_samples_per_channel);

#endif
