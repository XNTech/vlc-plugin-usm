#ifndef VLC_USM_VLC_DEMUX_H
#define VLC_USM_VLC_DEMUX_H

#include "usm_vlc_compat.h"

#include <vlc_common.h>
#include <vlc_demux.h>
#include <vlc_es.h>
#include <vlc_block.h>
#include <vpx/vpx_decoder.h>

#include "usm_chunk.h"
#include "usm_crypto.h"
#include "usm_ivf.h"
#include "usm_keys.h"
#include "usm_video_common.h"

/* VP9 专用密钥探测上下文（仅当 codec==VP9 时使用） */
typedef struct usm_vp9_probe {
    vpx_codec_ctx_t ctx;
    bool ready;
} usm_vp9_probe_t;

/* 一条视频轨道。USM 可能含多个视频通道：
 *   @SFV = 主视频（H.264 / MPEG-1 / VP9）
 *   @ALP = alpha 通道（通常是 MPEG-1），作为单独的视频轨道暴露给 VLC。
 * 轨道身份由 (kind, channel) 唯一确定。 */
typedef struct usm_video_track {
    bool active;                 /* 该槽位是否已被占用 */
    usm_chunk_kind_t kind;       /* USM_CHUNK_VIDEO 或 USM_CHUNK_ALPHA */
    uint8_t channel;             /* chunk 头里的通道号 */
    es_out_id_t *es;             /* 对应的 VLC ES */
    usm_video_codec_t codec;
    usm_ivf_header_t ivf;
    bool use_chunk_timing;       /* 用 chunk frame_time/frame_rate 作时基 */
    uint32_t chunk_frame_rate;
    vlc_tick_t frame_duration;
    uint64_t frames_sent;        /* 该轨已发送的帧数（解码顺序计时用） */
    bool is_primary;             /* 是否驱动全局进度/时长（第一条 @SFV 轨道） */
} usm_video_track_t;

enum {
    /* 最多支持的视频轨道数（主视频 + alpha + 余量）。 */
    USM_MAX_VIDEO_TRACKS = 8,
};

typedef struct demux_sys_t {
    /* 多视频轨道 */
    usm_video_track_t tracks[USM_MAX_VIDEO_TRACKS];
    size_t track_count;
    usm_video_track_t *primary_track;   /* 指向 tracks 中的主轨道 */

    usm_key_list_t keys;
    usm_decryption_keys_t active_keys;
    bool key_selected;
    bool needs_video_decrypt;
    bool have_video_format;             /* 是否已至少建立一条轨道 */
    /* 主轨道的待发 payload（Open 时预读的第一帧） */
    block_t *pending_payload;
    usm_chunk_header_t pending_chunk;
    /* VP9 专用密钥探测器（仅主轨道可能为 VP9） */
    usm_vp9_probe_t vp9_probes[USM_MAX_KEYS];

    /* 全局时间轴（由主轨道驱动，用于进度条 / 时长 / 拖动） */
    vlc_tick_t current_time;
    vlc_tick_t length;
    uint64_t first_payload_offset;
} demux_sys_t;

bool usm_vlc_read_configured_keys(demux_t *demux, usm_key_list_t *keys);
bool usm_vlc_read_next_payload(demux_t *demux, usm_chunk_header_t *chunk,
                               block_t **payload);
bool usm_vlc_init_key_probes(demux_t *demux);
void usm_vlc_destroy_key_probes(demux_t *demux);

/* 判断该 chunk 是否属于视频轨道（@SFV 主视频或 @ALP alpha）。 */
bool usm_vlc_chunk_is_video(const usm_chunk_header_t *chunk);

/* 查找与该 chunk 匹配的已存在视频轨道（按 kind+channel）。找不到返回 NULL。 */
usm_video_track_t *usm_vlc_find_track(demux_t *demux,
                                      const usm_chunk_header_t *chunk);

/* 为该 chunk 建立一条新视频轨道（创建 ES、检测编解码器、计算时基）。
 * 成功返回轨道指针，失败返回 NULL。 */
usm_video_track_t *usm_vlc_add_track(demux_t *demux,
                                     const usm_chunk_header_t *chunk,
                                     block_t *payload);

int usm_vlc_send_video_frame(demux_t *demux, const usm_chunk_header_t *chunk,
                             block_t *payload);
int usm_vlc_seek(demux_t *demux, vlc_tick_t target_time);

#endif
