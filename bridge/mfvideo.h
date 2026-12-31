#ifndef RVMFVIDEO_H
#define RVMFVIDEO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MfVideoDecoder MfVideoDecoder;
typedef struct {
    int width;          /* visible width */
    int height;         /* visible height */
    int stride_y;       /* coded stride (bytes) */
    int stride_uv;      /* coded UV stride (bytes) */
    int is_nv12;        /* 1 = NV12 (Y + interleaved UV) */
    int crop_x;         /* visible left offset in coded frame */
    int crop_y;         /* visible top offset in coded frame */
    int coded_width;    /* coded buffer width */
    int coded_height;   /* coded buffer height (padded rows) */
} MfVideoFrameInfo;

MfVideoDecoder* mfvdec_open(const char* codec, int width, int height,
                            const uint8_t* extradata, int extradata_size,
                            const char** reason_out);
int mfvdec_send(MfVideoDecoder* dec, const uint8_t* data, int size, int64_t pts_100ns, int keyframe);
int mfvdec_receive(MfVideoDecoder* dec, uint8_t** out_data, int* out_size, MfVideoFrameInfo* info, int64_t* out_pts100ns);
int mfvdec_drain(MfVideoDecoder* dec);
/* Drain without END_OF_STREAM (for per-keyframe fast mode). */
int mfvdec_drain_keyframe(MfVideoDecoder* dec);
/* Flush decoder state (drops buffered frames) so next send starts fresh. Used for fast keyframe mode. */
int mfvdec_flush(MfVideoDecoder* dec);
void mfvdec_free_output(uint8_t* data);
void mfvdec_close(MfVideoDecoder* dec);

/* NAL conversion helpers (Annex B). Returns newly allocated buffer; caller frees. */
uint8_t* h264_avcc_to_annexb(const uint8_t* data, int size, const uint8_t* extradata, int extradata_size,
                             int* out_size, int* out_is_key);
uint8_t* hevc_hvcc_to_annexb(const uint8_t* data, int size, const uint8_t* extradata, int extradata_size,
                             int* out_size, int* out_is_key);

#ifdef __cplusplus
}
#endif
#endif
