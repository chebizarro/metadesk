/* Private native NV12 encoder; calls are serialized by the encoder owner. */
#pragma once
#include <CoreVideo/CoreVideo.h>
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
#include <stdbool.h>

typedef struct MdVideoToolbox MdVideoToolbox;
MdVideoToolbox *md_vt_create(int width, int height, int fps, int bitrate);
void md_vt_destroy(MdVideoToolbox *vt);
int md_vt_bitrate(MdVideoToolbox *vt, int bitrate);
int md_vt_encode(MdVideoToolbox *vt, CVPixelBufferRef pixel, const AVFrame *cpu,
                 int64_t pts, bool force_keyframe, AVPacket *packet);
