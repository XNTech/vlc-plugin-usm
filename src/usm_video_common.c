#include "usm_video_common.h"

#include "usm_h264.h"
#include "usm_mpeg.h"
#include "usm_vp9.h"

const char *usm_video_codec_name(usm_video_codec_t codec)
{
    switch (codec) {
    case USM_VIDEO_CODEC_VP9:   return "VP9";
    case USM_VIDEO_CODEC_H264:  return "H.264";
    case USM_VIDEO_CODEC_MPEG1: return "MPEG-1";
    default:                    return "unknown";
    }
}

bool usm_video_is_keyframe(usm_video_codec_t codec,
                           const uint8_t *frame_data, size_t frame_size)
{
    switch (codec) {
    case USM_VIDEO_CODEC_VP9:
        return usm_vp9_is_keyframe(frame_data, frame_size);
    case USM_VIDEO_CODEC_H264:
        return usm_h264_is_keyframe(frame_data, frame_size);
    case USM_VIDEO_CODEC_MPEG1:
        return usm_mpeg_is_keyframe(frame_data, frame_size);
    default:
        return false;
    }
}

bool usm_video_frame_looks_valid(usm_video_codec_t codec,
                                 const uint8_t *frame_data, size_t frame_size)
{
    switch (codec) {
    case USM_VIDEO_CODEC_VP9:
        /* VP9 没有简单的 magic bytes 检测；回退到最低限度检查 */
        return frame_data != NULL && frame_size > 0;
    case USM_VIDEO_CODEC_H264:
        return usm_h264_looks_valid(frame_data, frame_size);
    case USM_VIDEO_CODEC_MPEG1:
        return usm_mpeg_looks_valid(frame_data, frame_size);
    default:
        return false;
    }
}
