/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "MuseVideoAvatar.hpp"

#include <cstring>

#include "esp_extractor_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "media_reader.h"

#define MVAV_TAG "MVAV"
#define ALIGN_UP(num, align) (((num) + ((align) - 1)) & ~((align) - 1))

namespace esp_brookesia::apps {

MuseVideoAvatar::MuseVideoAvatar() = default;

MuseVideoAvatar::~MuseVideoAvatar()
{
    end();
}

bool MuseVideoAvatar::begin()
{
    if (_begun) {
        return _frame_buf != nullptr;
    }
    _begun = true;
#ifdef CONFIG_CACHE_L2_CACHE_LINE_SIZE
    _cache_line = CONFIG_CACHE_L2_CACHE_LINE_SIZE;
#else
    _cache_line = 64;
#endif
    if (!_frame_buf) {
        const size_t out_bytes = ALIGN_UP((size_t)kOutPx * kOutPx * 2, _cache_line);
        _frame_buf = static_cast<uint8_t *>(heap_caps_aligned_alloc(
            _cache_line, out_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!_frame_buf) {
            ESP_LOGE(MVAV_TAG, "frame buffer alloc failed");
            return false;
        }
        memset(_frame_buf, 0, out_bytes);
        _dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        _dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        _dsc.header.w = kOutPx;
        _dsc.header.h = kOutPx;
        _dsc.header.stride = kOutPx * sizeof(uint16_t);
        _dsc.data = _frame_buf;
        _dsc.data_size = (size_t)kOutPx * kOutPx * 2;
    }
    if (!_ppa) {
        ppa_client_config_t cfg = {.oper_type = PPA_OPERATION_SRM};
        if (ppa_register_client(&cfg, &_ppa) != ESP_OK) {
            ESP_LOGW(MVAV_TAG, "PPA SRM unavailable; software upscale");
            _ppa = nullptr;
        }
    }
    return initDecoder();
}

void MuseVideoAvatar::end()
{
    closeClip();
    if (_ppa) {
        ppa_unregister_client(_ppa);
        _ppa = nullptr;
    }
    if (_hw_jpeg) {
        jpeg_del_decoder_engine(_hw_jpeg);
        _hw_jpeg = nullptr;
    }
    if (_sw_jpeg) {
        jpeg_dec_close(_sw_jpeg);
        _sw_jpeg = nullptr;
    }
    heap_caps_free(_hw_buf);
    _hw_buf = nullptr;
    _hw_buf_size = 0;
    heap_caps_free(_sw_buf);
    _sw_buf = nullptr;
    _sw_buf_size = 0;
    heap_caps_free(_frame_buf);
    _frame_buf = nullptr;
    _dsc.data = nullptr;
    _clip[0] = '\0';
    _begun = false;
}

bool MuseVideoAvatar::initDecoder()
{
    if (_hw_jpeg == nullptr) {
        const jpeg_decode_engine_cfg_t engine_config = {.intr_priority = 0, .timeout_ms = 200};
        if (jpeg_new_decoder_engine(&engine_config, &_hw_jpeg) != ESP_OK) {
            ESP_LOGW(MVAV_TAG, "HW JPEG decoder unavailable; software only");
            _hw_jpeg = nullptr;
        }
    }
    if (_sw_jpeg == nullptr) {
        jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
        config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        if (jpeg_dec_open(&config, &_sw_jpeg) != JPEG_ERR_OK) {
            ESP_LOGE(MVAV_TAG, "software JPEG decoder open failed");
            return false;
        }
    }
    return true;
}

bool MuseVideoAvatar::selectClip(const char *clip)
{
    if (!clip || clip[0] == '\0') {
        return false;
    }
    if (strcmp(_clip, clip) == 0 && _reader != nullptr) {
        return true;   /* already playing this clip */
    }
    if (!begin()) {
        return false;
    }
    if (!openClip(clip)) {
        return false;
    }
    snprintf(_clip, sizeof(_clip), "%s", clip);
    _next_frame_us = esp_timer_get_time();
    _loops = 0;   /* a new clip starts its first loop */
    return true;
}

bool MuseVideoAvatar::openClip(const char *clip)
{
    closeClip();
    char path[64];
    snprintf(path, sizeof(path), "%s/%s.avi", kClipDir, clip);
    media_file_t *file = nullptr;
    media_reader_t *reader = nullptr;
    if (media_file_open(path, &file) != ESP_OK) {
        ESP_LOGW(MVAV_TAG, "cannot open clip %s", path);
        return false;
    }
    if (media_reader_open(file, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, kPoolBytes, &reader) != ESP_OK) {
        ESP_LOGW(MVAV_TAG, "no video stream in %s", path);
        media_file_close(file);
        return false;
    }
    const esp_extractor_stream_info_t *info = media_reader_info(reader);
    if (!info || info->video_info.format != ESP_EXTRACTOR_VIDEO_FORMAT_MJPEG) {
        ESP_LOGW(MVAV_TAG, "clip %s is not MJPEG", path);
        media_reader_close(reader);
        media_file_close(file);
        return false;
    }
    if (info->video_info.fps) {
        _frame_ms = 1000 / info->video_info.fps;
        if (_frame_ms == 0) {
            _frame_ms = 41;
        }
    }
    ESP_LOGI(MVAV_TAG, "playing %s (%ux%u, %lu fps)", path,
             info->video_info.width, info->video_info.height,
             (unsigned long)(info->video_info.fps ? info->video_info.fps : 24));
    _file = file;
    _reader = reader;
    return true;
}

void MuseVideoAvatar::closeClip()
{
    if (_reader) {
        media_reader_close(_reader);
        _reader = nullptr;
    }
    if (_file) {
        media_file_close(_file);
        _file = nullptr;
    }
}

void MuseVideoAvatar::stop()
{
    closeClip();
    _clip[0] = '\0';
}

bool MuseVideoAvatar::tick()
{
    if (!_reader || !_frame_buf) {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    const int64_t frame_us = (int64_t)_frame_ms * 1000;
    if (now < _next_frame_us) {
        return false;   /* not time for the next frame yet */
    }
    if (now - _next_frame_us > 2 * frame_us) {
        _next_frame_us = now;   /* fell behind: drop and resync */
    }
    if (_stat_frames == 0) {
        _stat_window_us = now;   /* start of a new stats window */
    }
    esp_extractor_frame_info_t frame = {};
    int64_t t0 = esp_timer_get_time();
    esp_err_t r = media_reader_read(_reader, &frame);
    _stat_read_us += (uint64_t)(esp_timer_get_time() - t0);
    if (r != ESP_OK) {
        /* End of clip: reopen the same clip so it loops seamlessly. */
        char clip[sizeof(_clip)];
        snprintf(clip, sizeof(clip), "%s", _clip);
        if (!openClip(clip)) {
            return false;
        }
        _loops++;   /* one full loop of the clip completed */
        t0 = esp_timer_get_time();
        if (media_reader_read(_reader, &frame) != ESP_OK) {
            return false;
        }
        _stat_read_us += (uint64_t)(esp_timer_get_time() - t0);
    }
    const bool ok = decodeFrame(frame.frame_buffer, frame.frame_size);
    media_reader_release(_reader, &frame);
    _next_frame_us += frame_us;
    if (ok) {
        if (++_stat_frames >= kStatFrames) {
            logPerf();
        }
    }
    return ok;
}

/*
 * Decode one MJPEG frame into _frame_buf. The HW decoder returns rows at
 * the MCU-aligned stride (240 px for a 232 px frame, 480 px for a 466 px
 * frame, 464 px for a 464 px frame); copying that buffer flat into a
 * tightly-packed image shears every row (the spike's Mode B corruption).
 * Copy row by row from the decoder's stride instead. A 466x466 frame is
 * copied 1:1 with the PPA SRM at scale 1.0 (CPU memcpy fallback); a
 * 464x464 frame is copied 1:1 centred into the 466x466 buffer (PPA at
 * scale 1.0 with the output block offset, CPU fallback); a 232x232
 * frame is upscaled to 466x466 with the PPA.
 *
 * Note: 466 is not divisible by 8, so the HW JPEG decoder rejects
 * 466x466 frames ("Picture sizes not divisible by 8 are not
 * supported") and they fall back to slow software decode. 464 is
 * divisible by 8, so 464x464 frames HW-decode. The per-frame perf
 * log counts hw vs sw decodes, which confirms this on hardware.
 */
bool MuseVideoAvatar::decodeFrame(const uint8_t *data, size_t len)
{
    if (!_frame_buf || !data || len == 0) {
        return false;
    }
    const uint8_t *pixels = nullptr;
    uint16_t stride_px = 0;
    uint16_t rows_px = 0;
    uint16_t w = 0, h = 0;

    if (_hw_jpeg) {
        jpeg_decode_picture_info_t info = {};
        if (jpeg_decoder_get_info(data, len, &info) == ESP_OK && info.width != 0 && info.height != 0) {
            const uint32_t mcu_w = (info.sample_method == JPEG_DOWN_SAMPLING_YUV420 ||
                                    info.sample_method == JPEG_DOWN_SAMPLING_YUV422)
                                       ? 16
                                       : 8;
            const uint32_t mcu_h = (info.sample_method == JPEG_DOWN_SAMPLING_YUV420) ? 16 : 8;
            const uint32_t out_w = ALIGN_UP(info.width, mcu_w);
            const uint32_t out_h = ALIGN_UP(info.height, mcu_h);
            const size_t need = ALIGN_UP(out_w * out_h * 2, _cache_line);
            if (_hw_buf_size < need) {
                heap_caps_free(_hw_buf);
                _hw_buf = static_cast<uint8_t *>(heap_caps_aligned_alloc(
                    _cache_line, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                _hw_buf_size = _hw_buf ? need : 0;
            }
            const jpeg_decode_cfg_t config = {
                .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
                .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
                .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
            };
            uint32_t out_size = 0;
            const int64_t t0 = esp_timer_get_time();
            const esp_err_t pr =
                _hw_buf ? jpeg_decoder_process(_hw_jpeg, &config, data, len, _hw_buf,
                                               _hw_buf_size, &out_size)
                        : ESP_FAIL;
            _stat_dec_us += (uint64_t)(esp_timer_get_time() - t0);
            if (pr == ESP_OK) {
                pixels = _hw_buf;
                stride_px = (uint16_t)out_w;
                rows_px = (uint16_t)out_h;
                w = info.width;
                h = info.height;
                _stat_hw_dec++;
            }
        }
    }

    if (!pixels && _sw_jpeg) {
        jpeg_dec_io_t io = {.inbuf = const_cast<uint8_t *>(data),
                            .inbuf_len = static_cast<int>(len),
                            .outbuf = nullptr};
        jpeg_dec_header_info_t info;
        if (jpeg_dec_parse_header(_sw_jpeg, &io, &info) == JPEG_ERR_OK && info.width != 0 &&
            info.height != 0) {
            int out_len = 0;
            if (jpeg_dec_get_outbuf_len(_sw_jpeg, &out_len) == JPEG_ERR_OK) {
                if (_sw_buf_size < (size_t)out_len) {
                    heap_caps_free(_sw_buf);
                    _sw_buf = static_cast<uint8_t *>(
                        heap_caps_malloc((size_t)out_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                    _sw_buf_size = _sw_buf ? (size_t)out_len : 0;
                }
                if (_sw_buf) {
                    io.outbuf = _sw_buf;
                    const int64_t t0 = esp_timer_get_time();
                    const jpeg_error_t pr = jpeg_dec_process(_sw_jpeg, &io);
                    _stat_dec_us += (uint64_t)(esp_timer_get_time() - t0);
                    if (pr == JPEG_ERR_OK) {
                        pixels = _sw_buf;
                        stride_px = info.width;   /* software output is tightly packed */
                        rows_px = info.height;
                        w = info.width;
                        h = info.height;
                        _stat_sw_dec++;
                    }
                }
            }
        }
    }

    if (!pixels || w != h || (w != kSrcPx && w != kOutPx && w != kMidPx)) {
        return false;
    }
    if (w == kOutPx) {
        /* Already full-screen: copy 1:1, no PPA upscale. */
        return copyFrame(pixels, stride_px, rows_px);
    }
    if (w == kMidPx) {
        /* Current 464x464 clip: copy 1:1 centred into the 466x466
         * buffer (1 px border). No scaling, so it stays pixel-sharp. */
        return copyFrame464(pixels, stride_px, rows_px);
    }
    /* Legacy 232x232 clip: upscale the decoded frame (at the decoder's
     * stride) to the full 466x466 output buffer with the PPA. */
    return upscaleFrame(pixels, stride_px, rows_px, w, h);
}

/*
 * Copy a decoded kOutPx frame 1:1 into _frame_buf, row by row from the
 * decoder's stride (480 px for HW, 466 px tightly packed for software)
 * to the frame buffer's 466 px stride. No scaling, so a 466x466 clip
 * stays pixel-sharp. The copy goes through the PPA SRM at scale 1.0
 * (verified against the IDF driver: scale 1.0 is in range, the 466x466
 * block fits the 466x466 output picture, RGB565 has no even-size
 * constraint); on any PPA failure it falls back to the CPU memcpy so
 * the frame is always correct.
 */
bool MuseVideoAvatar::copyFrame(const uint8_t *pixels, uint16_t stride_px, uint16_t rows)
{
    if (!_frame_buf || !pixels || rows < kOutPx) {
        return false;
    }
    if (_ppa) {
        ppa_srm_oper_config_t cfg = {};
        cfg.in.buffer = pixels;
        cfg.in.pic_w = stride_px;
        cfg.in.pic_h = rows;
        cfg.in.block_w = kOutPx;
        cfg.in.block_h = kOutPx;
        cfg.in.block_offset_x = 0;
        cfg.in.block_offset_y = 0;
        cfg.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        cfg.out.buffer = _frame_buf;
        cfg.out.buffer_size = ALIGN_UP((size_t)kOutPx * kOutPx * 2, _cache_line);
        cfg.out.pic_w = kOutPx;
        cfg.out.pic_h = kOutPx;
        cfg.out.block_offset_x = 0;
        cfg.out.block_offset_y = 0;
        cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        /* Build #60: rotate the frame in the PPA when the display is
         * turned 90/270 (the CO5300 has no MADCTL MV bit, so the panel
         * cannot transpose). The PPA angle is counter-clockwise, the
         * same convention as the LVGL display rotation. */
        cfg.rotation_angle = ppaAngle();
        cfg.scale_x = 1.0f;
        cfg.scale_y = 1.0f;
        cfg.mirror_x = 0;
        cfg.mirror_y = 0;
        cfg.rgb_swap = 0;
        cfg.byte_swap = 0;
        cfg.mode = PPA_TRANS_MODE_BLOCKING;
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t pr = ppa_do_scale_rotate_mirror(_ppa, &cfg);
        const uint64_t dt = (uint64_t)(esp_timer_get_time() - t0);
        _stat_copy_us += dt;
        if (dt > _stat_copy_max_us) {
            _stat_copy_max_us = dt;
        }
        if (pr == ESP_OK) {
            _stat_copy_ppa++;
            return true;
        }
        ESP_LOGW(MVAV_TAG, "PPA 1:1 copy failed; CPU fallback");
    }
    const int64_t t0 = esp_timer_get_time();
    const uint16_t *src = reinterpret_cast<const uint16_t *>(pixels);
    uint16_t *dst = reinterpret_cast<uint16_t *>(_frame_buf);
    if (_rotation_deg == 90 || _rotation_deg == 270) {
        /* CPU transpose fallback: 90 deg CCW for rotation 90, 90 deg CW
         * for rotation 270 (the PPA angle convention). */
        cpuTranspose(src, stride_px, dst, kOutPx, kOutPx, _rotation_deg == 270);
    } else {
        for (int y = 0; y < kOutPx; y++) {
            memcpy(dst + (size_t)y * kOutPx, src + (size_t)y * stride_px,
                   (size_t)kOutPx * sizeof(uint16_t));
        }
    }
    const uint64_t dt = (uint64_t)(esp_timer_get_time() - t0);
    _stat_copy_us += dt;
    if (dt > _stat_copy_max_us) {
        _stat_copy_max_us = dt;
    }
    _stat_copy_cpu++;
    return true;
}

/*
 * Copy a decoded kMidPx frame 1:1 into _frame_buf, centred: the 464x464
 * block goes at offset (1,1) in the 466x466 buffer, leaving a 1 px
 * border that is cleared to black. No scaling, so a 464x464 clip stays
 * pixel-sharp, and the 2 px difference from the screen is invisible
 * on a 1.75" round display. The copy goes through the PPA SRM at
 * scale 1.0 (the SRM driver only constrains block offsets to even
 * values for YUV420/YUV422; RGB565 has no such constraint, so offset
 * 1 is valid, and 1 + 464 fits the 466 picture); on any PPA failure
 * it falls back to the CPU memcpy so the frame is always correct.
 */
bool MuseVideoAvatar::copyFrame464(const uint8_t *pixels, uint16_t stride_px, uint16_t rows)
{
    if (!_frame_buf || !pixels || rows < kMidPx) {
        return false;
    }
    constexpr int kOff = (kOutPx - kMidPx) / 2;   /* 1 px border on each side */
    if (_ppa) {
        ppa_srm_oper_config_t cfg = {};
        cfg.in.buffer = pixels;
        cfg.in.pic_w = stride_px;
        cfg.in.pic_h = rows;
        cfg.in.block_w = kMidPx;
        cfg.in.block_h = kMidPx;
        cfg.in.block_offset_x = 0;
        cfg.in.block_offset_y = 0;
        cfg.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        cfg.out.buffer = _frame_buf;
        cfg.out.buffer_size = ALIGN_UP((size_t)kOutPx * kOutPx * 2, _cache_line);
        cfg.out.pic_w = kOutPx;
        cfg.out.pic_h = kOutPx;
        cfg.out.block_offset_x = kOff;
        cfg.out.block_offset_y = kOff;
        cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        cfg.rotation_angle = ppaAngle();
        cfg.scale_x = 1.0f;
        cfg.scale_y = 1.0f;
        cfg.mirror_x = 0;
        cfg.mirror_y = 0;
        cfg.rgb_swap = 0;
        cfg.byte_swap = 0;
        cfg.mode = PPA_TRANS_MODE_BLOCKING;
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t pr = ppa_do_scale_rotate_mirror(_ppa, &cfg);
        const uint64_t dt = (uint64_t)(esp_timer_get_time() - t0);
        _stat_copy_us += dt;
        if (dt > _stat_copy_max_us) {
            _stat_copy_max_us = dt;
        }
        if (pr == ESP_OK) {
            clearBorder();
            _stat_copy_ppa++;
            return true;
        }
        ESP_LOGW(MVAV_TAG, "PPA 464 centred copy failed; CPU fallback");
    }
    const int64_t t0 = esp_timer_get_time();
    const uint16_t *src = reinterpret_cast<const uint16_t *>(pixels);
    uint16_t *dst = reinterpret_cast<uint16_t *>(_frame_buf);
    if (_rotation_deg == 90 || _rotation_deg == 270) {
        /* Transpose the 464 block into the centred 466 region (offset
         * kOff on each side); the 1 px border is cleared below. */
        cpuTranspose(src, stride_px, dst + (size_t)kOff * kOutPx + kOff, kOutPx, kMidPx,
                     _rotation_deg == 270);
    } else {
        for (int y = 0; y < kMidPx; y++) {
            memcpy(dst + (size_t)(y + kOff) * kOutPx + kOff,
                   src + (size_t)y * stride_px,
                   (size_t)kMidPx * sizeof(uint16_t));
        }
    }
    clearBorder();
    const uint64_t dt = (uint64_t)(esp_timer_get_time() - t0);
    _stat_copy_us += dt;
    if (dt > _stat_copy_max_us) {
        _stat_copy_max_us = dt;
    }
    _stat_copy_cpu++;
    return true;
}

void MuseVideoAvatar::clearBorder()
{
    /* 1 px black border around the centred 464x464 frame. */
    uint16_t *dst = reinterpret_cast<uint16_t *>(_frame_buf);
    memset(dst, 0, (size_t)kOutPx * sizeof(uint16_t));   /* top row */
    memset(dst + (size_t)(kOutPx - 1) * kOutPx, 0,
           (size_t)kOutPx * sizeof(uint16_t));           /* bottom row */
    for (int y = 1; y < kOutPx - 1; y++) {
        dst[(size_t)y * kOutPx] = 0;                     /* left column */
        dst[(size_t)y * kOutPx + (kOutPx - 1)] = 0;      /* right column */
    }
}

/*
 * Upscale a decoded kSrcPx frame to the kOutPx output buffer. The PPA
 * reads the w x h block out of the decoder's stride (240 px for HW) and
 * scales it to 466x466. On any PPA failure, fall back to a software
 * nearest-neighbour upscale so the video is still full-screen.
 */
bool MuseVideoAvatar::upscaleFrame(const uint8_t *pixels, uint16_t stride_px, uint16_t rows,
                                   uint16_t w, uint16_t h)
{
    if (!_frame_buf || !pixels) {
        return false;
    }
    if (_ppa) {
        ppa_srm_oper_config_t cfg = {};
        cfg.in.buffer = pixels;
        cfg.in.pic_w = stride_px;
        cfg.in.pic_h = rows;
        cfg.in.block_w = w;
        cfg.in.block_h = h;
        cfg.in.block_offset_x = 0;
        cfg.in.block_offset_y = 0;
        cfg.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        cfg.out.buffer = _frame_buf;
        cfg.out.buffer_size = ALIGN_UP((size_t)kOutPx * kOutPx * 2, _cache_line);
        cfg.out.pic_w = kOutPx;
        cfg.out.pic_h = kOutPx;
        cfg.out.block_offset_x = 0;
        cfg.out.block_offset_y = 0;
        cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
        cfg.rotation_angle = ppaAngle();
        cfg.scale_x = (float)kOutPx / (float)w;
        cfg.scale_y = (float)kOutPx / (float)h;
        cfg.mirror_x = 0;
        cfg.mirror_y = 0;
        cfg.rgb_swap = 0;
        cfg.byte_swap = 0;
        cfg.mode = PPA_TRANS_MODE_BLOCKING;
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t pr = ppa_do_scale_rotate_mirror(_ppa, &cfg);
        const uint64_t dt = (uint64_t)(esp_timer_get_time() - t0);
        _stat_copy_us += dt;
        if (dt > _stat_copy_max_us) {
            _stat_copy_max_us = dt;
        }
        if (pr == ESP_OK) {
            _stat_copy_ppa++;
            return true;
        }
        ESP_LOGW(MVAV_TAG, "PPA upscale failed; software fallback");
    }
    const int64_t t0 = esp_timer_get_time();
    const bool ok = upscaleSoftware(pixels, stride_px, w, h);
    const uint64_t dt = (uint64_t)(esp_timer_get_time() - t0);
    _stat_copy_us += dt;
    if (dt > _stat_copy_max_us) {
        _stat_copy_max_us = dt;
    }
    if (ok) {
        _stat_copy_cpu++;
    }
    return ok;
}

bool MuseVideoAvatar::upscaleSoftware(const uint8_t *pixels, uint16_t stride_px, uint16_t w,
                                      uint16_t h)
{
    if (!_frame_buf || !pixels) {
        return false;
    }
    const uint16_t *src = reinterpret_cast<const uint16_t *>(pixels);
    uint16_t *dst = reinterpret_cast<uint16_t *>(_frame_buf);
    if (_rotation_deg == 90 || _rotation_deg == 270) {
        /* Software upscale + transpose: sample the source at the
         * transposed output coordinate. 90 deg CCW: dst(x, y) reads
         * src(w-1-sy, sx); 90 deg CW: dst(x, y) reads src(sy, h-1-sx). */
        const bool cw = (_rotation_deg == 270);
        for (int y = 0; y < kOutPx; y++) {
            const int sy = y * h / kOutPx;
            uint16_t *drow = dst + (size_t)y * kOutPx;
            for (int x = 0; x < kOutPx; x++) {
                const int sx = x * w / kOutPx;
                /* CCW (rotation 90): dst(x, y) = src(col w-1-sy, row sx);
                 * CW (rotation 270): dst(x, y) = src(col sy, row h-1-sx).
                 * (Verified against the LVGL ROTATION_90 matrix, which
                 * maps a point (x, y) to (y, H-1-x): top edge to the
                 * left edge, i.e. counter-clockwise.) */
                drow[x] = cw ? src[(size_t)(h - 1 - sx) * stride_px + sy]
                             : src[(size_t)sx * stride_px + (w - 1 - sy)];
            }
        }
        return true;
    }
    for (int y = 0; y < kOutPx; y++) {
        const int sy = y * h / kOutPx;
        const uint16_t *srow = src + (size_t)sy * stride_px;
        uint16_t *drow = dst + (size_t)y * kOutPx;
        for (int x = 0; x < kOutPx; x++) {
            drow[x] = srow[x * w / kOutPx];
        }
    }
    return true;
}

/* Transpose a square n x n RGB565 block. cw=false: 90 deg CCW
 * (dst(x, y) = src(col n-1-y, row x)); cw=true: 90 deg CW
 * (dst(x, y) = src(col y, row n-1-x)). src/dst may have different
 * strides. The sampling matches the LVGL ROTATION_90 matrix
 * ((x, y) -> (y, H-1-x): top edge to the left edge). */
void MuseVideoAvatar::cpuTranspose(const uint16_t *src, uint16_t src_stride_px, uint16_t *dst,
                                   uint16_t dst_stride_px, uint16_t n, bool cw)
{
    for (int y = 0; y < n; y++) {
        uint16_t *drow = dst + (size_t)y * dst_stride_px;
        for (int x = 0; x < n; x++) {
            drow[x] = cw ? src[(size_t)(n - 1 - x) * src_stride_px + y]
                         : src[(size_t)x * src_stride_px + (n - 1 - y)];
        }
    }
}

void MuseVideoAvatar::logPerf()
{
    const int64_t now = esp_timer_get_time();
    const int64_t win_us = now - _stat_window_us;
    const uint32_t n = _stat_frames ? _stat_frames : 1;
    const float eff_fps = win_us > 0 ? (float)n * 1000000.0f / (float)win_us : 0;
    ESP_LOGI(MVAV_TAG,
             "perf %s: %u frames %.1f fps | read avg %llu us | dec avg %llu us "
             "(hw %u/sw %u) | copy avg %llu us max %llu us (ppa %u/cpu %u)",
             _clip, n, eff_fps, (unsigned long long)(_stat_read_us / n),
             (unsigned long long)(_stat_dec_us / n), _stat_hw_dec, _stat_sw_dec,
             (unsigned long long)(_stat_copy_us / n), (unsigned long long)_stat_copy_max_us,
             _stat_copy_ppa, _stat_copy_cpu);
    _stat_frames = 0;
    _stat_hw_dec = 0;
    _stat_sw_dec = 0;
    _stat_copy_ppa = 0;
    _stat_copy_cpu = 0;
    _stat_read_us = 0;
    _stat_dec_us = 0;
    _stat_copy_us = 0;
    _stat_copy_max_us = 0;
}

} // namespace esp_brookesia::apps
