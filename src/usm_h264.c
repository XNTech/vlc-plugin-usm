#include "usm_h264.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* H.264 NAL unit type 位掩码 */
enum {
    H264_NAL_TYPE_MASK    = 0x1f,
    H264_NAL_TYPE_IDR     = 5,   /* Coded slice of an IDR picture */
    H264_NAL_TYPE_SEI     = 6,   /* Supplemental enhancement information */
    H264_NAL_TYPE_SPS     = 7,   /* Sequence parameter set */
    H264_NAL_TYPE_PPS     = 8,   /* Picture parameter set */
    H264_NAL_TYPE_AUD     = 9,   /* Access unit delimiter */
    H264_NAL_TYPE_CODED_SLICE_NON_IDR = 1,
    H264_NAL_TYPE_CODED_SLICE_PART_A  = 2,
};

/* 在字节流中查找下一个 NAL start code（0x00000001 或 0x000001） */
static const uint8_t *next_start_code(const uint8_t *data, size_t size)
{
    if (size < 4) {
        return NULL;
    }
    for (size_t i = 0; i < size - 3; i++) {
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            if (data[i + 2] == 0x01) {
                return &data[i];
            }
            if (data[i + 2] == 0x00 && data[i + 3] == 0x01) {
                return &data[i];
            }
        }
    }
    return NULL;
}

/* 获取 start code 长度（3 或 4 字节） */
static size_t start_code_len(const uint8_t *start)
{
    return (start[2] == 0x01) ? 3 : 4;
}

bool usm_h264_is_keyframe(const uint8_t *frame_data, size_t frame_size)
{
    if (frame_data == NULL || frame_size < 5) {
        return false;
    }

    const uint8_t *start = next_start_code(frame_data, frame_size);
    if (start == NULL || start != frame_data) {
        return false;
    }

    size_t offset = start_code_len(start);
    bool has_idr = false;
    bool has_slice = false;

    while (offset < frame_size) {
        const uint8_t *next = next_start_code(
            frame_data + offset, frame_size - offset);

        const uint8_t nal_type = frame_data[offset] & H264_NAL_TYPE_MASK;

        if (nal_type == H264_NAL_TYPE_IDR) {
            has_idr = true;
        }
        if (nal_type == H264_NAL_TYPE_CODED_SLICE_NON_IDR ||
            nal_type == H264_NAL_TYPE_CODED_SLICE_PART_A) {
            has_slice = true;
        }

        if (nal_type >= 1 && nal_type <= 5) {
            /* slice NAL unit — 一旦找到 slice 就可以停止判断 */
            break;
        }

        if (next == NULL) {
            break;
        }
        offset = (size_t)(next - frame_data) + start_code_len(next);
    }

    /* 如果是 IDR 或者只看到 IDR-related NAL 而没有 non-IDR slice，则视为关键帧 */
    if (has_idr) {
        return true;
    }
    /* 如果没有 slice 但有 SPS/PPS，可能是配置帧，也当作关键帧 */
    if (!has_slice) {
        /* 检查是否有 SPS */
        offset = start_code_len(frame_data);
        while (offset < frame_size) {
            const uint8_t *next = next_start_code(
                frame_data + offset, frame_size - offset);
            const uint8_t nal_type = frame_data[offset] & H264_NAL_TYPE_MASK;
            if (nal_type == H264_NAL_TYPE_SPS || nal_type == H264_NAL_TYPE_IDR) {
                return true;
            }
            if (next == NULL) break;
            offset = (size_t)(next - frame_data) + start_code_len(next);
        }
    }
    return false;
}

bool usm_h264_looks_valid(const uint8_t *data, size_t size)
{
    if (data == NULL || size < 5) {
        return false;
    }

    /* H.264 Annex B 必须以 start code 开头 */
    if (!(data[0] == 0x00 && data[1] == 0x00 &&
          (data[2] == 0x01 || (data[2] == 0x00 && data[3] == 0x01)))) {
        return false;
    }

    /* 检查第一个 NAL unit type 是否在有效范围 */
    size_t sc_len = (data[2] == 0x01) ? 3 : 4;
    if (sc_len >= size) {
        return false;
    }

    const uint8_t nal_type = data[sc_len] & H264_NAL_TYPE_MASK;
    /* 有效的 NAL unit types: 1-15 (non-reserved) */
    if (nal_type == 0 || nal_type > 15) {
        return false;
    }

    /* 禁止位必须为 0 */
    if ((data[sc_len] & 0x80) != 0) {
        return false;
    }

    return true;
}

/* ---- 简易 Exp-Golomb 解码器 ---- */

typedef struct usm_bit_reader {
    const uint8_t *data;
    size_t size_bits;
    size_t pos;
} usm_bit_reader_t;

static void br_init(usm_bit_reader_t *br, const uint8_t *data, size_t size)
{
    br->data = data;
    br->size_bits = size * 8;
    br->pos = 0;
}

static uint32_t br_read_bits(usm_bit_reader_t *br, int n)
{
    uint32_t val = 0;
    for (int i = 0; i < n && br->pos < br->size_bits; i++) {
        const size_t byte_off = br->pos / 8;
        const int bit_off = 7 - (int)(br->pos % 8);
        if (br->data[byte_off] & (1u << bit_off)) {
            val |= (1u << (n - 1 - i));
        }
        br->pos++;
    }
    return val;
}

static uint32_t br_read_ue(usm_bit_reader_t *br)
{
    int leading_zeros = 0;
    while (br->pos < br->size_bits && br_read_bits(br, 1) == 0) {
        leading_zeros++;
    }
    if (leading_zeros == 0) {
        return 0;
    }
    return (1u << leading_zeros) - 1 + br_read_bits(br, leading_zeros);
}

static int32_t br_read_se(usm_bit_reader_t *br)
{
    const uint32_t code = br_read_ue(br);
    if (code == 0) {
        return 0;
    }
    const uint32_t magnitude = (code + 1) / 2;
    return (code & 1) ? (int32_t)magnitude : -(int32_t)magnitude;
}

bool usm_h264_parse_sps_dimensions(const uint8_t *data, size_t size,
                                   uint32_t *width, uint32_t *height)
{
    if (data == NULL || size < 4 || width == NULL || height == NULL) {
        return false;
    }

    /* 找到 SPS NAL unit：跳过开头可能的 start code */
    const uint8_t *nal_data = data;
    size_t nal_size = size;

    /* 如果数据以 start code (0x00000001 或 0x000001) 开头，跳过它 */
    if (size >= 4 && data[0] == 0x00 && data[1] == 0x00) {
        if (data[2] == 0x01) {
            nal_data = data + 3;
            nal_size = size - 3;
        } else if (data[2] == 0x00 && data[3] == 0x01) {
            nal_data = data + 4;
            nal_size = size - 4;
        }
    }

    /* 验证 NAL unit type 为 SPS (7) */
    if (nal_size < 1 || (nal_data[0] & H264_NAL_TYPE_MASK) != H264_NAL_TYPE_SPS) {
        /* 尝试在数据中搜索 SPS start code */
        for (size_t i = 0; i + 4 < size; i++) {
            if (data[i] == 0x00 && data[i + 1] == 0x00) {
                size_t sc_len = 0;
                if (data[i + 2] == 0x01) {
                    sc_len = 3;
                } else if (data[i + 2] == 0x00 && data[i + 3] == 0x01) {
                    sc_len = 4;
                }
                if (sc_len > 0 && i + sc_len < size &&
                    (data[i + sc_len] & H264_NAL_TYPE_MASK) == H264_NAL_TYPE_SPS) {
                    nal_data = data + i + sc_len;
                    nal_size = size - i - sc_len;
                    break;
                }
            }
        }
        /* 如果还没找到 SPS，返回失败 */
        if ((nal_data[0] & H264_NAL_TYPE_MASK) != H264_NAL_TYPE_SPS) {
            return false;
        }
    }

    if (nal_size < 3) {
        return false;
    }

    usm_bit_reader_t br;
    br_init(&br, nal_data, nal_size);

    /* skip: forbidden(1) + nal_ref_idc(2) + nal_unit_type(5) = 8 bits */
    br_read_bits(&br, 8);
    /* profile_idc(8) + constraint_flags(8) + level_idc(8) */
    const uint32_t profile_idc = br_read_bits(&br, 8);
    br_read_bits(&br, 16); /* constraint_set flags + reserved + level_idc */
    /* seq_parameter_set_id (ue) */
    br_read_ue(&br);

    /* High/High10/High422/High444 等 profile 在 seq_parameter_set_id 之后
     * 还有 chroma_format_idc 等额外字段，必须跳过，否则后面读到的
     * 宽高位置全错（这是 High profile H.264 花屏/尺寸错误的根因）。 */
    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc == 44  || profile_idc == 83  ||
        profile_idc == 86  || profile_idc == 118 || profile_idc == 128 ||
        profile_idc == 138 || profile_idc == 139 || profile_idc == 134 ||
        profile_idc == 135) {
        const uint32_t chroma_format_idc = br_read_ue(&br);
        if (chroma_format_idc == 3) {
            br_read_bits(&br, 1); /* separate_colour_plane_flag */
        }
        br_read_ue(&br); /* bit_depth_luma_minus8 */
        br_read_ue(&br); /* bit_depth_chroma_minus8 */
        br_read_bits(&br, 1); /* qpprime_y_zero_transform_bypass_flag */
        const uint32_t seq_scaling_matrix_present = br_read_bits(&br, 1);
        if (seq_scaling_matrix_present) {
            const int lists = (chroma_format_idc != 3) ? 8 : 12;
            for (int i = 0; i < lists; i++) {
                if (br_read_bits(&br, 1)) { /* seq_scaling_list_present_flag */
                    const int size = (i < 6) ? 16 : 64;
                    int last_scale = 8, next_scale = 8;
                    for (int j = 0; j < size; j++) {
                        if (next_scale != 0) {
                            const int delta = (int)br_read_se(&br);
                            next_scale = (last_scale + delta + 256) % 256;
                        }
                        last_scale = (next_scale == 0) ? last_scale : next_scale;
                    }
                }
            }
        }
    }

    /* log2_max_frame_num_minus4 (ue) */
    br_read_ue(&br);
    /* pic_order_cnt_type (ue) */
    const uint32_t poc_type = br_read_ue(&br);
    if (poc_type == 0) {
        br_read_ue(&br); /* log2_max_pic_order_cnt_lsb_minus4 */
    } else if (poc_type == 1) {
        br_read_bits(&br, 1); /* delta_pic_order_always_zero_flag */
        br_read_se(&br);      /* offset_for_non_ref_pic */
        br_read_se(&br);      /* offset_for_top_to_bottom_field */
        const uint32_t n = br_read_ue(&br);
        for (uint32_t i = 0; i < n; i++) {
            br_read_se(&br);
        }
    }
    /* max_num_ref_frames (ue) */
    br_read_ue(&br);
    /* gaps_in_frame_num_value_allowed_flag (1) */
    br_read_bits(&br, 1);

    const uint32_t pic_width_in_mbs = br_read_ue(&br) + 1;
    const uint32_t pic_height_in_map_units = br_read_ue(&br) + 1;

    if (pic_width_in_mbs == 0 || pic_height_in_map_units == 0 ||
        pic_width_in_mbs > 512 || pic_height_in_map_units > 512) {
        return false;
    }

    const uint32_t frame_mbs_only = br_read_bits(&br, 1);

    *width = pic_width_in_mbs * 16;
    *height = (2 - frame_mbs_only) * pic_height_in_map_units * 16;
    return true;
}

/* ---- 提取 H.264 extradata (SPS + PPS) ---- */

static bool copy_nal_to_buffer(uint8_t **dst, size_t *dst_size,
                               const uint8_t *nal_start, size_t nal_len)
{
    /* nal_start 指向 start code，nal_len 包含 start code + NAL data */
    const size_t new_size = *dst_size + nal_len;
    uint8_t *new_buf = realloc(*dst, new_size);
    if (new_buf == NULL) {
        return false;
    }
    memcpy(new_buf + *dst_size, nal_start, nal_len);
    *dst = new_buf;
    *dst_size = new_size;
    return true;
}

uint8_t *usm_h264_extract_extradata(const uint8_t *data, size_t size,
                                    size_t *out_size)
{
    if (out_size == NULL) {
        return NULL;
    }
    *out_size = 0;
    if (data == NULL || size < 5) {
        return NULL;
    }

    uint8_t *extradata = NULL;
    size_t extradata_size = 0;
    bool have_sps = false, have_pps = false;

    size_t offset = 0;
    while (offset + 3 < size) {
        const uint8_t *sc = next_start_code(data + offset, size - offset);
        if (sc == NULL) {
            break;
        }
        const size_t sc_len = start_code_len(sc);
        const size_t nal_offset = (size_t)(sc - data);
        if (nal_offset + sc_len >= size) {
            break;
        }
        const uint8_t nal_type = data[nal_offset + sc_len] & H264_NAL_TYPE_MASK;

        if (nal_type == H264_NAL_TYPE_SPS || nal_type == H264_NAL_TYPE_PPS) {
            /* 找到下一个 start code 以确定 NAL unit 边界 */
            const uint8_t *next_sc = next_start_code(
                data + nal_offset + sc_len, size - nal_offset - sc_len);
            size_t nal_len;
            if (next_sc != NULL) {
                nal_len = (size_t)(next_sc - sc);
            } else {
                nal_len = size - nal_offset;
            }
            if (!copy_nal_to_buffer(&extradata, &extradata_size, sc, nal_len)) {
                free(extradata);
                *out_size = 0;
                return NULL;
            }
            if (nal_type == H264_NAL_TYPE_SPS) {
                have_sps = true;
            } else {
                have_pps = true;
            }
            if (have_sps && have_pps) {
                break;
            }
            if (next_sc == NULL) {
                break;
            }
            offset = (size_t)(next_sc - data) + start_code_len(next_sc);
        } else if (nal_type >= 1 && nal_type <= 5) {
            /* 遇到 slice NAL，说明 SPS/PPS 已经过去了 */
            break;
        } else {
            offset = nal_offset + sc_len;
        }
    }

    if (!have_sps || extradata_size == 0) {
        free(extradata);
        *out_size = 0;
        return NULL;
    }
    *out_size = extradata_size;
    return extradata;
}
