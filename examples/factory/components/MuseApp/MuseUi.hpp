/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "muse_state.h"   // muse_mode_t, the avatar's animation mode
#include "MuseVideoAvatar.hpp"
#include "muse_mood.hpp"

namespace esp_brookesia::apps {

/**
 * The Muse page for the round screen: the SDK's animated avatar face in the
 * middle, a 458 px progress ring around the bezel, a Halo-style voice ring
 * at the edge that contracts inward while the user speaks (a turn or a
 * call), the state name at the top, and a 3-line caption box at the bottom.
 * While a reply (or the user transcript) shows, the avatar shrinks to
 * 256 px to make room, as the SDK's heard-answer layout does.
 *
 * This follows the SDK's full layout (components/muse/muse_ui.c) for the
 * 466 px round boards: the procedural pixel-art avatar (muse_avatar,
 * vendored from the SDK) reaches LVGL through a custom image decoder that
 * scales the 64x64 grid up in 16-row strips, a 40 ms timer builds the pose
 * (mode, level, happiness) and re-renders, and a cell-diff invalidates only
 * the cells that changed. The ring shows phase progress while listening or
 * speaking and a 60-degree spinner while thinking; the voice ring is Halo
 * inverted — a full circle at the screen edge that moves inward with the
 * mic level while listening, instead of expanding outward from the centre
 * the way Spectrum's Halo does.
 *
 * Talk is tap-anywhere (the whole page is the button, on SHORT_CLICKED so
 * a long press doesn't talk); a long press on the avatar pets it (the SDK's
 * happy reaction, 1.6 s). A long press anywhere else starts a realtime
 * voice call (Phase 4.1) via the hold callback — the SDK's tap/hold split
 * inverted, so tap-to-talk stays the primary path. A downloaded image
 * (Link display.*, Phase 4.3) covers the whole screen over the avatar
 * until a tap, a talk or display.show_animation dismisses it; a tap on
 * the image stops at SHORT_CLICKED so it never starts a talk. A gear
 * button in the top right opens the settings page (Phase 4.4); its tap
 * and its long press both stop there, so the gear never talks or calls.
 * Deliberate deviations
 * from the SDK: no volume swipe (the knob is the volume control), no
 * speaker/mute button, no latest-reply tile (the Brookesia launcher owns
 * navigation), and one caption box for both the user
 * transcript and the reply page (the SDK has a separate live-caption line;
 * the two boxes would overlap here). The state label uses Montserrat 16 —
 * the factory LVGL has no Unscii, which the SDK uses.
 *
 * The caption box's geometry is the page the session core pages to
 * (muse_state_page in muse_session: 26 columns, 3 lines), and its pixel
 * width is the width the session's pixel pager wraps to — see
 * kCaptionWidthPx / captionGlyphPx, wired up by MuseApp::createUi.
 * Keep them in sync.
 *
 * All LVGL calls on the LVGL task only, except captionGlyphPx, which the
 * session task calls and which only measures a read-only built-in font
 * (or the app font once preload() has loaded it — it is cached forever),
 * and the image overlay methods, which the Link download task calls and
 * which serialize on the image mutex (imageHide takes the display lock,
 * which is recursive, so it is safe from the LVGL task too).
 *
 * UNTESTED ON HARDWARE — no board exists yet; compile verification only.
 */
class MuseUi {
public:
    using ActionCallback = void (*)(void *context);

    enum class Mode : uint8_t {
        Offline,
        NotProvisioned, // No device tokens yet: pair in the Muse app
        Busy,           // Preparing or connecting
        Ready,
        Listening,
        Thinking,
        Speaking,
        Error,
    };

    // The caption box's pixel width (the SDK's CAPTION_W): reply pages are
    // wrapped to it by muse_chat_set_caption_px, see captionGlyphPx.
    static constexpr int kCaptionWidthPx = 256;

    // A glyph's advance in the caption font, for the session's pixel pager.
    // Safe from any task: it only measures a read-only font.
    static int captionGlyphPx(uint32_t letter, uint32_t next);

    MuseUi();
    ~MuseUi();

    MuseUi(const MuseUi &) = delete;
    MuseUi &operator=(const MuseUi &) = delete;

    bool preload();
    bool create(
        lv_obj_t *parent,
        ActionCallback action_callback,
        void *action_context,
        ActionCallback hold_callback = nullptr,
        void *hold_context = nullptr,
        ActionCallback settings_callback = nullptr,
        void *settings_context = nullptr
    );
    void destroy();
    /* Restore the unrotated state (build #61): LVGL rotation flag back
     * to 0, panel MADCTL to 0x00, video and UI back to home. Retained
     * for debugging/fallback only — the rotation service owns the
     * rotation now (build #65), and calling this while the board is
     * tilted fights the service (it re-rotates after 400 ms). No
     * lifecycle path calls it anymore. No-op when already unrotated. */
    void resetRotation();
    /* Apply a display rotation the rotation service accepted (build
     * #65): the video frame (PPA) and the UI (applyUiRotation) for
     * that rotation. The service already set the LVGL flag and the
     * panel MADCTL — this must not set them. Called by MuseApp from
     * onDisplayRotationChanged and after (re)creating the view, so
     * the UI matches the current rotation when the app comes up. */
    void applyDisplayRotation(int deg);
    /* Pause/resume the 40 ms frame tick (build #69): the video avatar
     * (and the ring/voice-ring/shake polls) run on the UI's own _tick
     * timer, NOT on MuseApp::_ui_timer, which only refreshes the
     * text. Manager::processAppRun pauses the app being switched
     * away from, and MuseApp::pause() paused only _ui_timer — so
     * the avatar kept decoding behind the app in front (the
     * app.open-to-Calculator switch on build #68: Calculator up,
     * MVAV perf lines still flowing). MuseApp::pause() calls this
     * with true and resume() with false. LVGL task only, like
     * applyDisplayRotation — no display lock taken. No-op when the
     * view is down (_tick is null). */
    void setTickPaused(bool paused);

    void setNetworkReady(bool ready);
    void setStatus(const char *status);
    void setMode(Mode mode);
    /* A call's Muse is busy on work it was asked for: the thinking avatar's
     * working variant (types on a little keyboard). Only read in THINKING. */
    void setWorking(bool working);
    void setInCall(bool in_call);
    void showVolume(int volume);
    /* Loudness of the voice heard or spoken, 0 to 1 */
    void setLevel(float level);
    /* Per-band spectrum levels for the voice ring (build #74): band dB
     * in [-90, 0], kSpecBands entries, from MuseApp's FFT. The UI eases
     * them per band in updateVoiceRing. */
    static constexpr int kSpecBands = 32;   // must match MuseApp::kSpecBands
    void setSpectrum(const float *band_db, int count);
    /* Phase progress, 0 to 1: recording length while listening, reply
     * playback while speaking. Drives the ring. */
    void setProgress(float progress);
    /* role "user" shows as the transcript, anything else as the reply;
     * empty text clears both. The reply wins when both are set. */
    void setChatMessage(const char *role, const char *text);
    void clearChatMessages();
    /* Shown at the bottom while nothing is being said */
    void setHint(const char *hint);
    /* Replaces the state name for a moment */
    void showToast(const char *text);

    /* ---- Downloaded image overlay (Phase 4.3, Link display.*) ----
     * Mirrors the SDK's muse_ui_image_* (muse_ui.c): a full-screen image
     * over the avatar, drawn in RGB565 bands by the download task and
     * shown by imageSync on the frame tick. Safe from any task: the
     * buffer, the dirty area and the view-liveness flag serialize on the
     * image mutex, and imageHide takes the (recursive) display lock.
     * imageSize is false while the view is down, so a download that
     * arrives after close() refuses cleanly instead of drawing into a
     * deleted view. */
    bool imageSize(int *w, int *h);
    int imageBits();
    bool imageDraw(int x, int y, int w, int h, const uint16_t *pixels);
    void imageDone();
    void imageHide();

    /* ---- Text overlay (Link display.show_text) ----
     * A full-screen text overlay over the avatar, like the image
     * overlay but rendered by LVGL (large centred wrapped text).
     * Dismissed by a tap, by display.show_animation (imageHide also
     * hides it), or automatically after duration_ms (0 = until
     * dismissed). Safe from any task: the overlay methods take the
     * display lock, which is recursive. */
    void showText(const char *text, uint32_t duration_ms);
    void hideText();

    /* ---- QR overlay (Link display.show_qr) ----
     * A full-screen white overlay with a centred QR code, over the
     * avatar. Dismissed by a tap or by display.show_animation
     * (imageHide also hides it), like the text overlay. Safe from any
     * task: the overlay methods take the display lock, which is
     * recursive. */
    void showQr(const char *text);
    void hideQr();

    /* ---- Notification (Link notify.alert) ----
     * A notification is the text overlay (the message) plus a coloured
     * ring at the screen edge. Dismissed by a tap on the text, by
     * display.show_animation, or automatically after duration_ms
     * (0 = until dismissed). The ring flashes while shown when flash
     * is set. When the notification is dismissed, the dismiss callback
     * runs (it stops the notification's sound task). Safe from any
     * task: the methods take the display lock, which is recursive. */
    void showNotify(uint32_t color, uint32_t flash_ms, const char *text, uint32_t duration_ms);
    void hideNotify();
    bool notifyActive() const
    {
        return _notify_active.load();
    }
    void setNotifyDismissCallback(void (*cb)(void *), void *ctx);

    /* ---- Emote (Link avatar.emote) ----
     * Play one named mood clip for a full loop, then fall back to the
     * mode clip (the idle pool in Ready) — the same one-loop tap
     * reaction, but the clip is chosen by name instead of at random.
     * Returns false when the mood is not a known clip or its .avi is
     * not on the SD card. Safe from any task: it takes the display
     * lock before arming the tap-clip state. */
    bool playEmote(const char *mood);

    /* ---- Knob spin emote (build #70) ----
     * Arm a random wheel-spinning clip for one full loop: spin-joy /
     * spin-dizzy / spin-excited when the knob turns up (clockwise),
     * spin-calm / spin-sleepy / spin-gentle when it turns down.
     * Same one-loop tap reaction as playEmote. Throttled so fast
     * spinning re-arms at most once a second (see playKnobEmote).
     * Returns false when nothing was armed (throttled, or no clip
     * from that pool is on the SD card yet). Safe from any task: it
     * takes the display lock before arming the tap-clip state. */
    bool playKnobEmote(bool up);

    lv_obj_t *root() const
    {
        return _root;
    }

private:
    // SDK geometry (muse_ui.c, full layout, 466 px round screen).
    static constexpr int kScreenPx = 466;
    static constexpr int kTickMs = 40;            // SDK frame_ms
    static constexpr int kCanvasPx = 320;         // full-size avatar (64 cells x 5)
    static constexpr int kRingPx = 458;           // screen - 8
    static constexpr int kRingRange = 1000;
    /* Voice ring (build #74): Spectrum's Halo, inverted AND per-band —
     * a closed polygon, one point per band around the circle, each
     * point's radius = edge - level[band] * amp. Loud frequencies dent
     * the ring inward at that angle; quiet ones leave it at the edge,
     * so the ring is visibly wavy and reactive, never a static circle.
     * 32 bands mirrored to 64 points around the circle (Halo's layout:
     * band k on the first half, mirrored on the second), plus a closing
     * point. Rest radius 220 px (440 diameter, just inside the 458 px
     * progress ring's track); max inward travel 50 px (radius 170),
     * still outside the 320 px avatar (radius 160). */
    static constexpr int kSpecPoints = 64;    // 2 * kSpecBands, mirrored
    static constexpr int kSpecEdgeR = 220;    // rest radius, px
    static constexpr int kSpecAmpPx = 50;     // max inward travel, px
    static constexpr int kSpecLineWidthPx = 6;
    static constexpr int kSpecPeakWidthPx = 2;
    /* Voice-ring cost (build #75): the #74 ring was two lv_line objects
     * spanning the full screen, and every set_points invalidated the
     * whole 466x466 area twice (old box + new box), forcing LVGL to
     * redraw the video image behind it every 40 ms tick — on top of the
     * video's own per-frame invalidation — while draw_line_skew rebuilt
     * 4 masks per segment, per draw-buffer chunk, plus 2 rounded-end
     * circles per segment. The LVGL task saturated and the video
     * jittered. So the polygon is split into 16 short segment objects
     * (4 polygon points each, plus the shared joint = 5 points): a
     * segment's bounding box is ~85x55 px, so a set_points invalidates
     * only that segment's patch of video, and each segment is drawn in
     * the 1-2 chunks it touches instead of all of them. Points are
     * recomputed every other tick (80 ms — still lively for speech)
     * and a segment is only re-set when a point moved by at least
     * kSpecSegDeadbandPx, so a steady voice costs almost no redraw.
     * Rounded ends are OFF (the shared joints make the polygon look
     * continuous without the 2 circles per segment per chunk). */
    static constexpr int kSpecSegs = 16;      // segments per ring line
    static constexpr int kSpecSegPts = 5;     // points per segment (shared joints)
    static constexpr int kSpecSegDeadbandPx = 2;   // min point move to re-set a segment
    static constexpr int kSpecUpdateEvery = 2;     // recompute points every 2nd tick (80 ms)
    static constexpr int kCaptionLineSpace = 2;
    static constexpr int kArtBlankRows = 3;       // the art never reaches the grid's bottom rows
    static constexpr int kStateY = 40;
    static constexpr int kHintY = 442;
    static constexpr int kHintW = 200;
    // Single-line label height: Montserrat 16 line height is 18
    // (lv_font_montserrat_16.c). The state/hint labels are fixed to this
    // height, so their home centres are constants (below), never read
    // back from the objects.
    static constexpr int kLabelH = 18;
    static constexpr int kStateCY = kStateY + kLabelH / 2;   // 49
    static constexpr int kHintCY = kHintY + kLabelH / 2;     // 451
    // Settings gear: 40x40 at top-right, centred (335, 60) — inside the
    // ring (outer corner 228 px from the centre, ring radius 229) and
    // clear of the centred state label.
    static constexpr int kGearPx = 40;
    static constexpr int kGearX = 315;
    static constexpr int kGearY = 40;
    static constexpr int kAnswerMs = 300;         // Muse making room for a reply, and back
    static constexpr uint32_t kToastMs = 1200;
    static constexpr float kHappySecs = 1.6f;     // SDK HAPPY_SECS
    static constexpr float kBootSecs = 1.4f;      // the avatar's wake-up animation

    static constexpr uint32_t kColorRingBg = 0x3a3358;   // visible on the black video bg
    static constexpr uint32_t kColorDim = 0x8b84a8;
    static constexpr uint32_t kColorCaption = 0xd8d2ff;
    static constexpr uint32_t kColorHint = 0x7C8598;

    static muse_mode_t avatarMode(Mode mode);
    // How far down a reply `w` px wide can reach on the round screen:
    // inside the ring, above the page dots (SDK muse_ui.c reply_bottom).
    static int replyBottom(int w, int ring_in);

    void destroyView();
    void applyMode();
    void updateTexts();
    void frameTick();
    /* Video avatar (Phase 4.5): picks the clip for the current mode and
     * texts, advances it, and shows it in place of the procedural avatar.
     * Returns true while the video is on screen. Falls back to the
     * procedural avatar when no clip is available. */
    bool updateVideoAvatar(muse_mode_t pose_mode);
    /* The clip the current mode wants, or nullptr for states that keep the
     * procedural avatar (offline, not provisioned, error). */
    const char *videoClipForMode(muse_mode_t pose_mode);
    /* Idle alternates gentle/playful each time the app becomes ready. */
    const char *idleClip();
    bool pickIdleClip();   /* random idle clip from the pool (on card) */
    /* Arm the one-loop tap reaction (display lock held). */
    void armTapClipLocked(const char *clip);
    /* Is a tap emote still playing (display lock held)? Mirrors the
     * tap branch of videoClipForMode. */
    bool knobEmoteActiveLocked() const;
    /* Recompute the speaking clip from the reply (or user) text. */
    void refreshSpeakingClip();
    void imageSync();
    void imageHideLocked();   // with the display lock held, or on the LVGL task
    void showTextLocked(const char *text, uint32_t duration_ms);
    void hideTextLocked();   // with the display lock held, or on the LVGL task
    static void textTimerCallback(lv_timer_t *timer);
    static void textEventCallback(lv_event_t *event);
    void showQrLocked(const char *text);
    void hideQrLocked();   // with the display lock held, or on the LVGL task
    static void qrEventCallback(lv_event_t *event);
    void showNotifyLocked(uint32_t color, uint32_t flash_ms, const char *text, uint32_t duration_ms);
    void hideNotifyLocked();   // with the display lock held, or on the LVGL task
    static void notifyFlashCallback(lv_timer_t *timer);
    static void notifyTimerCallback(lv_timer_t *timer);
    void updateRing(float now);
    /* Per-band voice ring (build #74): Spectrum's Halo, inverted — a
     * polygon whose radius follows the mic spectrum while the user is
     * talking. Called from frameTick like the old meter was. */
    void updateVoiceRing();
    /* Shake -> dizzy: poll the IMU and trigger the dizzy clip on a shake. */
    void updateShake();
    /* Rotate the UI for a display rotation (build #60): arcs by
     * property, labels by style transform, gear by repositioning.
     * See the implementation comment in MuseUi.cpp. */
    void applyUiRotation(int deg);
    /* The accepted display rotation, in degrees (0/90/180/270) —
     * the rotation service's state, NOT the LVGL flag (the flag stays
     * 0 for 90/270, see rotation_helper.hpp). */
    int currentRotationDeg() const;
    /* Show the caption scrim only while video is on and a caption shows. */
    void updateCaptionScrim();
    void setVoiceRingVisible(bool visible);
    void moveAvatar(int px, int y);
    void moveAvatarStep(int32_t t);
    void setCanvasPx(int px);
    void onPet();
    float happiness() const;

    static void tickCallback(lv_timer_t *timer);
    static void rootEventCallback(lv_event_t *event);
    static void rootHoldCallback(lv_event_t *event);
    static void avatarEventCallback(lv_event_t *event);
    static void imageEventCallback(lv_event_t *event);
    static void gearEventCallback(lv_event_t *event);
    static void avatarTapCallback(lv_event_t *event);
    static void moveAnimCallback(void *var, int32_t t);

    lv_obj_t *_root = nullptr;
    lv_obj_t *_ring = nullptr;
    lv_obj_t *_voice_ring_seg[kSpecSegs] = {};       // voice ring (build #74):
    lv_obj_t *_voice_ring_peak_seg[kSpecSegs] = {};  // per-band spectrum
                                                     // polygon, split into
                                                     // 16 short segments
                                                     // (build #75, see the
                                                     // kSpecSegs comment)
    lv_obj_t *_avatar = nullptr;
    lv_obj_t *_video_bg = nullptr;   // full-screen video background (bottom layer)
    lv_obj_t *_caption_scrim = nullptr;   // dark scrim behind the caption, video only
    lv_obj_t *_gear = nullptr;   // settings entry, top right
    lv_obj_t *_image = nullptr;   // downloaded image overlay, over everything
    lv_obj_t *_text_overlay = nullptr;   // display.show_text overlay (under the image)
    lv_obj_t *_text_label = nullptr;     // its centred wrapped label
    lv_timer_t *_text_timer = nullptr;   // show_text auto-dismiss, one-shot
    lv_obj_t *_qr_overlay = nullptr;   // display.show_qr overlay (white, under the image)
    lv_obj_t *_qr_canvas = nullptr;    // its QR canvas
    uint16_t *_qr_buf = nullptr;       // QR canvas buffer in PSRAM (RGB565)
    lv_obj_t *_notify_ring = nullptr;  // notify.alert ring (arc at the screen edge)
    lv_obj_t *_notify_tint = nullptr;  // notify.alert screen tint (full-screen, urgency colour)
    lv_timer_t *_notify_flash_timer = nullptr;   // ring flash toggle, repeating
    lv_timer_t *_notify_timer = nullptr;         // notify auto-dismiss, one-shot
    std::atomic<bool> _notify_active{false};   // a notification is on screen
    bool _notify_flash_on = false;     // flash state (ring currently shown)
    void (*_notify_dismiss_cb)(void *) = nullptr;   // stops the notify sound task
    void *_notify_dismiss_ctx = nullptr;
    lv_image_dsc_t _image_dsc = {};
    uint16_t *_image_buf = nullptr;   // 466x466 RGB565 in PSRAM (434,512 bytes)
    SemaphoreHandle_t _image_mutex = nullptr;
    lv_area_t _image_area = {};
    bool _image_dirty = false;
    bool _view_live = false;   // create() set, destroyView() cleared, under _image_mutex
    lv_obj_t *_state_label = nullptr;
    lv_obj_t *_caption = nullptr;
    lv_obj_t *_hint_label = nullptr;
    lv_timer_t *_tick = nullptr;

    ActionCallback _action_callback = nullptr;
    void *_action_context = nullptr;
    ActionCallback _hold_callback = nullptr;
    void *_hold_context = nullptr;
    ActionCallback _settings_callback = nullptr;
    void *_settings_context = nullptr;
    const lv_font_t *_text_font = nullptr;

    Mode _mode = Mode::Offline;
    muse_mode_t _avatar_mode = MUSE_MODE_IDLE;
    bool _mode_valid = false;
    bool _working = false;
    bool _in_call = false;           // a realtime call is active (TALK hidden)
    /* Tap -> random animation: one expressive clip for one full loop. */
    char _tap_clip[32] = {};
    bool _tap_armed = false;         /* tap clip picked, not yet playing */
    uint32_t _tap_until_loop = 0;    /* loop count the tap clip runs to */
    /* Knob spin emote (build #70): when the last knob emote was armed
     * (esp_timer_get_time, µs; 0 = none yet) — the throttle stamp. */
    int64_t _knob_emote_at_us = 0;
    /* Volume ring: knob turns show the volume on the ring briefly. */
    int _volume_ring = -1;           /* 0..100 while showing, else -1 */
    int64_t _volume_show_until_us = 0;

    float _level_target = 0;
    float _level_smooth = 0;
    /* Voice-ring spectrum (build #74): latest band dB from setSpectrum
     * (LVGL task only), eased per-band levels + slowly falling peaks
     * (updateVoiceRing), and the polygon points per segment (build #75:
     * the ring is 16 short lv_line objects; each holds its own 5
     * points, lv_line keeps the pointer, so these arrays are the
     * objects' point storage). updateVoiceRing only calls set_points
     * on a segment whose points moved by at least the deadband, so a
     * settled ring costs no redraw. */
    float _spec_db[kSpecBands] = {};
    float _spec_level[kSpecBands] = {};
    float _spec_peak[kSpecBands] = {};
    lv_point_precise_t _spec_seg_pts[kSpecSegs][kSpecSegPts] = {};
    lv_point_precise_t _spec_seg_peak_pts[kSpecSegs][kSpecSegPts] = {};
    uint32_t _voice_ring_tick = 0;   // frameTick count, for the 80 ms update gate
    float _progress = 0;
    int _ring_value = -1;
    uint32_t _shown_accent = 0;   /* the voice ring's colour now */
    int64_t _mode_since_us = 0;
    int64_t _boot_started_us = 0;
    int64_t _boot_until_us = 0;
    int64_t _happy_until_us = 0;
    uint32_t _toast_until = 0;

    int _avatar_px = kCanvasPx;   // the canvas size now
    int _avatar_y = 0;            // its centre offset now
    int _big_y = 0;               // full-size centre offset (computed in create)
    int _heard_px = 0;            // shrunk size, while a reply shows
    int _heard_y = 0;             // shrunk centre offset
    int _caption_top = 0;         // caption box top, offset from the centre
    bool _caption_shown = false;
    bool _voice_ring_visible = false;

    int _move_from_px = 0;        // shrink/grow animation endpoints
    int _move_to_px = 0;
    int _move_from_y = 0;
    int _move_to_y = 0;

    char _status[64] = {};
    char _hint[96] = {};
    char _user_text[256] = {};
    char _reply_text[512] = {};

    /* Video avatar (Phase 4.5): the MJPEG clips from /sdcard/avatar/. */
    MuseVideoAvatar _video;
    bool _video_active = false;   /* the video background is on screen now */
    /* Shake -> dizzy: QMI8658 via imu_service, polled from frameTick. */
    int64_t _shake_last_poll_us = 0;
    int _shake_last_sign = 0;               /* sign of the last swing */
    int64_t _shake_swing_us[3] = {};        /* last 3 swing timestamps */
    int _shake_swings = 0;                  /* swings recorded (0..3) */
    int64_t _shake_holdoff_until_us = 0;    /* 1.5 s after a trigger */
    int64_t _shake_cooldown_until_us = 0;   /* 6 s after a trigger */
    int64_t _dizzy_until_us = 0;            /* dizzy clip window (4 s) */
    /* Build #62: caption box height, set in createView. The caption and
     * its scrim share the home centre (screen-centre x, 233 +
     * _caption_top + _cap_box_h/2 y). The state/hint home centres are
     * the compile-time constants kStateCY/kHintCY — never read back from
     * the objects. Build #61 read them live and fed them to a
     * place_centre that was offset by the stored alignment anyway, which
     * put the status text in the middle of the screen and the caption
     * off-screen down-right. */
    int _cap_box_h = 0;
    bool _imu_started = false;
    char _speaking_clip[32] = "speaking";
    char _idle_clip[32] = "gentle";   /* current idle clip (random pool) */
    uint32_t _idle_rotated_at_loops = 0;   /* loops() at last idle rotation */
};

} // namespace esp_brookesia::apps
