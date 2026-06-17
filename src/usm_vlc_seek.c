#include "usm_vlc_demux.h"

#include <vlc_es_out.h>
#include <vlc_stream.h>

typedef struct usm_seek_target {
    uint64_t offset;
    vlc_tick_t time;
    bool found;
} usm_seek_target_t;

static vlc_tick_t frame_time_to_tick(const usm_video_track_t *track,
                                     uint64_t timestamp)
{
    return VLC_TICK_FROM_SEC((int64_t)timestamp * track->ivf.frame_rate_den) /
           track->ivf.frame_rate_num;
}

/* 判断该 video chunk 是否为关键帧；若是，计算其媒体时间。
 * 非 IVF 流用 chunk 头的 frame_time/frame_rate，IVF 流用帧自带时间戳。
 * 只针对主轨道（@SFV）做关键帧寻址，alpha 轨道随主轨道时间线播放。 */
static bool payload_keyframe_time(demux_t *demux, const usm_chunk_header_t *chunk,
                                  block_t *payload, vlc_tick_t *time)
{
    demux_sys_t *sys = demux->p_sys;
    const usm_video_track_t *track = sys->primary_track;
    if (track == NULL) {
        return false;
    }
    const uint8_t *frame_data = NULL;
    size_t frame_size = 0;
    uint64_t timestamp = 0;
    bool have_ivf_ts = true;
    if (!usm_ivf_parse_payload_frame(payload->p_buffer, payload->i_buffer,
                                     &frame_data, &frame_size, &timestamp)) {
        /* 非 IVF：把整个 payload 当帧 */
        frame_data = payload->p_buffer;
        frame_size = payload->i_buffer;
        have_ivf_ts = false;
    }
    if (!usm_video_is_keyframe(track->codec, frame_data, frame_size)) {
        return false;
    }

    if (track->use_chunk_timing && chunk != NULL && chunk->frame_rate > 0) {
        *time = VLC_TICK_FROM_SEC((int64_t)chunk->frame_time) / chunk->frame_rate;
    } else if (have_ivf_ts) {
        *time = frame_time_to_tick(track, timestamp);
    } else {
        *time = 0;
    }
    return true;
}

static bool find_seek_target(demux_t *demux, vlc_tick_t target_time,
                             usm_seek_target_t *target)
{
    demux_sys_t *sys = demux->p_sys;
    const usm_video_track_t *track = sys->primary_track;
    if (track == NULL ||
        vlc_stream_Seek(demux->s, sys->first_payload_offset) != VLC_SUCCESS) {
        return false;
    }

    target->offset = sys->first_payload_offset;
    target->time = 0;
    target->found = false;

    uint64_t frame_index = 0;

    while (true) {
        const uint64_t chunk_offset = vlc_stream_Tell(demux->s);
        usm_chunk_header_t chunk;
        block_t *payload = NULL;
        if (!usm_vlc_read_next_payload(demux, &chunk, &payload)) {
            break;
        }

        /* 只在主轨道（@SFV）上寻找关键帧定位点。 */
        if (usm_vlc_chunk_is_video(&chunk) &&
            chunk.kind == track->kind && chunk.channel == track->channel &&
            payload->i_buffer > 0) {
            vlc_tick_t time = 0;
            if (payload_keyframe_time(demux, &chunk, payload, &time)) {
                /* 非 IVF 且无 chunk 时基时回退到帧索引推算时间 */
                if (time == 0 && !track->use_chunk_timing && frame_index > 0) {
                    time = track->frame_duration * (vlc_tick_t)frame_index;
                }
                if (time > target_time && target->found) {
                    block_Release(payload);
                    break;
                }
                target->offset = chunk_offset;
                target->time = time;
                target->found = true;
                if (time >= target_time) {
                    block_Release(payload);
                    break;
                }
            }
            frame_index++;
        }
        block_Release(payload);
    }

    return target->found;
}

int usm_vlc_seek(demux_t *demux, vlc_tick_t target_time)
{
    demux_sys_t *sys = demux->p_sys;
    if (target_time < 0) {
        target_time = 0;
    }
    if (sys->length > 0 && target_time > sys->length) {
        target_time = sys->length;
    }

    usm_seek_target_t target;
    if (!find_seek_target(demux, target_time, &target)) {
        return VLC_EGENERIC;
    }
    if (vlc_stream_Seek(demux->s, target.offset) != VLC_SUCCESS) {
        return VLC_EGENERIC;
    }

    if (sys->pending_payload != NULL) {
        block_Release(sys->pending_payload);
        sys->pending_payload = NULL;
    }
    sys->current_time = target.time;
    for (size_t i = 0; i < sys->track_count; i++) {
        sys->tracks[i].frames_sent = 0;
    }
    es_out_Control(demux->out, ES_OUT_RESET_PCR);
    return VLC_SUCCESS;
}
