#include "usm_vlc_compat.h"

#include <vlc_common.h>
#include <vlc_demux.h>
#include <vlc_plugin.h>
#include <vlc_stream.h>

#include "usm_vlc_demux.h"

#include <string.h>

#define USM_KEYS_TEXT N_("USM keys")
#define USM_KEYS_LONGTEXT N_("List of decimal or 0x-prefixed hexadecimal CRIWARE USM keys.")
#define USM_KEY_FILE_TEXT N_("USM key file")
#define USM_KEY_FILE_LONGTEXT N_("Text file containing decimal or 0x-prefixed hexadecimal CRIWARE USM keys.")

static int Open(vlc_object_t *object);
static void Close(vlc_object_t *object);
static int Demux(demux_t *demux);
static int Control(demux_t *demux, int query, va_list args);

vlc_module_begin()
    set_shortname("USM")
    set_category(CAT_INPUT)
    set_subcategory(SUBCAT_INPUT_DEMUX)
    set_description(N_("CRIWARE USM demuxer"))
    set_capability("demux", 80)
    add_shortcut("usm")
    add_string("usm-keys", "", USM_KEYS_TEXT, USM_KEYS_LONGTEXT, false)
    add_loadfile("usm-key-file", "", USM_KEY_FILE_TEXT, USM_KEY_FILE_LONGTEXT, false)
    set_callbacks(Open, Close)
vlc_module_end()

static int Open(vlc_object_t *object)
{
    demux_t *demux = (demux_t *)object;
    const uint8_t *peek = NULL;
    if (vlc_stream_Peek(demux->s, &peek, 4) < 4 || memcmp(peek, "CRID", 4) != 0) {
        return VLC_EGENERIC;
    }

    demux_sys_t *sys = calloc(1, sizeof(*sys));
    if (sys == NULL) {
        return VLC_ENOMEM;
    }
    demux->p_sys = sys;

    if (!usm_vlc_read_configured_keys(demux, &sys->keys)) {
        free(sys);
        return VLC_EGENERIC;
    }
    if (!usm_vlc_init_key_probes(demux)) {
        free(sys);
        return VLC_EGENERIC;
    }

    /* 预扫描：建立所有视频轨道（@SFV 主视频 + @ALP alpha 等），让 VLC 在播放
     * 开始前就知道有哪些视频轨道可切换。第一帧（主轨道）作为 pending 暂存，
     * 其余非主轨道的预读帧直接送出，避免丢失起始帧。 */
    while (true) {
        const uint64_t chunk_offset = vlc_stream_Tell(demux->s);
        usm_chunk_header_t chunk;
        block_t *payload = NULL;
        if (!usm_vlc_read_next_payload(demux, &chunk, &payload)) {
            break;
        }

        if (usm_vlc_chunk_is_video(&chunk) && payload->i_buffer > 0) {
            if (!sys->have_video_format) {
                /* 第一条视频 chunk 确定数据区起点。 */
                sys->first_payload_offset = chunk_offset;
            }

            usm_video_track_t *track = usm_vlc_find_track(demux, &chunk);
            if (track == NULL) {
                track = usm_vlc_add_track(demux, &chunk, payload);
                if (track == NULL) {
                    block_Release(payload);
                    continue;
                }
            }

            /* 主轨道的第一帧暂存，作为首个 Demux() 输出。 */
            if (track->is_primary && sys->pending_payload == NULL) {
                sys->pending_payload = payload;
                sys->pending_chunk = chunk;
                payload = NULL;
            }

            /* 一旦主轨道已建立且其首帧已暂存，就停止预扫描开始正常解复用。
             * 此时所有在主轨道首帧之前出现的视频通道都已注册为轨道。 */
            if (sys->primary_track != NULL && sys->pending_payload != NULL) {
                if (payload != NULL) {
                    block_Release(payload);
                }
                break;
            }
        }
        if (payload != NULL) {
            block_Release(payload);
        }
    }

    if (!sys->have_video_format || sys->primary_track == NULL) {
        usm_vlc_destroy_key_probes(demux);
        if (sys->pending_payload != NULL) {
            block_Release(sys->pending_payload);
        }
        free(sys);
        return VLC_EGENERIC;
    }

    /* 预扫描可能越过了主轨道首帧位置，回退到数据区起点以保证从头解复用。 */
    if (vlc_stream_Seek(demux->s, sys->first_payload_offset) != VLC_SUCCESS) {
        usm_vlc_destroy_key_probes(demux);
        if (sys->pending_payload != NULL) {
            block_Release(sys->pending_payload);
        }
        free(sys);
        return VLC_EGENERIC;
    }
    /* 已回到起点，pending 不再需要（Demux 会从头读）。 */
    if (sys->pending_payload != NULL) {
        block_Release(sys->pending_payload);
        sys->pending_payload = NULL;
    }

    demux->pf_demux = Demux;
    demux->pf_control = Control;
    return VLC_SUCCESS;
}

static void Close(vlc_object_t *object)
{
    demux_t *demux = (demux_t *)object;
    demux_sys_t *sys = demux->p_sys;
    if (sys == NULL) {
        return;
    }
    for (size_t i = 0; i < sys->track_count; i++) {
        if (sys->tracks[i].active && sys->tracks[i].es != NULL) {
            es_out_Del(demux->out, sys->tracks[i].es);
        }
    }
    if (sys->pending_payload != NULL) {
        block_Release(sys->pending_payload);
    }
    usm_vlc_destroy_key_probes(demux);
    free(sys);
}

static int Demux(demux_t *demux)
{
    demux_sys_t *sys = demux->p_sys;
    if (sys->pending_payload != NULL) {
        block_t *payload = sys->pending_payload;
        sys->pending_payload = NULL;
        const int result = usm_vlc_send_video_frame(demux, &sys->pending_chunk,
                                                     payload);
        block_Release(payload);
        return result;
    }

    while (true) {
        usm_chunk_header_t chunk;
        block_t *payload = NULL;
        if (!usm_vlc_read_next_payload(demux, &chunk, &payload)) {
            return VLC_DEMUXER_EOF;
        }

        if (usm_vlc_chunk_is_video(&chunk) && payload->i_buffer > 0) {
            const int result = usm_vlc_send_video_frame(demux, &chunk, payload);
            block_Release(payload);
            return result;
        }
        block_Release(payload);
    }
}

static int Control(demux_t *demux, int query, va_list args)
{
    demux_sys_t *sys = demux->p_sys;
    switch (query) {
    case DEMUX_CAN_SEEK:
    case DEMUX_CAN_PAUSE:
    case DEMUX_CAN_CONTROL_PACE:
        *va_arg(args, bool *) = true;
        return VLC_SUCCESS;
    case DEMUX_GET_TIME:
        *va_arg(args, int64_t *) = sys->current_time;
        return VLC_SUCCESS;
    case DEMUX_GET_LENGTH:
        *va_arg(args, int64_t *) = sys->length;
        return VLC_SUCCESS;
    case DEMUX_GET_POSITION:
        *va_arg(args, double *) = sys->length > 0
            ? (double)sys->current_time / (double)sys->length
            : 0.0;
        return VLC_SUCCESS;
    case DEMUX_SET_TIME: {
        const int64_t target_time = va_arg(args, int64_t);
        (void)va_arg(args, int);
        return usm_vlc_seek(demux, target_time);
    }
    case DEMUX_SET_POSITION: {
        double position = va_arg(args, double);
        (void)va_arg(args, int);
        if (position < 0.0) {
            position = 0.0;
        } else if (position > 1.0) {
            position = 1.0;
        }
        return usm_vlc_seek(demux, (vlc_tick_t)(position * (double)sys->length));
    }
    default:
        return demux_vaControlHelper(demux->s, 0, -1, 0, 1, query, args);
    }
}
