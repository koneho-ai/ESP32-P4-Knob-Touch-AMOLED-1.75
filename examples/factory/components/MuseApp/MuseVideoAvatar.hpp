/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_jpeg_dec.h"
#include "lvgl.h"

struct media_file;
struct media_reader;

namespace esp_brookesia::apps {

/*
 * MuseVideoAvatar — the Muse app's video avatar.
 *
 * Plays the MJPEG AVI clips from /sdcard/avatar/ as the avatar face, in
 * place of the procedural muse_pixel avatar. A 466x466 clip is
 * HW-JPEG-decoded and copied 1:1 into the full-screen PSRAM buffer that
 * an lv_image shows; a 464x464 clip (the current clips: 464 is divisible
 * by 8, so the HW JPEG decoder accepts it, unlike 466) is copied 1:1
 * centred into the same buffer with a 1 px border; a legacy 232x232
 * clip is upscaled to 466x466 with the P4's PPA (Pixel Processing
 * Accelerator) first. Either way the ring, captions, mic meter and
 * state label keep working around it (unlike the spike's Mode A
 * dummy-draw, which pauses LVGL).
 *
 * The spike's Mode B (LVGL image) showed corrupted video: its HW decode
 * returns rows at the MCU-aligned stride (240 px for a 232 px frame) and
 * the spike copied the buffer flat into a tightly-packed 232 px image,
 * which shears every row. This component upscales from the decoder's
 * stride (PPA reads the 232x232 block out of the 240-stride buffer), so
 * the shear is gone and the output is full-screen.
 *
 * Decoding happens on the LVGL task, one frame per frameTick (~24 fps
 * paced by a frame clock), so the buffer is only ever written on the
 * LVGL task and only read by LVGL's draw pass on the same task — no
 * cross-task handoff, no double buffer needed.
 *
 * If a clip cannot be opened (no SD card, file missing) selectClip
 * returns false and the UI falls back to the procedural avatar.
 */
class MuseVideoAvatar {
public:
    static constexpr int kSrcPx = 232;   /* legacy clip frame size (466 clips copy 1:1) */
    static constexpr int kMidPx = 464;   /* current clip frame size: divisible by 8, so the
                                          * HW JPEG decoder accepts it (466 is not) */
    static constexpr int kOutPx = 466;   /* display size (full screen) */
    static constexpr const char *kClipDir = "/sdcard/avatar";
    static constexpr size_t kPoolBytes = 512 * 1024;   /* media_reader frame pool */

    MuseVideoAvatar();
    ~MuseVideoAvatar();

    MuseVideoAvatar(const MuseVideoAvatar &) = delete;
    MuseVideoAvatar &operator=(const MuseVideoAvatar &) = delete;

    /* Allocate the frame buffer and the JPEG decoder. Idempotent. */
    bool begin();
    /* Close the current clip and free the decoder and buffer. */
    void end();

    /* Switch to a clip by name (e.g. "surprised"). Opens
     * /sdcard/avatar/<name>.avi and resets the frame clock. Returns false
     * when the clip cannot be opened; the previous clip (if any) is closed. */
    bool selectClip(const char *clip);
    /* Close the current clip, keeping the decoder and buffer for the next
     * clip. */
    void stop();
    /* Advance one frame when the frame clock says so. Returns true when a
     * new frame was decoded into the buffer (the caller invalidates the
     * image). At end-of-clip the same clip reopens, so it loops. */
    bool tick();
    /* The LVGL image descriptor for the avatar image (valid after begin). */
    const lv_image_dsc_t *descriptor() const
    {
        return &_dsc;
    }
    bool active() const
    {
        return _reader != nullptr;
    }
    const char *clip() const
    {
        return _clip;
    }
    /* Completed loops of the current clip (resets when a new clip is
     * selected). Lets the UI play exactly one full loop of a clip. */
    uint32_t loops() const
    {
        return _loops;
    }
    /* Display rotation the video frame must be rotated by (the LVGL
     * display rotation, 0/90/180/270). The CO5300 panel has no MADCTL MV
     * bit, so it cannot transpose in hardware; the frame is rotated here
     * in the PPA SRM instead (build #60). Only 90/270 need a PPA
     * rotation: 0/180 are handled by the panel MADCTL (0x00 / MX|MY),
     * so the PPA angle is 0 for those and the frame is copied as-is. */
    void setRotation(int deg)
    {
        _rotation_deg = (deg == 90 || deg == 270) ? deg : 0;
    }
    int rotation() const
    {
        return _rotation_deg;
    }

private:
    bool initDecoder();
    bool openClip(const char *clip);
    void closeClip();
    bool decodeFrame(const uint8_t *data, size_t len);
    /* Copy a decoded kOutPx frame 1:1 into the output buffer (no
     * upscale). The source is at the decoder's stride, the output at
     * kOutPx. Uses the PPA SRM at scale 1.0 when available (the CPU
     * memcpy of a 434 KB frame costs 20-40 ms, about the whole frame
     * budget); falls back to the row-by-row CPU copy on any PPA
     * failure. */
    bool copyFrame(const uint8_t *pixels, uint16_t stride_px, uint16_t rows);
    /* Copy a decoded kMidPx frame 1:1 into the output buffer, centred
     * (a 1 px border around it, cleared to black). The source is at the
     * decoder's stride, the output at kOutPx. Uses the PPA SRM at
     * scale 1.0 with the output block offset to the centre when
     * available (RGB565 has no even-offset constraint in the SRM
     * driver, so offset 1 is valid); falls back to the row-by-row CPU
     * copy on any PPA failure. */
    bool copyFrame464(const uint8_t *pixels, uint16_t stride_px, uint16_t rows);
    /* Clear the 1 px border around the centred kMidPx frame to black. */
    void clearBorder();
    /* Upscale a decoded kSrcPx frame (at decoder stride) to the kOutPx
     * output buffer with the PPA. Falls back to a software nearest-
     * neighbour upscale when the PPA is unavailable or fails. */
    bool upscaleFrame(const uint8_t *pixels, uint16_t stride_px, uint16_t rows,
                      uint16_t w, uint16_t h);
    bool upscaleSoftware(const uint8_t *pixels, uint16_t stride_px, uint16_t w, uint16_t h);
    /* PPA SRM rotation angle for the current _rotation_deg. The PPA
     * rotates counter-clockwise, the same convention as the LVGL display
     * rotation, so the angle is the rotation itself (0/90/270). */
    ppa_srm_rotation_angle_t ppaAngle() const
    {
        switch (_rotation_deg) {
        case 90:  return PPA_SRM_ROTATION_ANGLE_90;
        case 270: return PPA_SRM_ROTATION_ANGLE_270;
        default:  return PPA_SRM_ROTATION_ANGLE_0;
        }
    }
    /* CPU transpose of a square RGB565 block (90 deg CCW when cw=false,
     * 90 deg CW when cw=true), used when the PPA is unavailable. */
    static void cpuTranspose(const uint16_t *src, uint16_t src_stride_px, uint16_t *dst,
                             uint16_t dst_stride_px, uint16_t n, bool cw);

    media_file *_file = nullptr;
    media_reader *_reader = nullptr;

    jpeg_decoder_handle_t _hw_jpeg = nullptr;
    jpeg_dec_handle_t _sw_jpeg = nullptr;
    uint8_t *_hw_buf = nullptr;
    size_t _hw_buf_size = 0;
    uint8_t *_sw_buf = nullptr;
    size_t _sw_buf_size = 0;
    size_t _cache_line = 64;

    ppa_client_handle_t _ppa = nullptr;   /* PPA SRM client for the upscale */
    uint8_t *_frame_buf = nullptr;   /* kOutPx x kOutPx RGB565 in PSRAM */
    int _rotation_deg = 0;   /* display rotation for the frame (0/90/270); 0/180 use the panel */
    lv_image_dsc_t _dsc = {};
    char _clip[32] = {};
    int64_t _next_frame_us = 0;
    uint32_t _frame_ms = 41;   /* ~24 fps */
    uint32_t _loops = 0;   /* completed loops of the current clip */
    bool _begun = false;

    /* Per-frame timing stats, logged every kStatFrames frames (one
     * 5 s loop at 24 fps). Cheap: a few esp_timer_get_time() calls
     * per frame and one log line per window. */
    static constexpr uint32_t kStatFrames = 120;
    int64_t _stat_window_us = 0;
    uint32_t _stat_frames = 0;
    uint32_t _stat_hw_dec = 0;    /* frames HW-JPEG-decoded */
    uint32_t _stat_sw_dec = 0;    /* frames software-decoded (fallback) */
    uint32_t _stat_copy_ppa = 0;  /* frames copied via PPA */
    uint32_t _stat_copy_cpu = 0;  /* frames copied via CPU memcpy */
    uint64_t _stat_read_us = 0;   /* media_reader_read total */
    uint64_t _stat_dec_us = 0;    /* JPEG decode total */
    uint64_t _stat_copy_us = 0;   /* copy into _frame_buf total */
    uint64_t _stat_copy_max_us = 0;
    void logPerf();
};

} // namespace esp_brookesia::apps
