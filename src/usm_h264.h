#ifndef VLC_USM_H264_H
#define VLC_USM_H264_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 检测 H.264 帧是否为 IDR 关键帧（通过 NAL unit type 判断） */
bool usm_h264_is_keyframe(const uint8_t *frame_data, size_t frame_size);

/* 验证数据是否看起来像有效的 H.264  Annex B 字节流 */
bool usm_h264_looks_valid(const uint8_t *data, size_t size);

/* 从 Annex B 字节流中搜索 SPS 并解析视频宽高。
   data 可以以 start code 开头，函数会自行跳过。 */
bool usm_h264_parse_sps_dimensions(const uint8_t *data, size_t size,
                                   uint32_t *width, uint32_t *height);

/* 从 Annex B 字节流中提取 SPS + PPS NAL unit（含 start code），
   用于设置解码器 extradata。返回 malloc 的 buffer，调用者负责 free。
   若未找到 SPS+PPS 则返回 NULL，*out_size 设为 0。 */
uint8_t *usm_h264_extract_extradata(const uint8_t *data, size_t size,
                                    size_t *out_size);

#endif
