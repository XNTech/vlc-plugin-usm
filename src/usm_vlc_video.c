#include "usm_vlc_demux.h"

#include <vlc_es_out.h>
#include <vlc_stream.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>

#include "usm_h264.h"
#include "usm_mpeg.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static bool payload_needs_decrypt(size_t payload_size)
{
    return payload_size >= 0x240;
}

/* ---- 密钥探测 ---- */

bool usm_vlc_init_key_probes(demux_t *demux)
{
    /* 密钥探测器延迟到编解码器检测后再初始化（见 usm_vlc_add_track）。
     * 此函数保留以确保调用者兼容。 */
    (void)demux;
    return true;
}

void usm_vlc_destroy_key_probes(demux_t *demux)
{
    demux_sys_t *sys = demux->p_sys;
    if (sys == NULL) {
        return;
    }
    for (size_t i = 0; i < USM_MAX_KEYS; i++) {
        if (sys->vp9_probes[i].ready) {
            vpx_codec_destroy(&sys->vp9_probes[i].ctx);
            sys->vp9_probes[i].ready = false;
        }
    }
}

static bool probe_decode_vp9(vpx_codec_ctx_t *probe,
                             const uint8_t *frame_data, size_t frame_size)
{
    return vpx_codec_decode(probe, frame_data, (unsigned int)frame_size,
                            NULL, 0) == VPX_CODEC_OK;
}

static bool probe_validate_generic(usm_video_codec_t codec,
                                   const uint8_t *frame_data, size_t frame_size)
{
    return usm_video_frame_looks_valid(codec, frame_data, frame_size);
}

static bool decrypted_trial_decodes(demux_t *demux, size_t key_index,
                                    block_t *payload,
                                    const usm_decryption_keys_t *keys)
{
    demux_sys_t *sys = demux->p_sys;
    const usm_video_codec_t codec =
        sys->primary_track ? sys->primary_track->codec : USM_VIDEO_CODEC_UNKNOWN;
    uint8_t *trial = malloc(payload->i_buffer);
    if (trial == NULL) {
        return false;
    }
    memcpy(trial, payload->p_buffer, payload->i_buffer);
    usm_decrypt_video(trial, payload->i_buffer, keys);

    const uint8_t *frame_data = NULL;
    size_t frame_size = 0;
    uint64_t timestamp = 0;
    bool ok = false;

    if (!usm_ivf_parse_payload_frame(trial, payload->i_buffer, &frame_data,
                                     &frame_size, &timestamp)) {
        /* 非 IVF 容器：把整个 payload 当作帧数据 */
        frame_data = trial;
        frame_size = payload->i_buffer;
    }

    if (codec == USM_VIDEO_CODEC_VP9) {
        ok = probe_decode_vp9(&sys->vp9_probes[key_index].ctx,
                              frame_data, frame_size);
    } else {
        ok = probe_validate_generic(codec, frame_data, frame_size);
    }
    free(trial);
    return ok;
}

static bool select_matching_key(demux_t *demux, block_t *payload)
{
    demux_sys_t *sys = demux->p_sys;
    const usm_video_codec_t codec =
        sys->primary_track ? sys->primary_track->codec : USM_VIDEO_CODEC_UNKNOWN;
    if (sys->keys.count == 0) {
        sys->key_selected = true;
        sys->needs_video_decrypt = false;
        return true;
    }

    for (size_t i = 0; i < sys->keys.count; i++) {
        usm_decryption_keys_t candidate;
        usm_generate_keys(sys->keys.values[i], &candidate);

        bool probe_ok = false;
        if (codec == USM_VIDEO_CODEC_VP9) {
            probe_ok = sys->vp9_probes[i].ready;
        } else {
            /* 非 VP9：无需预先初始化解码器，直接试 */
            probe_ok = true;
        }

        if (probe_ok &&
            decrypted_trial_decodes(demux, i, payload, &candidate)) {
            sys->active_keys = candidate;
            sys->key_selected = true;
            sys->needs_video_decrypt = true;
            msg_Info(demux, "selected USM key 0x%016" PRIx64,
                     sys->keys.values[i]);
            usm_vlc_destroy_key_probes(demux);
            return true;
        }
    }

    msg_Err(demux, "no configured USM key decoded the video stream");
    return false;
}

/* ---- 视频格式初始化 ---- */

static vlc_fourcc_t codec_to_vlc_fourcc(usm_video_codec_t codec)
{
    switch (codec) {
    case USM_VIDEO_CODEC_VP9:   return VLC_CODEC_VP9;
    case USM_VIDEO_CODEC_H264:  return VLC_CODEC_H264;
    case USM_VIDEO_CODEC_MPEG1: return VLC_CODEC_MPGV;
    default:                    return 0;
    }
}

static bool parse_raw_stream_dimensions(usm_video_codec_t codec,
                                        const uint8_t *data, size_t size,
                                        uint32_t *width, uint32_t *height,
                                        uint32_t *fps_num, uint32_t *fps_den)
{
    switch (codec) {
    case USM_VIDEO_CODEC_H264:
        return usm_h264_parse_sps_dimensions(data, size, width, height);
    case USM_VIDEO_CODEC_MPEG1:
        return usm_mpeg_parse_seq_dimensions(data, size, width, height,
                                             fps_num, fps_den);
    default:
        return false;
    }
}

bool usm_vlc_chunk_is_video(const usm_chunk_header_t *chunk)
{
    if (chunk == NULL) {
        return false;
    }
    return (chunk->kind == USM_CHUNK_VIDEO || chunk->kind == USM_CHUNK_ALPHA) &&
           chunk->payload_type == USM_STREAM_PAYLOAD;
}

usm_video_track_t *usm_vlc_find_track(demux_t *demux,
                                      const usm_chunk_header_t *chunk)
{
    demux_sys_t *sys = demux->p_sys;
    if (chunk == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sys->track_count; i++) {
        usm_video_track_t *t = &sys->tracks[i];
        if (t->active && t->kind == chunk->kind && t->channel == chunk->channel) {
            return t;
        }
    }
    return NULL;
}

/* 计算某条轨道的总时长。优先用 IVF 帧数；否则扫描整个文件取该轨道最后一帧的
 * frame_time。只读 chunk 头、跳过 payload，速度可接受。 */
static void compute_track_length(demux_t *demux, usm_video_track_t *track,
                                 const usm_chunk_header_t *chunk,
                                 block_t *payload, uint32_t frame_count)
{
    demux_sys_t *sys = demux->p_sys;

    if (frame_count > 0) {
        sys->length = track->frame_duration * frame_count;
        return;
    }
    if (track->use_chunk_timing) {
        const uint64_t saved = vlc_stream_Tell(demux->s);
        uint32_t last_frame_time = chunk->frame_time;
        if (vlc_stream_Seek(demux->s, sys->first_payload_offset) == VLC_SUCCESS) {
            while (true) {
                usm_chunk_header_t scan;
                block_t *scan_payload = NULL;
                if (!usm_vlc_read_next_payload(demux, &scan, &scan_payload)) {
                    break;
                }
                /* 只统计该轨道（同 kind + channel）的帧 */
                if (usm_vlc_chunk_is_video(&scan) &&
                    scan.kind == chunk->kind &&
                    scan.channel == chunk->channel) {
                    if (scan.frame_time > last_frame_time) {
                        last_frame_time = scan.frame_time;
                    }
                }
                block_Release(scan_payload);
            }
        }
        sys->length =
            VLC_TICK_FROM_SEC((int64_t)last_frame_time) / chunk->frame_rate +
            track->frame_duration;
        msg_Info(demux, "computed length from chunk timing: last frame_time=%u "
                 "frame_rate=%u", last_frame_time, chunk->frame_rate);
        if (vlc_stream_Seek(demux->s, saved) != VLC_SUCCESS) {
            msg_Err(demux, "could not restore stream position after length scan");
        }
        return;
    }
    /* 兜底：根据文件大小估算总帧数 */
    uint64_t stream_size = 0;
    if (vlc_stream_GetSize(demux->s, &stream_size) == VLC_SUCCESS &&
        stream_size > sys->first_payload_offset &&
        payload->i_buffer > USM_CHUNK_HEADER_SIZE) {
        const uint64_t remaining = stream_size - sys->first_payload_offset;
        const uint64_t avg_chunk = USM_CHUNK_HEADER_SIZE + payload->i_buffer;
        const uint64_t est_frames = remaining / avg_chunk;
        if (est_frames > 0 && est_frames < UINT32_MAX) {
            sys->length = track->frame_duration * (vlc_tick_t)est_frames;
            msg_Info(demux, "estimated %" PRIu64 " frames from file size",
                     est_frames);
        }
    }
}

usm_video_track_t *usm_vlc_add_track(demux_t *demux,
                                     const usm_chunk_header_t *chunk,
                                     block_t *payload)
{
    demux_sys_t *sys = demux->p_sys;

    if (sys->track_count >= USM_MAX_VIDEO_TRACKS) {
        msg_Warn(demux, "too many video tracks, ignoring extra channel");
        return NULL;
    }

    usm_video_track_t *track = &sys->tracks[sys->track_count];
    memset(track, 0, sizeof(*track));
    track->kind = chunk->kind;
    track->channel = chunk->channel;
    /* 第一条建立的 @SFV 轨道作为主轨道，驱动全局进度/时长。 */
    track->is_primary = (sys->primary_track == NULL &&
                         chunk->kind == USM_CHUNK_VIDEO);

    /* 1. 检测编解码器 */
    track->codec = usm_ivf_detect_codec(payload->p_buffer, payload->i_buffer);
    if (track->codec == USM_VIDEO_CODEC_UNKNOWN) {
        msg_Err(demux, "unknown video codec in USM stream (kind=%d ch=%u)",
                (int)chunk->kind, chunk->channel);
        return NULL;
    }
    msg_Info(demux, "track kind=%s ch=%u codec=%s",
             chunk->kind == USM_CHUNK_ALPHA ? "@ALP" : "@SFV",
             chunk->channel, usm_video_codec_name(track->codec));

    /* 2. 解析 IVF 头（如果有）或从裸流提取参数 */
    uint32_t width = 0, height = 0;
    uint32_t fps_num = 30, fps_den = 1;
    uint32_t frame_count = 0;
    bool have_ivf = false;
    uint8_t *h264_extradata = NULL;
    size_t h264_extradata_size = 0;

    if (usm_ivf_parse_header(payload->p_buffer, payload->i_buffer, &track->ivf)) {
        have_ivf = true;
        width = track->ivf.width;
        height = track->ivf.height;
        fps_num = track->ivf.frame_rate_num;
        fps_den = track->ivf.frame_rate_den;
        frame_count = track->ivf.frame_count;
    } else {
        msg_Info(demux, "no IVF header, parsing raw bitstream");
        if (!parse_raw_stream_dimensions(track->codec,
                                         payload->p_buffer, payload->i_buffer,
                                         &width, &height, &fps_num, &fps_den)) {
            msg_Err(demux, "could not determine video dimensions for %s",
                    usm_video_codec_name(track->codec));
            width = 1920;
            height = 1080;
        }
        track->ivf.width = width;
        track->ivf.height = height;
        track->ivf.frame_rate_num = fps_num;
        track->ivf.frame_rate_den = fps_den;
        track->ivf.frame_count = 0;
        track->ivf.codec = track->codec;
    }

    /* 3. 创建视频 ES */
    const vlc_fourcc_t fourcc = codec_to_vlc_fourcc(track->codec);
    if (fourcc == 0) {
        msg_Err(demux, "unsupported video codec for VLC ES");
        return NULL;
    }

    es_format_t format;
    es_format_Init(&format, VIDEO_ES, fourcc);
    format.video.i_width = width;
    format.video.i_height = height;
    format.video.i_visible_width = width;
    format.video.i_visible_height = height;
    format.video.i_frame_rate = fps_num;
    format.video.i_frame_rate_base = fps_den;
    format.b_packetized = true;

    /* 给轨道一个可读的描述，VLC 轨道菜单里显示为“视频 / Alpha” */
    if (chunk->kind == USM_CHUNK_ALPHA) {
        format.psz_description = strdup("Alpha (USM @ALP)");
    } else {
        format.psz_description = strdup("Video (USM @SFV)");
    }
    /* 多轨道时给每条轨道一个稳定的组号/优先级：主视频默认被选中 */
    format.i_priority = track->is_primary ? ES_PRIORITY_SELECTABLE_MIN + 1
                                          : ES_PRIORITY_SELECTABLE_MIN;

    /* H.264 与 MPEG-1/2 都是裸 Annex B / 裸 ES，需要 VLC 自带的 packetizer
     * 来切分访问单元并补全时序信息。只有 VP9（IVF 封装）可直接标记为已打包。 */
    if (track->codec == USM_VIDEO_CODEC_MPEG1 ||
        track->codec == USM_VIDEO_CODEC_H264) {
        format.b_packetized = false;
    }

    /* 为 H.264 提取 SPS+PPS extradata */
    if (track->codec == USM_VIDEO_CODEC_H264) {
        const uint8_t *h264_data = payload->p_buffer;
        size_t h264_size = payload->i_buffer;
        if (have_ivf && h264_size > 0x20) {
            h264_data += 0x20;
            h264_size -= 0x20;
        }
        h264_extradata = usm_h264_extract_extradata(h264_data, h264_size,
                                                    &h264_extradata_size);
        if (h264_extradata != NULL && h264_extradata_size > 0) {
            format.i_extra = h264_extradata_size;
            format.p_extra = h264_extradata;
            msg_Info(demux, "extracted H.264 extradata (%zu bytes)",
                     h264_extradata_size);
        }
    }

    track->es = es_out_Add(demux->out, &format);
    es_format_Clean(&format);
    if (track->es == NULL) {
        free(h264_extradata);
        return NULL;
    }

    /* 4. 时基参数 */
    track->frame_duration = VLC_TICK_FROM_SEC(fps_den) / fps_num;
    track->use_chunk_timing =
        !have_ivf && chunk != NULL && chunk->frame_rate > 0;
    if (track->use_chunk_timing) {
        track->chunk_frame_rate = chunk->frame_rate;
    }

    track->active = true;
    sys->track_count++;
    if (track->is_primary) {
        sys->primary_track = track;
    }

    /* 5. 仅主轨道驱动全局时长；并为 VP9 初始化 libvpx 密钥探测器 */
    if (track->is_primary) {
        compute_track_length(demux, track, chunk, payload, frame_count);

        if (track->codec == USM_VIDEO_CODEC_VP9) {
            for (size_t i = 0; i < sys->keys.count; i++) {
                if (vpx_codec_dec_init(&sys->vp9_probes[i].ctx,
                                       vpx_codec_vp9_dx(), NULL, 0) !=
                    VPX_CODEC_OK) {
                    msg_Err(demux, "could not initialize VP9 key probe");
                    usm_vlc_destroy_key_probes(demux);
                    es_out_Del(demux->out, track->es);
                    track->es = NULL;
                    track->active = false;
                    sys->track_count--;
                    sys->primary_track = NULL;
                    return NULL;
                }
                sys->vp9_probes[i].ready = true;
            }
        }
    }

    sys->have_video_format = true;
    return track;
}

/* ---- 帧解密与发送 ---- */

static bool prepare_payload_for_video(demux_t *demux, block_t *payload,
                                      bool encrypted)
{
    demux_sys_t *sys = demux->p_sys;
    if (!encrypted) {
        return true;
    }
    if (!sys->key_selected && !select_matching_key(demux, payload)) {
        return false;
    }
    if (sys->needs_video_decrypt) {
        usm_decrypt_video(payload->p_buffer, payload->i_buffer, &sys->active_keys);
    }
    return true;
}

static void advance_vp9_key_probes(demux_t *demux,
                                   const uint8_t *frame_data, size_t frame_size)
{
    demux_sys_t *sys = demux->p_sys;
    const usm_video_codec_t codec =
        sys->primary_track ? sys->primary_track->codec : USM_VIDEO_CODEC_UNKNOWN;
    if (codec != USM_VIDEO_CODEC_VP9 || sys->key_selected) {
        return;
    }
    for (size_t i = 0; i < sys->keys.count; i++) {
        if (sys->vp9_probes[i].ready &&
            !probe_decode_vp9(&sys->vp9_probes[i].ctx, frame_data, frame_size)) {
            vpx_codec_destroy(&sys->vp9_probes[i].ctx);
            sys->vp9_probes[i].ready = false;
        }
    }
}

static void advance_key_probes(demux_t *demux,
                               const uint8_t *frame_data, size_t frame_size)
{
    demux_sys_t *sys = demux->p_sys;
    const usm_video_codec_t codec =
        sys->primary_track ? sys->primary_track->codec : USM_VIDEO_CODEC_UNKNOWN;
    if (sys->key_selected) {
        return;
    }
    if (codec == USM_VIDEO_CODEC_VP9) {
        advance_vp9_key_probes(demux, frame_data, frame_size);
    }
    /* 对于 H.264 / MPEG-1，密钥选择在第一次加密 payload 时一次性完成 */
}

int usm_vlc_send_video_frame(demux_t *demux, const usm_chunk_header_t *chunk,
                             block_t *payload)
{
    demux_sys_t *sys = demux->p_sys;

    usm_video_track_t *track = usm_vlc_find_track(demux, chunk);
    if (track == NULL) {
        /* 运行中首次遇到的新视频通道：动态建立一条轨道。 */
        track = usm_vlc_add_track(demux, chunk, payload);
        if (track == NULL) {
            /* 无法识别为视频，丢弃但不报错（继续解复用）。 */
            return VLC_DEMUXER_SUCCESS;
        }
    }

    /* 解密/选密钥只对主轨道（驱动 VP9 探测）有意义；alpha 复用同样的设置。 */
    const bool encrypted = payload_needs_decrypt(payload->i_buffer);
    if (track->is_primary) {
        if (!prepare_payload_for_video(demux, payload, encrypted)) {
            return VLC_DEMUXER_EGENERIC;
        }
    } else if (encrypted && sys->needs_video_decrypt) {
        usm_decrypt_video(payload->p_buffer, payload->i_buffer,
                          &sys->active_keys);
    }

    const uint8_t *frame_data = NULL;
    size_t frame_size = 0;
    uint64_t timestamp = 0;
    bool have_ivf_ts = true;

    if (!usm_ivf_parse_payload_frame(payload->p_buffer, payload->i_buffer,
                                     &frame_data, &frame_size, &timestamp)) {
        /* 非 IVF 容器：整个 payload 就是帧数据 */
        frame_data = payload->p_buffer;
        frame_size = payload->i_buffer;
        timestamp = track->frames_sent;
        have_ivf_ts = false;
    }

    if (track->is_primary && !encrypted) {
        advance_key_probes(demux, frame_data, frame_size);
    }

    block_t *frame = block_Alloc(frame_size);
    if (frame == NULL) {
        return VLC_DEMUXER_EGENERIC;
    }

    memcpy(frame->p_buffer, frame_data, frame_size);
    frame->i_buffer = frame_size;

    /* 时间戳来源：
     * 1. 非 IVF 流（H.264/MPEG）：用 chunk 头的 frame_time/frame_rate（显示时间）；
     * 2. IVF 流（VP9）：用 IVF 帧自带的 timestamp + IVF 帧率。 */
    vlc_tick_t media_time;
    if (track->use_chunk_timing && chunk != NULL && chunk->frame_rate > 0) {
        media_time =
            VLC_TICK_FROM_SEC((int64_t)chunk->frame_time) / chunk->frame_rate;
    } else if (have_ivf_ts) {
        media_time =
            VLC_TICK_FROM_SEC((int64_t)timestamp * track->ivf.frame_rate_den) /
            track->ivf.frame_rate_num;
    } else {
        media_time = track->frame_duration * (vlc_tick_t)timestamp;
    }

    /* 解码顺序时钟：帧按解码顺序到达，用已发帧数推进，单调递增。 */
    const vlc_tick_t decode_clock =
        VLC_TICK_0 + track->frame_duration * (vlc_tick_t)track->frames_sent;

    if (track->use_chunk_timing) {
        /* H.264 / MPEG-1 是裸 ES，含 B 帧。frame_time 是“显示时间”，帧按
         * 解码顺序传输。PTS 用显示时间，DTS 用解码顺序时钟（单调递增），
         * 让 packetizer / 解码器据此正确重排 B 帧，避免花屏。
         * （此前 DTS=INVALID 会让部分 packetizer 丢帧而黑屏/花屏。） */
        frame->i_pts = VLC_TICK_0 + media_time;
        frame->i_dts = decode_clock;
        frame->i_length = track->frame_duration;
    } else {
        /* VP9：IVF 已是完整帧、无 B 帧重排序，PTS=DTS 用媒体时间即可。 */
        frame->i_pts = VLC_TICK_0 + media_time;
        frame->i_dts = frame->i_pts;
        frame->i_length = track->frame_duration;
    }

    track->frames_sent++;

    /* 只有主轨道驱动全局进度条与 PCR（解复用时钟）。 */
    if (track->is_primary) {
        sys->current_time = media_time;
        es_out_SetPCR(demux->out, decode_clock);
    }

    es_out_Send(demux->out, track->es, frame);
    return VLC_DEMUXER_SUCCESS;
}
