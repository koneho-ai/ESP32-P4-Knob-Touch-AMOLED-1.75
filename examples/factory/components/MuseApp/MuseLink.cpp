/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

// Muse Link session (Phase 4.3). See MuseLink.hpp. The command dispatch
// mirrors the SDK's app.c on_ws_command for the commands this board
// supports; the status handling mirrors its on_ws_control_status (minus
// the tunnel, BLE and UI pieces the factory doesn't have).

#include "MuseLink.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "wifi_service.h"

#include "audio_service.h"
#include "board_app.h"
#include "haptic_service.h"
#include "imu_service.h"
#include "knob_service.h"
#include "MuseApp.hpp"

/* minimp3 symbols are renamed (muse_mp3dec_*) — see muse_chat_session.cpp:
 * the factory firmware also links esp_audio_codec, whose prebuilt MP3
 * decoder embeds the same minimp3, so unrenamed definitions collide at
 * link time. minimp3.c applies the same defines; the types are unaffected. */
#define mp3dec_init muse_mp3dec_init
#define mp3dec_decode_frame muse_mp3dec_decode_frame
#include "minimp3.h"
#include "muse_voice_call_core.h"   // muse_vc_resampler_* (linear resampler)

extern "C" {
#include "cJSON.h"
#include "led_status.h"
}
#include "image_fetch.h"
/* The account API header has no extern "C" guard (as vendored); the SDK's
 * own C++ consumer wraps the include the same way (muse_chat_session.cpp). */
extern "C" {
#include "muse_account_api.h"
}
#include "muse_credentials.h"
#include "muse_provisioning.h"
#include "muse_settings.h"
#include "muse_wakeword_glue.h"
#include "noise_control.h"

namespace esp_brookesia::apps {

namespace {

const char *TAG = "muse.link";

// ---- Command results (SDK app.c command_error, verbatim shape) ----

cJSON *command_error(const char *code, const char *message)
{
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", false);
    cJSON *error = cJSON_CreateObject();
    cJSON_AddStringToObject(error, "code", code);
    cJSON_AddStringToObject(error, "message", message);
    cJSON_AddItemToObject(result, "error", error);
    return result;
}

// ---- Image download (SDK app.c draw_url_ctx_t / draw_url_done) ----

struct DrawUrlCtx {
    noise_ctrl_session_generation_t session_generation;
    char request_id[64];
};

void draw_url_done(const image_fetch_result_t *r, void *user)
{
    DrawUrlCtx *ctx = static_cast<DrawUrlCtx *>(user);
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", r->ok);
    if (r->ok) {
        cJSON *payload = cJSON_AddObjectToObject(result, "payload");
        cJSON_AddStringToObject(payload, "format", r->format);
        cJSON_AddNumberToObject(payload, "width", r->width);
        cJSON_AddNumberToObject(payload, "height", r->height);
        cJSON_AddNumberToObject(payload, "scale", r->scale);
        cJSON_AddNumberToObject(payload, "bytes", (double)r->bytes);
        cJSON_AddNumberToObject(payload, "ms", r->ms);
    } else {
        cJSON *error = cJSON_AddObjectToObject(result, "error");
        cJSON_AddStringToObject(error, "code", r->code);
        cJSON_AddStringToObject(error, "message", r->message);
    }
    noise_ctrl_send_command_result(ctx->session_generation, ctx->request_id, result);
    free(ctx);
}

// ---- file.download (OTA avatar clips) ----
//
// Downloads a file over HTTP(S) and stores it as an avatar clip on the
// SD card (/sdcard/avatar/<name>.avi). The board already downloads
// images for display.draw_url; this reuses the same esp_http_client
// transport (same timeouts, redirect and scheme rules as image_fetch)
// but writes the bytes to a temp file instead of decoding them, then
// removes the old clip and renames the temp file over it. FatFs
// rename() does NOT replace an existing file (FR_EXIST), so the remove
// is required; the video player holds the clip open through
// media_reader, and with FF_FS_LOCK=0 the remove is not blocked by the
// open handle — a clip that is open for playback keeps its old content
// until it reopens at the loop end, when it picks up the new clip, so a
// download never corrupts a playing clip.
//
// Only the clip name is caller-controlled: it is validated
// (file_download_name_ok) and the directory and the .avi extension are
// fixed, so a bad name cannot write outside /sdcard/avatar/. One
// download runs at a time, on its own task, so the LVGL and audio
// tasks never block on the network.

struct FileDownloadCtx {
    noise_ctrl_session_generation_t session_generation;
    char request_id[64];
    char *url = nullptr;   // heap copy of the download URL
    char name[33] = {};    // validated clip name, max 32 chars
};

// One file download at a time (same pattern as image_fetch's s_busy).
std::atomic<bool> s_file_download_busy{false};

constexpr int kFileDownloadTimeoutMs = 10000;    // per socket operation
constexpr int kFileDownloadDeadlineMs = 120000;  // whole download
constexpr int kFileDownloadMaxRedirects = 3;
constexpr size_t kFileDownloadMaxBytes = 16 * 1024 * 1024;  // 16 MB cap
constexpr size_t kFileDownloadChunk = 4096;      // read buffer

void file_download_done(FileDownloadCtx *ctx, bool ok, const char *code, const char *message,
                        size_t bytes, int ms)
{
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", ok);
    if (ok) {
        cJSON_AddNumberToObject(result, "bytes", (double)bytes);
        cJSON_AddNumberToObject(result, "ms", ms);
    } else {
        cJSON *error = cJSON_CreateObject();
        cJSON_AddStringToObject(error, "code", code);
        cJSON_AddStringToObject(error, "message", message);
        cJSON_AddItemToObject(result, "error", error);
    }
    noise_ctrl_send_command_result(ctx->session_generation, ctx->request_id, result);
    free(ctx->url);
    free(ctx);
}

// Clip names are only [A-Za-z0-9_-], non-empty, max 32 chars. That rules
// out slashes, ".." and any other path trick, so the destination is
// always /sdcard/avatar/<name>.avi. The hyphen is allowed because the
// idle clips are hyphenated (idle-blink, idle-sway, ...).
bool file_download_name_ok(const char *name)
{
    if (!name || name[0] == '\0') {
        return false;
    }
    size_t len = strlen(name);
    if (len > 32) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

// Opens the URL for reading, following up to kFileDownloadMaxRedirects
// redirects. A redirect must not change the scheme (an HTTPS download
// must not continue in cleartext). Returns the client on HTTP 200 with
// headers fetched; on failure returns nullptr and sets *code / *message
// (the message points at msg, owned by the caller).
esp_http_client_handle_t file_download_open(FileDownloadCtx *ctx, bool https, const char **code,
                                            const char **message, char *msg, size_t msg_len)
{
    esp_http_client_config_t cfg = {};
    cfg.url = ctx->url;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = kFileDownloadTimeoutMs;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 512;
    cfg.disable_auto_redirect = true;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        *code = "out_of_memory";
        *message = "failed to allocate the HTTP client";
        return nullptr;
    }
    for (int i = 0;; i++) {
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            snprintf(msg, msg_len, "could not connect: %s", esp_err_to_name(err));
            *code = "download_failed";
            *message = msg;
            esp_http_client_cleanup(client);
            return nullptr;
        }
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        bool redirect = status == 301 || status == 302 || status == 303 || status == 307 ||
                        status == 308;
        if (!redirect || i == kFileDownloadMaxRedirects) {
            if (status != 200) {
                snprintf(msg, msg_len, "server answered HTTP %d", status);
                *code = "download_failed";
                *message = msg;
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return nullptr;
            }
            return client;
        }
        err = esp_http_client_set_redirection(client);
        esp_http_client_close(client);
        if (err != ESP_OK) {
            snprintf(msg, msg_len, "redirect failed: %s", esp_err_to_name(err));
            *code = "download_failed";
            *message = msg;
            esp_http_client_cleanup(client);
            return nullptr;
        }
        // The redirect target must keep the scheme the fetch was sized for.
        char cur[16] = {};
        if (esp_http_client_get_url(client, cur, sizeof(cur)) != ESP_OK ||
            (https ? strncasecmp(cur, "https://", 8) != 0
                   : strncasecmp(cur, "http://", 7) != 0)) {
            *code = "download_failed";
            *message = "redirect changed scheme";
            esp_http_client_cleanup(client);
            return nullptr;
        }
    }
}

void file_download_task(void *arg)
{
    FileDownloadCtx *ctx = static_cast<FileDownloadCtx *>(arg);
    const int64_t start_us = esp_timer_get_time();
    const int64_t deadline_us = start_us + (int64_t)kFileDownloadDeadlineMs * 1000;
    size_t bytes = 0;
    const char *code = "download_failed";
    const char *message = "download failed";
    char msg[96] = {};
    bool ok = false;

    char tmp_path[64];
    char dest_path[64];
    snprintf(tmp_path, sizeof(tmp_path), "/sdcard/avatar/.%s.avi.tmp", ctx->name);
    snprintf(dest_path, sizeof(dest_path), "/sdcard/avatar/%s.avi", ctx->name);

    FILE *out = fopen(tmp_path, "wb");
    if (!out) {
        code = "io_error";
        message = "cannot write to the SD card";
    } else {
        bool https = strncasecmp(ctx->url, "https://", 8) == 0;
        esp_http_client_handle_t client =
            file_download_open(ctx, https, &code, &message, msg, sizeof(msg));
        if (client) {
            uint8_t *buf = static_cast<uint8_t *>(
                heap_caps_malloc(kFileDownloadChunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            if (!buf) {
                code = "out_of_memory";
                message = "failed to allocate the read buffer";
            } else {
                ok = true;
                while (ok) {
                    if (esp_timer_get_time() > deadline_us) {
                        code = "download_failed";
                        message = "download timed out";
                        ok = false;
                        break;
                    }
                    int n = esp_http_client_read(client, (char *)buf, (int)kFileDownloadChunk);
                    if (n < 0) {
                        code = "download_failed";
                        message = "network error while reading";
                        ok = false;
                        break;
                    }
                    if (n == 0) {
                        break;  // EOF
                    }
                    bytes += (size_t)n;
                    if (bytes > kFileDownloadMaxBytes) {
                        code = "download_failed";
                        message = "file is too large";
                        ok = false;
                        break;
                    }
                    if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
                        code = "io_error";
                        message = "failed writing to the SD card";
                        ok = false;
                        break;
                    }
                }
                heap_caps_free(buf);
            }
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
        }
        // Flush and close the temp file before renaming it over the clip.
        if (fclose(out) != 0 && ok) {
            code = "io_error";
            message = "failed writing to the SD card";
            ok = false;
        }
        // FatFs rename() does NOT replace an existing file: f_rename
        // returns FR_EXIST when the destination already exists (ff.c),
        // so renaming over a clip that is already on the card always
        // fails. Remove the old clip first; the video player holds the
        // clip open through media_reader, and with FF_FS_LOCK=0 the
        // remove is not blocked by the open handle — the player keeps
        // reading the old clusters until it reopens at the loop end,
        // when it picks up the new clip. (This was the "could not
        // replace the clip" failure: the destination existed, not the
        // open file.)
        if (ok && remove(dest_path) != 0 && errno != ENOENT) {
            code = "io_error";
            message = "could not replace the clip";
            ok = false;
        }
        if (ok && rename(tmp_path, dest_path) != 0) {
            code = "io_error";
            message = "could not replace the clip";
            ok = false;
        }
        if (!ok) {
            remove(tmp_path);  // a failed download never leaves a partial clip
        }
    }

    const int ms = (int)((esp_timer_get_time() - start_us) / 1000);
    ESP_LOGI(TAG, "file.download %s: %s %u bytes in %d ms", ok ? "done" : "failed",
             ok ? ctx->name : message, (unsigned)bytes, ms);
    file_download_done(ctx, ok, code, message, bytes, ms);
    s_file_download_busy.store(false);
    vTaskDelete(nullptr);
}

// Starts a file download on its own task. Returns false with code /
// message set when it cannot start (busy, or out of memory). The url
// and name are already validated by the caller.
bool file_download_start(const char *url, const char *name,
                         noise_ctrl_session_generation_t session_generation,
                         const char *request_id, const char **code, const char **message)
{
    bool expected = false;
    if (!s_file_download_busy.compare_exchange_strong(expected, true)) {
        *code = "busy";
        *message = "another file is still downloading";
        return false;
    }
    bool https = strncasecmp(url, "https://", 8) == 0;
    size_t stack = https ? 8192 : 6144;  // TLS handshake runs on the task stack
    // Free internal RAM the download needs before it may start, beyond
    // its stack: HTTP client and socket buffers, plus the mbedTLS record
    // buffers for HTTPS (mbedTLS allocates from PSRAM on this board, so
    // HTTPS only adds a little). Mirrors image_fetch's memory gate.
    size_t need = stack + (https ? 8 * 1024 : 6 * 1024) + 4 * 1024;
    size_t block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < need || block < stack) {
        s_file_download_busy.store(false);
        *code = "out_of_memory";
        *message = https ? "not enough free memory for an HTTPS download; try http://"
                         : "not enough free memory for a download";
        return false;
    }
    FileDownloadCtx *ctx = static_cast<FileDownloadCtx *>(calloc(1, sizeof(*ctx)));
    if (!ctx) {
        s_file_download_busy.store(false);
        *code = "out_of_memory";
        *message = "failed to allocate";
        return false;
    }
    ctx->url = strdup(url);
    if (!ctx->url) {
        free(ctx);
        s_file_download_busy.store(false);
        *code = "out_of_memory";
        *message = "failed to allocate";
        return false;
    }
    ctx->session_generation = session_generation;
    strncpy(ctx->request_id, request_id, sizeof(ctx->request_id) - 1);
    snprintf(ctx->name, sizeof(ctx->name), "%s", name);
    if (xTaskCreate(file_download_task, "file_dl", stack, ctx, 4, nullptr) != pdPASS) {
        free(ctx->url);
        free(ctx);
        s_file_download_busy.store(false);
        *code = "out_of_memory";
        *message = "failed to start the download task";
        return false;
    }
    return true;
}

// ---- voice.configure (SDK main/voice.c voice_configure_command) ----
//
// The factory's audio service is the one volume of the device (0-100,
// saved in NVS, applied immediately), so store_volume + apply_volume
// collapse into audio_service_set_volume; the current volume reads back
// from audio_service_get_volume.

cJSON *voice_configure_command(cJSON *params)
{
    cJSON *volume = cJSON_GetObjectItem(params, "volume");
    const char *why = nullptr;
    if (volume) {
        if (!cJSON_IsNumber(volume) || volume->valueint < 0 || volume->valueint > 100) {
            why = "volume must be 0-100";
        } else if (audio_service_set_volume(volume->valueint) != ESP_OK) {
            why = "volume could not be stored";
        }
    }

    cJSON *result = cJSON_CreateObject();
    if (why) {
        cJSON_AddBoolToObject(result, "ok", false);
        cJSON *error = cJSON_CreateObject();
        cJSON_AddStringToObject(error, "code", "invalid_params");
        cJSON_AddStringToObject(error, "message", why);
        cJSON_AddItemToObject(result, "error", error);
        return result;
    }
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddNumberToObject(result, "volume", audio_service_get_volume());
    return result;
}

// ---- wakeword.disable (SDK app.c wakeword_disable_command) ----
//
// Only disables: the glue's set_enabled(false) saves the opt-out to NVS
// even when the wake task never started, and status() reports the
// persisted state. Only someone at the device can turn it back on.

cJSON *wakeword_disable_command()
{
    muse_wakeword_set_enabled(false);
    MuseWakewordStatus st{};
    muse_wakeword_status(&st);
    cJSON *result = cJSON_CreateObject();
    cJSON *payload = cJSON_CreateObject();
    if (!result || !payload) {
        cJSON_Delete(result);
        cJSON_Delete(payload);
        return command_error("out_of_memory", "failed to allocate wake word result");
    }
    cJSON_AddBoolToObject(payload, "enabled", st.enabled);
    cJSON_AddBoolToObject(payload, "listening", st.listening);
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddItemToObject(result, "payload", payload);
    return result;
}

// ---- display.show_text ----
//
// Shows text on the screen as a full-screen overlay over the avatar,
// rendered by LVGL (large centred wrapped text) through the led_status
// shim, mirroring the image overlay's dismissal: a tap, or
// display.show_animation, brings the avatar back. duration_ms > 0
// dismisses it automatically after that time.

cJSON *display_show_text_command(cJSON *params)
{
    cJSON *text = cJSON_GetObjectItem(params, "text");
    cJSON *duration = cJSON_GetObjectItem(params, "duration_ms");
    if (!cJSON_IsString(text) || !text->valuestring || !text->valuestring[0]) {
        return command_error("missing_param", "text is required");
    }
    uint32_t duration_ms = 0;
    if (duration) {
        if (!cJSON_IsNumber(duration) || duration->valueint < 0) {
            return command_error("invalid_params", "duration_ms must be >= 0");
        }
        duration_ms = (uint32_t)duration->valueint;
    }
    if (!led_status_show_text(text->valuestring, duration_ms)) {
        return command_error("no_display", "the display is not available");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    return result;
}

// ---- sensors.read ----
//
// The board's live sensors, in the SDK's sensors.read shape (each
// reading with a value and a unit; null when it has no reading). The
// P4's sensors are the QMI8658 IMU (accel, gyro, temperature) and the
// rotary knob (cumulative position since boot, the direction of the
// last turn, and the instant speed of the last detent in detents/sec). The IMU only samples while the Muse app is visible
// (MuseUi starts it), so its readings are null when the app is down.

cJSON *sensors_read_command()
{
    cJSON *result = cJSON_CreateObject();
    cJSON *payload = cJSON_CreateObject();
    if (!result || !payload) {
        cJSON_Delete(result);
        cJSON_Delete(payload);
        return command_error("out_of_memory", "failed to allocate sensor result");
    }
    imu_sample_t sample{};
    bool imu_ok = imu_service_get(&sample) == ESP_OK;
    if (imu_ok) {
        cJSON *accel = cJSON_AddObjectToObject(payload, "accel");
        cJSON_AddNumberToObject(accel, "x", sample.accel[0]);
        cJSON_AddNumberToObject(accel, "y", sample.accel[1]);
        cJSON_AddNumberToObject(accel, "z", sample.accel[2]);
        cJSON_AddStringToObject(accel, "unit", "g");
        cJSON *gyro = cJSON_AddObjectToObject(payload, "gyro");
        cJSON_AddNumberToObject(gyro, "x", sample.gyro[0]);
        cJSON_AddNumberToObject(gyro, "y", sample.gyro[1]);
        cJSON_AddNumberToObject(gyro, "z", sample.gyro[2]);
        cJSON_AddStringToObject(gyro, "unit", "deg/s");
        cJSON *temp = cJSON_AddObjectToObject(payload, "temperature");
        cJSON_AddNumberToObject(temp, "value", sample.temperature);
        cJSON_AddStringToObject(temp, "unit", "C");
    } else {
        cJSON_AddNullToObject(payload, "accel");
        cJSON_AddNullToObject(payload, "gyro");
        cJSON_AddNullToObject(payload, "temperature");
    }
    cJSON *knob = cJSON_AddObjectToObject(payload, "knob");
    cJSON_AddNumberToObject(knob, "position", knob_service_position());
    cJSON_AddNumberToObject(knob, "direction", knob_service_last_direction());
    cJSON_AddNumberToObject(knob, "speed_dps", knob_service_last_speed_dps());
    cJSON_AddStringToObject(knob, "unit", "steps");
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddItemToObject(result, "payload", payload);
    return result;
}

// ---- file.read / file.write (SD card text files) ----

constexpr size_t kSdTextMaxBytes = 64 * 1024;   // 64 KB cap, both directions

// The path must stay under /sdcard/ and must not contain ".." (any
// occurrence is rejected, so no traversal trick can escape the card).
bool sd_path_ok(const char *path)
{
    if (!path || strncmp(path, "/sdcard/", 8) != 0) {
        return false;
    }
    if (path[8] == '\0') {
        return false;   // "/sdcard/" itself is a directory, not a file
    }
    return strstr(path, "..") == nullptr;
}

// Compact UTF-8 validation: every byte must belong to a well-formed
// sequence (no overlong forms, no surrogates, no bytes past U+10FFFF).
// A NUL byte fails it too, so binary files are rejected as not_text.
bool utf8_valid(const uint8_t *data, size_t len)
{
    size_t i = 0;
    while (i < len) {
        uint8_t c = data[i];
        if (c == 0) {
            return false;
        }
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t extra = 0;
        uint32_t cp = 0;
        uint32_t min_cp = 0;
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1F;
            min_cp = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0F;
            min_cp = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07;
            min_cp = 0x10000;
        } else {
            return false;
        }
        if (i + extra >= len) {
            return false;
        }
        for (size_t k = 1; k <= extra; k++) {
            uint8_t cc = data[i + k];
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (cp < min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

// Creates every parent directory of path that lies under /sdcard/
// (e.g. /sdcard/a/b/c.txt creates /sdcard/a and /sdcard/a/b).
// Directories that already exist are fine.
bool sd_mkdir_parents(const char *path)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", path);
    for (char *slash = strchr(buf + 8, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        if (mkdir(buf, 0777) != 0 && errno != EEXIST) {
            return false;
        }
        *slash = '/';
    }
    return true;
}

cJSON *file_read_command(cJSON *params)
{
    cJSON *path = cJSON_GetObjectItem(params, "path");
    if (!cJSON_IsString(path) || !path->valuestring || !path->valuestring[0]) {
        return command_error("missing_param", "path is required");
    }
    if (!sd_path_ok(path->valuestring)) {
        return command_error("invalid_params", "path must be a file under /sdcard/ without '..'");
    }
    FILE *f = fopen(path->valuestring, "rb");
    if (!f) {
        return command_error("not_found", "cannot open the file");
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return command_error("io_error", "cannot read the file");
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return command_error("io_error", "cannot read the file");
    }
    if ((size_t)size > kSdTextMaxBytes) {
        fclose(f);
        return command_error("too_large", "file is larger than 64 KB");
    }
    rewind(f);
    char *buf = static_cast<char *>(malloc((size_t)size + 1));
    if (!buf) {
        fclose(f);
        return command_error("out_of_memory", "failed to allocate");
    }
    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (n != (size_t)size) {
        free(buf);
        return command_error("io_error", "cannot read the file");
    }
    buf[n] = '\0';
    if (!utf8_valid(reinterpret_cast<const uint8_t *>(buf), n)) {
        free(buf);
        return command_error("not_text", "file is not valid UTF-8 text");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "path", path->valuestring);
    cJSON_AddNumberToObject(result, "bytes", (double)n);
    cJSON_AddStringToObject(result, "content", buf);
    free(buf);
    return result;
}

cJSON *file_write_command(cJSON *params)
{
    cJSON *path = cJSON_GetObjectItem(params, "path");
    cJSON *content = cJSON_GetObjectItem(params, "content");
    cJSON *append = cJSON_GetObjectItem(params, "append");
    if (!cJSON_IsString(path) || !path->valuestring || !path->valuestring[0]) {
        return command_error("missing_param", "path is required");
    }
    if (!cJSON_IsString(content) || !content->valuestring) {
        return command_error("missing_param", "content is required");
    }
    if (!sd_path_ok(path->valuestring)) {
        return command_error("invalid_params", "path must be a file under /sdcard/ without '..'");
    }
    size_t len = strlen(content->valuestring);
    if (len > kSdTextMaxBytes) {
        return command_error("too_large", "content is larger than 64 KB");
    }
    bool do_append = cJSON_IsTrue(append);
    if (!sd_mkdir_parents(path->valuestring)) {
        return command_error("io_error", "cannot create the parent directory");
    }
    FILE *f = fopen(path->valuestring, do_append ? "ab" : "wb");
    if (!f) {
        return command_error("io_error", "cannot open the file for writing");
    }
    bool ok = len == 0 || fwrite(content->valuestring, 1, len, f) == len;
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok) {
        return command_error("io_error", "failed writing to the SD card");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "path", path->valuestring);
    cJSON_AddNumberToObject(result, "bytes", (double)len);
    return result;
}

// ---- display.set_brightness ----
//
// The AMOLED panel's hardware brightness (DSI Write Display Brightness,
// 0x51) via board_app, 0-100. Persisted in NVS namespace "museapp"
// (the app's own namespace) so it survives a reboot, and applied at
// startup from MuseLink::init. Called without brightness, it reports
// the current value.

constexpr const char *kBrightnessNvsNs = "museapp";
constexpr const char *kBrightnessNvsKey = "brightness";

bool brightness_load_saved(int *out)
{
    nvs_handle_t nvs;
    if (nvs_open(kBrightnessNvsNs, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    int32_t value = 0;
    bool ok = nvs_get_i32(nvs, kBrightnessNvsKey, &value) == ESP_OK && value >= 0 && value <= 100;
    nvs_close(nvs);
    if (ok) {
        *out = (int)value;
    }
    return ok;
}

void brightness_apply_saved()
{
    int saved = 0;
    if (brightness_load_saved(&saved)) {
        if (board_display_brightness_set(saved) == ESP_OK) {
            ESP_LOGI(TAG, "brightness restored to %d%%", saved);
        }
    }
}

cJSON *display_set_brightness_command(cJSON *params)
{
    cJSON *brightness = cJSON_GetObjectItem(params, "brightness");
    if (brightness) {
        if (!cJSON_IsNumber(brightness) || brightness->valueint < 0 || brightness->valueint > 100) {
            return command_error("invalid_params", "brightness must be 0-100");
        }
        if (board_display_brightness_set(brightness->valueint) != ESP_OK) {
            return command_error("no_display", "the display is not available");
        }
        nvs_handle_t nvs;
        if (nvs_open(kBrightnessNvsNs, NVS_READWRITE, &nvs) == ESP_OK) {
            if (nvs_set_i32(nvs, kBrightnessNvsKey, brightness->valueint) == ESP_OK) {
                nvs_commit(nvs);
            }
            nvs_close(nvs);
        }
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddNumberToObject(result, "brightness", board_display_brightness_get());
    return result;
}

// ---- display.sleep / display.wake ----
//
// Sleep turns the screen off by setting the panel brightness to 0
// (the same DSI command board_display_backlight_off uses); the app
// keeps running and only the display goes dark. Wake restores the
// brightness that was active before sleep. Both are idempotent:
// sleeping twice keeps the saved brightness, waking twice is a no-op.
// The saved brightness is deliberately not persisted: after a reboot
// the display comes up at the persisted brightness instead.

int s_sleep_saved_brightness = -1;   // -1: awake; >= 0: asleep, restore this

cJSON *display_sleep_command()
{
    if (s_sleep_saved_brightness >= 0) {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        return result;
    }
    s_sleep_saved_brightness = board_display_brightness_get();
    if (board_display_brightness_set(0) != ESP_OK) {
        s_sleep_saved_brightness = -1;
        return command_error("no_display", "the display is not available");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    return result;
}

cJSON *display_wake_command()
{
    if (s_sleep_saved_brightness < 0) {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        return result;
    }
    const int restore = s_sleep_saved_brightness;
    s_sleep_saved_brightness = -1;
    if (board_display_brightness_set(restore) != ESP_OK) {
        return command_error("no_display", "the display is not available");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    return result;
}

// ---- display.show_qr ----
//
// Renders a QR code for the text on the 466x466 screen (Nayuki
// qrcodegen, ECC medium) through the QR overlay in MuseUi: a white
// full-screen overlay with the code centred. Hides the avatar like
// display.draw_url / show_text. Dismissed by a tap or by
// display.show_animation. Text is capped at 512 chars so the code
// stays within version 40 and the canvas stays on screen.

cJSON *display_show_qr_command(cJSON *params)
{
    cJSON *text = cJSON_GetObjectItem(params, "text");
    if (!cJSON_IsString(text) || !text->valuestring || !text->valuestring[0]) {
        return command_error("missing_param", "text is required");
    }
    if (strlen(text->valuestring) > 512) {
        return command_error("invalid_params", "text is too long (max 512 chars)");
    }
    if (!led_status_show_qr(text->valuestring)) {
        return command_error("no_display", "the display is not available");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    return result;
}

// ---- file.list / file.delete (SD card) ----
//
// file.list lists a directory under /sdcard/ ("/sdcard/" itself is
// allowed); file.delete removes a file, or an empty directory. Both
// reuse sd_path_ok's rule (under /sdcard/, no "..").

bool sd_dir_path_ok(const char *path)
{
    if (!path || strncmp(path, "/sdcard/", 8) != 0) {
        return false;
    }
    // "/sdcard/" itself is a directory; anything longer must not be
    // just the prefix either.
    if (path[8] == '\0') {
        return true;
    }
    return strstr(path, "..") == nullptr;
}

int compare_file_names(const void *a, const void *b)
{
    const char * const *sa = (const char * const *)a;
    const char * const *sb = (const char * const *)b;
    return strcmp(*sa, *sb);
}

cJSON *file_list_command(cJSON *params)
{
    cJSON *path = cJSON_GetObjectItem(params, "path");
    if (!cJSON_IsString(path) || !path->valuestring || !path->valuestring[0]) {
        return command_error("missing_param", "path is required");
    }
    if (!sd_dir_path_ok(path->valuestring)) {
        return command_error("invalid_params", "path must be a directory under /sdcard/ without '..'");
    }
    DIR *dir = opendir(path->valuestring);
    if (!dir) {
        return command_error(errno == ENOENT ? "not_found" : "io_error",
                             errno == ENOENT ? "no such directory" : "cannot open the directory");
    }
    // Collect names first (cap 200, sorted), then stat each one.
    constexpr size_t kFileListMax = 200;
    char *names[kFileListMax];
    size_t count = 0;
    bool truncated = false;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (count >= kFileListMax) {
            truncated = true;
            continue;
        }
        names[count] = strdup(entry->d_name);
        if (!names[count]) {
            truncated = true;
            continue;
        }
        count++;
    }
    closedir(dir);
    qsort(names, count, sizeof(char *), compare_file_names);
    cJSON *result = cJSON_CreateObject();
    cJSON *files = cJSON_CreateArray();
    if (!result || !files) {
        for (size_t i = 0; i < count; i++) {
            free(names[i]);
        }
        cJSON_Delete(result);
        cJSON_Delete(files);
        return command_error("out_of_memory", "failed to allocate");
    }
    for (size_t i = 0; i < count; i++) {
        char full[300];
        snprintf(full, sizeof(full), "%s%s%s", path->valuestring,
                 path->valuestring[strlen(path->valuestring) - 1] == '/' ? "" : "/", names[i]);
        struct stat st{};
        cJSON *file = cJSON_CreateObject();
        if (!file) {
            continue;
        }
        cJSON_AddStringToObject(file, "name", names[i]);
        if (stat(full, &st) == 0) {
            cJSON_AddNumberToObject(file, "size", (double)st.st_size);
            cJSON_AddBoolToObject(file, "is_dir", S_ISDIR(st.st_mode));
        } else {
            cJSON_AddNumberToObject(file, "size", 0);
            cJSON_AddBoolToObject(file, "is_dir", false);
        }
        cJSON_AddItemToArray(files, file);
        free(names[i]);
    }
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "path", path->valuestring);
    cJSON_AddItemToObject(result, "files", files);
    if (truncated) {
        cJSON_AddBoolToObject(result, "truncated", true);
    }
    return result;
}

cJSON *file_delete_command(cJSON *params)
{
    cJSON *path = cJSON_GetObjectItem(params, "path");
    if (!cJSON_IsString(path) || !path->valuestring || !path->valuestring[0]) {
        return command_error("missing_param", "path is required");
    }
    if (!sd_dir_path_ok(path->valuestring) || strcmp(path->valuestring, "/sdcard/") == 0) {
        return command_error("invalid_params", "path must be under /sdcard/ without '..'");
    }
    struct stat st{};
    if (stat(path->valuestring, &st) != 0) {
        return command_error("not_found", "no such file or directory");
    }
    if (S_ISDIR(st.st_mode)) {
        if (rmdir(path->valuestring) != 0) {
            if (errno == ENOTEMPTY || errno == EEXIST) {
                return command_error("invalid_params", "directory is not empty");
            }
            return command_error("io_error", "cannot remove the directory");
        }
    } else {
        if (remove(path->valuestring) != 0) {
            return command_error("io_error", "cannot delete the file");
        }
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "path", path->valuestring);
    return result;
}

// ---- device.reboot / device.info ----
//
// reboot answers {ok:true} first, then restarts the board after a
// short delay so the reply has a chance to go out (a one-shot timer:
// the result is sent by the Link layer after this callback returns).
// The backend may or may not deliver the reply before the reboot —
// that is expected.
// device.info reports the board's current state. The Link session
// only exists while the Muse app is visible, so the app answering is
// always Muse. A value that cannot be read is null, not a failure.

void reboot_timer_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

cJSON *device_reboot_command()
{
    static esp_timer_handle_t s_reboot_timer = nullptr;
    if (!s_reboot_timer) {
        const esp_timer_create_args_t args = {
            .callback = reboot_timer_cb,
            .name = "reboot",
        };
        if (esp_timer_create(&args, &s_reboot_timer) != ESP_OK) {
            return command_error("out_of_memory", "cannot schedule the reboot");
        }
    }
    esp_timer_start_once(s_reboot_timer, 500 * 1000);
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    return result;
}

cJSON *device_info_command()
{
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        return command_error("out_of_memory", "failed to allocate");
    }
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "app", "Muse");
    const esp_app_desc_t *desc = esp_app_get_description();
    cJSON_AddStringToObject(result, "version", desc ? desc->version : "unknown");
    cJSON_AddNumberToObject(result, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    wifi_service_info_t wifi_info{};
    wifi_service_get_info(&wifi_info);
    if (wifi_info.ssid[0]) {
        cJSON_AddStringToObject(result, "wifi_ssid", wifi_info.ssid);
    } else {
        cJSON_AddNullToObject(result, "wifi_ssid");
    }
    if (wifi_info.ip[0]) {
        cJSON_AddStringToObject(result, "ip", wifi_info.ip);
    } else {
        cJSON_AddNullToObject(result, "ip");
    }
    struct statvfs st{};
    if (statvfs("/sdcard", &st) == 0) {
        cJSON_AddNumberToObject(result, "sd_free_bytes", (double)st.f_bfree * (double)st.f_bsize);
        cJSON_AddNumberToObject(result, "sd_total_bytes", (double)st.f_blocks * (double)st.f_bsize);
    } else {
        cJSON_AddNullToObject(result, "sd_free_bytes");
        cJSON_AddNullToObject(result, "sd_total_bytes");
    }
    cJSON_AddNumberToObject(result, "heap_free",
                            (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(result, "psram_free",
                            (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return result;
}

// ---- haptics.play ----
//
// The board's vibration motor is on/off only (DRV8837, no PWM), so
// "intensity" is timing: a stronger feel is a longer on-time — the
// knob clicks use the same trick (a stronger click is a longer kick).
// Patterns alternate on/off times starting with on; each on-time is
// capped at HAPTIC_MAX_ON_MS (500 ms) by the service. The presets
// are shared with notify.alert, which maps its urgency levels onto
// them (info->soft, normal->pulse, urgent->double, critical->triple).

struct HapticPreset {
    const char *name;
    uint16_t pattern[5];
    size_t count;
};

const HapticPreset kHapticPresets[] = {
    {"tap",    {60},                     1},
    {"pulse",  {150},                    1},
    {"long",   {500},                    1},
    {"double", {150, 120, 150},          3},
    {"triple", {150, 120, 150, 120, 150}, 5},
    {"soft",   {40},                     1},
    {"strong", {500, 100, 300},          3},
};

const HapticPreset *haptics_preset(const char *name)
{
    for (const auto &p : kHapticPresets) {
        if (strcmp(p.name, name) == 0) {
            return &p;
        }
    }
    return nullptr;
}

// Builds the on/off pattern for a preset, applying the optional
// intensity (0-100, scales the on-times from 0.3x to 1.0x) and
// duration_ms (replaces the on-times) overrides. intensity and
// duration_ms are -1 when not given. Returns false for an unknown
// preset.
bool haptics_build_pattern(const char *name, int intensity, int duration_ms, uint16_t *out,
                           size_t *out_count)
{
    const HapticPreset *preset = haptics_preset(name);
    if (!preset) {
        return false;
    }
    const float factor = intensity < 0 ? 1.0f : 0.3f + 0.7f * (intensity / 100.0f);
    for (size_t i = 0; i < preset->count; i++) {
        uint16_t ms = preset->pattern[i];
        if ((i % 2) == 0) {   // on-time
            if (duration_ms >= 0) {
                ms = (uint16_t)duration_ms;
            } else {
                ms = (uint16_t)(ms * factor);
            }
            if (ms < 20) {
                ms = 20;   // the motor needs ~30 ms to spin up
            }
            if (ms > HAPTIC_MAX_ON_MS) {
                ms = HAPTIC_MAX_ON_MS;
            }
        }
        out[i] = ms;
    }
    *out_count = preset->count;
    return true;
}

cJSON *haptics_play_command(cJSON *params)
{
    cJSON *preset = cJSON_GetObjectItem(params, "preset");
    if (!cJSON_IsString(preset) || !preset->valuestring || !preset->valuestring[0]) {
        return command_error("missing_param", "preset is required");
    }
    int intensity = -1;
    cJSON *intensity_json = cJSON_GetObjectItem(params, "intensity");
    if (intensity_json) {
        if (!cJSON_IsNumber(intensity_json) || intensity_json->valueint < 0 ||
            intensity_json->valueint > 100) {
            return command_error("invalid_params", "intensity must be 0-100");
        }
        intensity = intensity_json->valueint;
    }
    int duration_ms = -1;
    cJSON *duration_json = cJSON_GetObjectItem(params, "duration_ms");
    if (duration_json) {
        if (!cJSON_IsNumber(duration_json) || duration_json->valueint < 0) {
            return command_error("invalid_params", "duration_ms must be >= 0");
        }
        duration_ms = duration_json->valueint;
    }
    uint16_t pattern[HAPTIC_MAX_STEPS];
    size_t count = 0;
    if (!haptics_build_pattern(preset->valuestring, intensity, duration_ms, pattern, &count)) {
        return command_error("invalid_params",
                             "unknown preset (tap, pulse, long, double, triple, soft, strong)");
    }
    if (haptic_play(pattern, count) != ESP_OK) {
        return command_error("unavailable", "the haptic motor is not available");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "preset", preset->valuestring);
    return result;
}

// ---- avatar.emote ----
//
// Play one named mood clip on the avatar for a full loop, then fall
// back to the mode clip (the idle pool in Ready). Reuses the tap
// reaction's one-loop mechanism (MuseUi::playEmote arms it with the
// named clip instead of a random one), so the avatar is never stuck
// on the mood. The mood must be a clip on the SD card; an unknown
// name or a missing file returns invalid_params with the valid list.
cJSON *avatar_emote_command(cJSON *params)
{
    cJSON *mood = cJSON_GetObjectItem(params, "mood");
    if (!cJSON_IsString(mood) || !mood->valuestring || !mood->valuestring[0]) {
        return command_error("missing_param", "mood is required");
    }
    MuseApp *app = MuseApp::instance();
    MuseUi *ui = app ? app->ui() : nullptr;
    if (!ui) {
        return command_error("unavailable", "the Muse app is not showing");
    }
    if (!ui->playEmote(mood->valuestring)) {
        return command_error("invalid_params",
                             "unknown mood (calm, confused, curious, determined, "
                             "dizzy, drowsy, excited, gentle, happy, idle-blink, "
                             "idle-breathe, idle-look, idle-sway, idle-wave, "
                             "laughing, listening, playful, proud, sad, shy, "
                             "sleepy, speaking, spin-calm, spin-dizzy, "
                             "spin-excited, spin-gentle, spin-joy, spin-sleepy, "
                             "surprised, thinking, tickle, waking, working)");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "mood", mood->valuestring);
    return result;
}

// ---- app.list / app.open ----
//
// Switch to another installed app from Link. The apps are enumerated
// at runtime through the system context's manager — ids are never
// hardcoded (install order in main.cpp assigns them sequentially from
// 1, and a CONFIG-disabled app simply isn't installed), and the names
// come from each app's own registration (App::getName). Starting
// another app pauses Muse (it is not closed), so the Link session
// stops while the other app is in front and the agent cannot command
// a return remotely — there is no return in this build.
//
// The switch itself runs on a one-shot timer, not inline: the reply
// to this command is only sent after commandCallback returns, and
// starting the app pauses Muse synchronously — switching inline
// would tear the session down before the reply goes out (same
// reply-first pattern as device.reboot). Opening the app that is
// already in front is a harmless no-op that still replies ok.

systems::base::Context *muse_system_context()
{
    MuseApp *app = MuseApp::instance();
    return app ? app->getSystemContext() : nullptr;
}

systems::base::Manager *muse_app_manager()
{
    systems::base::Context *context = muse_system_context();
    return context ? &context->getManager() : nullptr;
}

// Installed ids are probed from APP_ID_MIN upward, capped so a
// surprise never loops forever. The probe is gap-tolerant: an
// uninstalled id is skipped, not a stop — install order is not
// guaranteed gap-free, and one gap must not hide every app above it.
constexpr int kAppProbeMax = 64;

// Logging tag for the app.open path, so a silent timer failure is
// diagnosable from the serial log instead of returning a lying ok.
static const char *APP_OPEN_TAG = "app_open";

// Case-insensitive name match that also ignores spaces, so "btmusic"
// and "bt music" both match the registered "BT Music".
bool app_name_matches(const char *registered, const char *wanted)
{
    if (!registered || !wanted) {
        return false;
    }
    const unsigned char *r = (const unsigned char *)registered;
    const unsigned char *w = (const unsigned char *)wanted;
    for (;;) {
        while (*r == ' ') {
            r++;
        }
        while (*w == ' ') {
            w++;
        }
        if (*r == '\0' || *w == '\0') {
            return *r == '\0' && *w == '\0';
        }
        if (tolower(*r) != tolower(*w)) {
            return false;
        }
        r++;
        w++;
    }
}

systems::base::App *resolve_app_by_name(systems::base::Manager *manager, const char *name)
{
    for (int id = systems::base::App::APP_ID_MIN;
         id < systems::base::App::APP_ID_MIN + kAppProbeMax; id++) {
        systems::base::App *app = manager->getInstalledApp(id);
        if (!app) {
            continue;
        }
        if (app_name_matches(app->getName(), name)) {
            return app;
        }
    }
    return nullptr;
}

// The installed names, comma-separated, for the unknown-app error —
// built from the installed apps so it can never list one that isn't
// there. Truncates at the buffer end; the list is advisory.
void installed_app_names(systems::base::Manager *manager, char *buf, size_t buf_len)
{
    size_t used = 0;
    buf[0] = '\0';
    for (int id = systems::base::App::APP_ID_MIN;
         id < systems::base::App::APP_ID_MIN + kAppProbeMax; id++) {
        systems::base::App *app = manager->getInstalledApp(id);
        if (!app) {
            continue;
        }
        const char *name = app->getName() ? app->getName() : "";
        int n = snprintf(buf + used, buf_len - used, "%s%s", used ? ", " : "", name);
        if (n < 0 || (size_t)n >= buf_len - used) {
            break;
        }
        used += (size_t)n;
    }
}

cJSON *app_list_command()
{
    systems::base::Manager *manager = muse_app_manager();
    if (!manager) {
        return command_error("unavailable", "the Muse app is not showing");
    }
    systems::base::App *active = manager->getActiveApp();
    cJSON *result = cJSON_CreateObject();
    cJSON *apps = cJSON_AddArrayToObject(result, "apps");
    if (!result || !apps) {
        cJSON_Delete(result);
        return command_error("out_of_memory", "failed to allocate app list");
    }
    for (int id = systems::base::App::APP_ID_MIN;
         id < systems::base::App::APP_ID_MIN + kAppProbeMax; id++) {
        systems::base::App *app = manager->getInstalledApp(id);
        if (!app) {
            continue;
        }
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "id", id);
        cJSON_AddStringToObject(entry, "name", app->getName() ? app->getName() : "");
        cJSON_AddBoolToObject(entry, "active", app == active);
        cJSON_AddItemToArray(apps, entry);
    }
    cJSON_AddBoolToObject(result, "ok", true);
    return result;
}

static int s_app_open_target_id = -1;
// The pending switch, if any — a second app.open while one is armed
// fails loudly (timer_failed) instead of queueing a second switch,
// the same behaviour #67 had with esp_timer_start_once.
static lv_timer_t *s_app_open_timer = nullptr;

void app_open_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    // One-shot (repeat_count 1): LVGL deletes the timer after this
    // callback returns, so clear the pending marker first.
    s_app_open_timer = nullptr;
    int target_id = s_app_open_target_id;
    s_app_open_target_id = -1;
    ESP_LOGI(APP_OPEN_TAG, "timer fired, target id %d", target_id);
    systems::base::Context *context = muse_system_context();
    if (!context || target_id < systems::base::App::APP_ID_MIN) {
        ESP_LOGW(APP_OPEN_TAG, "abort: context %s, target id %d",
                 context ? "ok" : "null", target_id);
        return;
    }
    // This runs on the LVGL task (16 KB stack), not the ESP timer task
    // (3,584 bytes) — the switch drives processAppRun →
    // processAppPause (stopLink, closeTurn, audio shutdown) plus the
    // target's full LVGL UI creation, far more than the timer task's
    // stack; running it there overflowed and panicked the chip (the
    // build #67 crash). No display lock: the callback is already on
    // the LVGL task, and the lock is only for LVGL access from other
    // tasks. Nothing in the synchronous pause path re-takes the lock
    // (pause only queues AppHidden; the Link teardown runs later on
    // the control task).
    systems::base::Context::AppEventData event = {
        .id = target_id,
        .type = systems::base::Context::AppEventType::START,
        .data = nullptr,
    };
    bool sent = context->sendAppEvent(&event);
    ESP_LOGI(APP_OPEN_TAG, "sendAppEvent START id %d: %s", target_id,
             sent ? "ok" : "failed");
}

cJSON *app_open_command(cJSON *params)
{
    cJSON *app_param = cJSON_GetObjectItem(params, "app");
    if (!app_param || (cJSON_IsString(app_param) &&
                       (!app_param->valuestring || !app_param->valuestring[0]))) {
        return command_error("missing_param", "app is required");
    }
    if (!cJSON_IsString(app_param) && !cJSON_IsNumber(app_param)) {
        return command_error("invalid_params", "app must be a name or an id");
    }
    systems::base::Manager *manager = muse_app_manager();
    if (!manager) {
        return command_error("unavailable", "the Muse app is not showing");
    }
    systems::base::App *target = nullptr;
    if (cJSON_IsNumber(app_param)) {
        int id = app_param->valueint;
        if (manager->checkAppID_Valid(id)) {
            target = manager->getInstalledApp(id);
        }
    } else {
        // A numeric string is an id; anything else is a name.
        char *end = nullptr;
        long id = strtol(app_param->valuestring, &end, 10);
        if (end && *end == '\0' && id > 0 && id < 1000 &&
            manager->checkAppID_Valid((int)id)) {
            target = manager->getInstalledApp((int)id);
        } else {
            target = resolve_app_by_name(manager, app_param->valuestring);
        }
    }
    if (!target) {
        char names[256];
        installed_app_names(manager, names, sizeof(names));
        // Say what was asked for, not just what exists — the old
        // "unknown app (<list>)" gave no clue which name failed.
        char asked[64];
        if (cJSON_IsString(app_param) && app_param->valuestring) {
            snprintf(asked, sizeof(asked), "'%s'", app_param->valuestring);
        } else {
            snprintf(asked, sizeof(asked), "%d", app_param->valueint);
        }
        char msg[320];
        snprintf(msg, sizeof(msg), "unknown app %s (%s)", asked, names);
        return command_error("invalid_params", msg);
    }
    const char *name = target->getName() ? target->getName() : "";
    int id = target->getId();
    // Already in front: nothing to do, still a success.
    if (manager->getActiveApp() == target) {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        cJSON_AddStringToObject(result, "app", name);
        cJSON_AddNumberToObject(result, "id", id);
        return result;
    }
    // A switch is already armed: fail loudly rather than queue a
    // second one (same behaviour #67 had with esp_timer_start_once).
    if (s_app_open_timer) {
        return command_error("timer_failed", "an app switch is already pending");
    }
    s_app_open_target_id = id;
    // LVGL one-shot timer — the switch runs on the LVGL task (16 KB
    // stack). The old esp_timer ran it on the ESP timer task (3,584
    // bytes), whose stack overflowed and panicked the chip (the build
    // #67 crash): the synchronous switch drives processAppRun →
    // processAppPause plus the target's full LVGL UI creation. Same
    // one-shot pattern as the show_text / call-ended timers.
    lv_timer_t *timer = lv_timer_create(app_open_timer_cb, 500, nullptr);
    if (!timer) {
        ESP_LOGW(APP_OPEN_TAG, "lv_timer_create failed, target id %d", id);
        return command_error("timer_failed", "cannot schedule the app switch");
    }
    lv_timer_set_repeat_count(timer, 1);
    s_app_open_timer = timer;
    ESP_LOGI(APP_OPEN_TAG, "armed for id %d (%s), firing in 500 ms", id, name);
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "app", name);
    cJSON_AddNumberToObject(result, "id", id);
    return result;
}

// ---- voice.play_url ----
//
// Downloads an MP3 from a URL and plays it through the speaker. The
// download mirrors file.download's esp_http_client transport (same
// timeouts, redirect and scheme rules) into a temp file on the SD
// card; playback decodes it with the vendored minimp3 (the same decoder
// the TTS path uses), resamples to the device rate with the session's
// linear resampler, and writes stereo PCM through a dedicated audio
// client — the same audio service the session uses, so acquiring it
// preempts a turn's audio cleanly (the session's preempt callback
// stops its own playback) and releasing it lets the session take audio
// back. One playback at a time; a second call while playing returns
// "busy". The temp file is deleted when playback ends, whatever the
// outcome.

struct VoicePlayCtx {
    noise_ctrl_session_generation_t session_generation;
    char request_id[64];
    char *url = nullptr;   // heap copy of the audio URL
};

// One playback at a time (same pattern as file.download's s_busy).
std::atomic<bool> s_voice_play_busy{false};
// Set when another client takes audio over mid-playback (the play
// loop exits cleanly instead of writing into a lost client).
std::atomic<bool> s_voice_play_stop{false};
// Set by voice.stop (a user-initiated stop); the preempt callback only
// sets s_voice_play_stop. The play task reports "stopped" for the
// former and "audio output was taken over" for the latter.
std::atomic<bool> s_voice_play_user_stop{false};
audio_client_handle_t s_voice_play_client = nullptr;   // registered lazily

constexpr int kVoicePlayTimeoutMs = 10000;    // per socket operation
constexpr int kVoicePlayDeadlineMs = 120000;  // whole download
constexpr int kVoicePlayMaxRedirects = 3;
constexpr size_t kVoicePlayMaxBytes = 16 * 1024 * 1024;  // 16 MB cap
constexpr size_t kVoicePlayChunk = 4096;      // read buffer
constexpr uint32_t kVoicePlayOutRate = 24000;   // device audio rate
constexpr const char *kVoicePlayTmp = "/sdcard/.play_url.mp3.tmp";
constexpr size_t kVoicePlayMp3Hold = 1441 + 4;  // largest MP3 frame + next header

void voice_play_done(VoicePlayCtx *ctx, bool ok, const char *code, const char *message,
                     int ms)
{
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", ok);
    if (ok) {
        cJSON_AddNumberToObject(result, "ms", ms);
    } else {
        cJSON *error = cJSON_CreateObject();
        cJSON_AddStringToObject(error, "code", code);
        cJSON_AddStringToObject(error, "message", message);
        cJSON_AddItemToObject(result, "error", error);
    }
    noise_ctrl_send_command_result(ctx->session_generation, ctx->request_id, result);
    free(ctx->url);
    free(ctx);
}

void voice_play_preempt(audio_client_handle_t client, void *user_ctx)
{
    (void)client;
    (void)user_ctx;
    s_voice_play_stop.store(true);
}

// Downloads the URL into the already-open temp file. Mirrors
// file_download_open + the file.download read loop (same timeouts,
// redirect and scheme rules); returns false with code / message set.
bool voice_play_download(VoicePlayCtx *ctx, FILE *out, size_t *bytes_out, const char **code,
                         const char **message, char *msg, size_t msg_len,
                         int64_t deadline_us)
{
    bool https = strncasecmp(ctx->url, "https://", 8) == 0;
    esp_http_client_config_t cfg = {};
    cfg.url = ctx->url;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = kVoicePlayTimeoutMs;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 512;
    cfg.disable_auto_redirect = true;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        *code = "out_of_memory";
        *message = "failed to allocate the HTTP client";
        return false;
    }
    bool ok = false;
    for (int i = 0;; i++) {
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            snprintf(msg, msg_len, "could not connect: %s", esp_err_to_name(err));
            *code = "download_failed";
            *message = msg;
            break;
        }
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        bool redirect = status == 301 || status == 302 || status == 303 || status == 307 ||
                        status == 308;
        if (!redirect || i == kVoicePlayMaxRedirects) {
            if (status != 200) {
                snprintf(msg, msg_len, "server answered HTTP %d", status);
                *code = "download_failed";
                *message = msg;
                esp_http_client_close(client);
                break;
            }
            ok = true;   // HTTP 200: fall through to the read loop below
            break;
        }
        err = esp_http_client_set_redirection(client);
        esp_http_client_close(client);
        if (err != ESP_OK) {
            snprintf(msg, msg_len, "redirect failed: %s", esp_err_to_name(err));
            *code = "download_failed";
            *message = msg;
            break;
        }
        char cur[16] = {};
        if (esp_http_client_get_url(client, cur, sizeof(cur)) != ESP_OK ||
            (https ? strncasecmp(cur, "https://", 8) != 0
                   : strncasecmp(cur, "http://", 7) != 0)) {
            *code = "download_failed";
            *message = "redirect changed scheme";
            break;
        }
    }
    if (!ok) {
        esp_http_client_cleanup(client);
        return false;
    }
    uint8_t *buf = static_cast<uint8_t *>(
        heap_caps_malloc(kVoicePlayChunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buf) {
        *code = "out_of_memory";
        *message = "failed to allocate the read buffer";
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    size_t bytes = 0;
    ok = true;
    while (ok) {
        if (s_voice_play_stop.load()) {
            // voice.stop while the download is still running: abort
            // promptly instead of downloading a file nobody will play.
            *code = "stopped";
            *message = "playback stopped";
            ok = false;
            break;
        }
        if (esp_timer_get_time() > deadline_us) {
            *code = "download_failed";
            *message = "download timed out";
            ok = false;
            break;
        }
        int n = esp_http_client_read(client, (char *)buf, (int)kVoicePlayChunk);
        if (n < 0) {
            *code = "download_failed";
            *message = "network error while reading";
            ok = false;
            break;
        }
        if (n == 0) {
            break;   // EOF
        }
        bytes += (size_t)n;
        if (bytes > kVoicePlayMaxBytes) {
            *code = "download_failed";
            *message = "file is too large";
            ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
            *code = "io_error";
            *message = "failed writing to the SD card";
            ok = false;
            break;
        }
    }
    heap_caps_free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (ok) {
        *bytes_out = bytes;
    }
    return ok;
}

// Decodes the MP3 temp file and plays it through the (already acquired)
// audio client. Returns false with code / message set when nothing
// could be played, or when playback was preempted / timed out.
bool voice_play_decode(FILE *f, audio_client_handle_t client, const char **code,
                       const char **message, int64_t deadline_us, uint64_t *frames_out)
{
    // Sliding MP3 window (the session's decode() pattern): minimp3 only
    // takes a frame once it can see the next one's header, so until EOF
    // the last kVoicePlayMp3Hold bytes are held back for more to arrive.
    constexpr size_t kMp3Buf = 16384;
    uint8_t *mp3 = static_cast<uint8_t *>(heap_caps_malloc(kMp3Buf, MALLOC_CAP_SPIRAM));
    int16_t *pcm = static_cast<int16_t *>(heap_caps_malloc(
        MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    int16_t *mono = static_cast<int16_t *>(heap_caps_malloc(
        (MINIMP3_MAX_SAMPLES_PER_FRAME / 2) * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    int16_t *resampled = static_cast<int16_t *>(heap_caps_malloc(
        4096 * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    int16_t *stereo = static_cast<int16_t *>(heap_caps_malloc(
        8192 * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!mp3 || !pcm || !mono || !resampled || !stereo) {
        heap_caps_free(mp3);
        heap_caps_free(pcm);
        heap_caps_free(mono);
        heap_caps_free(resampled);
        heap_caps_free(stereo);
        *code = "out_of_memory";
        *message = "failed to allocate the decode buffers";
        return false;
    }
    mp3dec_t dec;
    mp3dec_init(&dec);
    muse_vc_resampler_t resamp{};
    int resamp_rate = 0;
    size_t mp3_len = 0;
    bool eof = false;
    bool ok = true;
    bool played_any = false;
    uint64_t frames = 0;
    while (ok && !s_voice_play_stop.load()) {
        if (!eof && mp3_len < kMp3Buf) {
            size_t n = fread(mp3 + mp3_len, 1, kMp3Buf - mp3_len, f);
            if (n == 0) {
                eof = true;
            } else {
                mp3_len += n;
            }
        }
        size_t hold = eof ? 0 : kVoicePlayMp3Hold;
        size_t off = 0;
        bool decoded_any = false;
        while (mp3_len - off > hold) {
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(&dec, mp3 + off, (int)(mp3_len - off), pcm, &info);
            if (!info.frame_bytes) {
                break;
            }
            off += info.frame_bytes;
            if (!samples) {
                continue;
            }
            decoded_any = true;
            if (info.channels == 2) {
                for (int k = 0; k < samples; k++) {
                    mono[k] = (int16_t)((pcm[2 * k] + pcm[2 * k + 1]) / 2);
                }
            } else {
                memcpy(mono, pcm, (size_t)samples * sizeof(int16_t));
            }
            if (resamp_rate != info.hz) {
                muse_vc_resampler_init(&resamp, info.hz, (int)kVoicePlayOutRate);
                resamp_rate = info.hz;
            }
            size_t n_out = muse_vc_resample(&resamp, mono, (size_t)samples, resampled);
            for (size_t k = 0; k < n_out; k++) {
                stereo[2 * k] = resampled[k];
                stereo[2 * k + 1] = resampled[k];
            }
            if (audio_client_write(client, stereo, n_out * 2 * sizeof(int16_t)) != ESP_OK) {
                *code = "playback_failed";
                *message = "audio output was taken over";
                ok = false;
                break;
            }
            frames += n_out;
            played_any = true;
            if (esp_timer_get_time() > deadline_us) {
                *code = "playback_failed";
                *message = "playback timed out";
                ok = false;
                break;
            }
        }
        if (off) {
            memmove(mp3, mp3 + off, mp3_len - off);
            mp3_len -= off;
        }
        if (eof && mp3_len == 0) {
            break;   // whole file decoded
        }
        if (!decoded_any && eof) {
            break;   // trailing junk
        }
        if (!decoded_any && !eof && mp3_len >= kMp3Buf) {
            // Buffer full but no frame decoded (corrupt data): drop a
            // byte to make progress instead of spinning.
            memmove(mp3, mp3 + 1, mp3_len - 1);
            mp3_len--;
        }
    }
    heap_caps_free(mp3);
    heap_caps_free(pcm);
    heap_caps_free(mono);
    heap_caps_free(resampled);
    heap_caps_free(stereo);
    if (s_voice_play_stop.load()) {
        if (s_voice_play_user_stop.load()) {
            *code = "stopped";
            *message = "playback stopped";
        } else {
            *code = "playback_failed";
            *message = "audio output was taken over";
        }
        return false;
    }
    if (ok && !played_any) {
        *code = "not_audio";
        *message = "no MP3 audio could be decoded from the URL";
        return false;
    }
    *frames_out = frames;
    return ok;
}

void voice_play_task(void *arg)
{
    VoicePlayCtx *ctx = static_cast<VoicePlayCtx *>(arg);
    const int64_t start_us = esp_timer_get_time();
    const int64_t deadline_us = start_us + (int64_t)kVoicePlayDeadlineMs * 1000;
    const char *code = "playback_failed";
    const char *message = "playback failed";
    char msg[96] = {};
    bool ok = false;
    uint64_t frames = 0;

    FILE *out = fopen(kVoicePlayTmp, "wb");
    if (!out) {
        code = "io_error";
        message = "cannot write to the SD card";
    } else {
        size_t bytes = 0;
        if (voice_play_download(ctx, out, &bytes, &code, &message, msg, sizeof(msg),
                                deadline_us)) {
            if (fclose(out) != 0) {
                code = "io_error";
                message = "failed writing to the SD card";
                out = nullptr;
            } else {
                out = nullptr;
                // Take audio over (preempts a turn's audio cleanly) and play.
                if (!s_voice_play_client) {
                    const audio_client_config_t cfg = {
                        .name = "LinkPlay",
                        .on_preempt = voice_play_preempt,
                        .user_ctx = nullptr,
                    };
                    if (audio_client_register(&cfg, &s_voice_play_client) != ESP_OK) {
                        s_voice_play_client = nullptr;
                    }
                }
                if (!s_voice_play_client) {
                    code = "playback_failed";
                    message = "audio client unavailable";
                } else if (audio_client_acquire(s_voice_play_client) != ESP_OK) {
                    code = "playback_failed";
                    message = "could not take audio over";
                } else if (audio_client_set_format(s_voice_play_client, kVoicePlayOutRate, 16,
                                                   2) != ESP_OK) {
                    code = "playback_failed";
                    message = "could not set the audio format";
                    audio_client_release(s_voice_play_client);
                } else {
                    FILE *f = fopen(kVoicePlayTmp, "rb");
                    if (!f) {
                        code = "io_error";
                        message = "cannot read the downloaded audio";
                        audio_client_release(s_voice_play_client);
                    } else {
                        ok = voice_play_decode(f, s_voice_play_client, &code, &message,
                                               deadline_us, &frames);
                        fclose(f);
                        audio_client_release(s_voice_play_client);
                    }
                }
            }
        }
        if (out) {
            fclose(out);
        }
        remove(kVoicePlayTmp);   // the temp file never outlives the playback
    }

    const int ms = (int)((esp_timer_get_time() - start_us) / 1000);
    ESP_LOGI(TAG, "voice.play_url %s: %s in %d ms", ok ? "done" : "failed",
             ok ? ctx->url : message, ms);
    (void)frames;
    voice_play_done(ctx, ok, code, message, ok ? (int)(frames * 1000 / kVoicePlayOutRate) : 0);
    s_voice_play_busy.store(false);
    vTaskDelete(nullptr);
}

// Starts a voice.play_url on its own task. Returns false with code /
// message set when it cannot start (busy, or out of memory). The url
// is already validated by the caller.
bool voice_play_start(const char *url, noise_ctrl_session_generation_t session_generation,
                      const char *request_id, const char **code, const char **message)
{
    bool expected = false;
    if (!s_voice_play_busy.compare_exchange_strong(expected, true)) {
        *code = "busy";
        *message = "another audio file is still playing";
        return false;
    }
    s_voice_play_stop.store(false);
    s_voice_play_user_stop.store(false);
    bool https = strncasecmp(url, "https://", 8) == 0;
    // 2026-12-03: 8 KB overflowed on the first HTTPS play, and 16 KB
    // overflowed on the second: the panic showed a 16 KB stack with the
    // stack pointer 7.5 KB below the bottom, so the task peaks at
    // ~23.5 KB (TLS handshake + minimp3 decode + resampling, all on the
    // task stack). 32 KB for HTTPS, 24 KB for HTTP.
    size_t stack = https ? 32768 : 24576;   // TLS handshake runs on the task stack
    size_t need = stack + (https ? 8 * 1024 : 6 * 1024) + 4 * 1024;
    size_t block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < need || block < stack) {
        s_voice_play_busy.store(false);
        *code = "out_of_memory";
        *message = https ? "not enough free memory for an HTTPS download; try http://"
                         : "not enough free memory for a download";
        return false;
    }
    VoicePlayCtx *ctx = static_cast<VoicePlayCtx *>(calloc(1, sizeof(*ctx)));
    if (!ctx) {
        s_voice_play_busy.store(false);
        *code = "out_of_memory";
        *message = "failed to allocate";
        return false;
    }
    ctx->url = strdup(url);
    if (!ctx->url) {
        free(ctx);
        s_voice_play_busy.store(false);
        *code = "out_of_memory";
        *message = "failed to allocate";
        return false;
    }
    ctx->session_generation = session_generation;
    strncpy(ctx->request_id, request_id, sizeof(ctx->request_id) - 1);
    if (xTaskCreate(voice_play_task, "voice_play", stack, ctx, 4, nullptr) != pdPASS) {
        free(ctx->url);
        free(ctx);
        s_voice_play_busy.store(false);
        *code = "out_of_memory";
        *message = "failed to start the playback task";
        return false;
    }
    return true;
}

// ---- voice.stop ----
//
// Stops a voice.play_url playback in progress: sets the same stop
// flag the play loop and the download loop watch, so the task exits
// and cleans up (temp file deleted, busy cleared). The play task's
// own async result then reports "stopped" instead of a failure, so
// the two are distinguishable. Does not touch a voice-note/call
// turn's audio — only the play_url task watches this flag. Returns
// stopped=false when nothing was playing.

cJSON *voice_stop_command()
{
    const bool was_playing = s_voice_play_busy.load();
    if (was_playing) {
        s_voice_play_user_stop.store(true);
        s_voice_play_stop.store(true);
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddBoolToObject(result, "stopped", was_playing);
    return result;
}

// ---- notify.alert / notify.dismiss ----
//
// A notification is three channels at once: haptics (one of the
// haptics.play presets), a locally synthesised sine tone (no MP3
// download — the tones are generated as PCM and written through a
// dedicated "Notify" audio client, the same audio service
// voice.play_url uses), and a coloured ring at the screen edge plus
// the text on the text overlay (MuseUi::showNotify).
//
// The urgency preset controls ONLY the style (haptics + sound +
// ring colour/flash). How long the notification stays is a separate
// per-notification parameter: dismiss_after_ms (0 or omitted = no
// auto-dismiss, stays until tapped). A tap always dismisses, as does
// display.show_animation and notify.dismiss. notify.dismiss reports
// whether a notification was showing.
//
// The sound runs on its own task. It exits when the notification is
// dismissed (the dismiss callback sets s_notify_stop), when a newer
// notification replaces it (the generation changes), or when another
// client takes audio over (its writes then fail). The task has no
// preempt callback on purpose: a preempt callback that set the shared
// stop flag would also stop a newer notification that just took audio
// over from this one.

constexpr uint32_t kNotifyOutRate = 24000;   // device audio rate

std::atomic<int> s_notify_gen{0};            // increments per notification
std::atomic<bool> s_notify_stop{false};      // dismiss/preempt: stop the sound task
std::atomic<bool> s_notify_busy{false};
audio_client_handle_t s_notify_client = nullptr;   // registered lazily

struct NotifyTone {
    int freq;   // Hz
    int ms;     // duration
};

struct NotifyPreset {
    const char *name;
    const char *haptic;   // haptics.play preset
    const NotifyTone *tones;
    size_t tone_count;
    float amp;            // 0..1 of full scale
    uint32_t color;       // ring colour (RGB hex)
    uint32_t flash_ms;    // ring flash period, 0 = steady ring
    bool repeat;          // loop the tones + haptics until dismissed
};

const NotifyTone kNotifyTonesInfo[] = {{880, 150}};
const NotifyTone kNotifyTonesNormal[] = {{660, 150}, {880, 200}};
const NotifyTone kNotifyTonesUrgent[] = {{523, 150}, {659, 150}, {784, 200}};
const NotifyTone kNotifyTonesCritical[] = {{440, 200}, {880, 200}};

const NotifyPreset kNotifyPresets[] = {
    {"info",     "soft",   kNotifyTonesInfo,     1, 0.30f, 0x00BCD4, 0,   false},
    {"normal",   "pulse",  kNotifyTonesNormal,   2, 0.40f, 0x4CAF50, 0,   false},
    {"urgent",   "double", kNotifyTonesUrgent,   3, 0.50f, 0xFF9800, 300, false},
    {"critical", "triple", kNotifyTonesCritical, 2, 0.60f, 0xF44336, 150, true},
};

constexpr float kNotifyPi = 3.14159265358979323846f;

struct NotifyCtx {
    int preset;   // index into kNotifyPresets
    int gen;
};

// Writes a sine tone as interleaved stereo 16-bit PCM. Returns false
// when the notification was dismissed/replaced, or the audio client
// was lost (preempted by another client: writes from a non-owner fail).
bool notify_write_tone(audio_client_handle_t client, int freq, int ms, float amp, int gen)
{
    const int total = (int)(kNotifyOutRate * (uint32_t)ms / 1000);
    int16_t buf[256 * 2];   // 256 stereo frames per chunk
    int done = 0;
    while (done < total) {
        if (s_notify_gen.load() != gen || s_notify_stop.load()) {
            return false;
        }
        const int n = total - done < 256 ? total - done : 256;
        for (int i = 0; i < n; i++) {
            const float t = (float)(done + i) / (float)kNotifyOutRate;
            const float v = sinf(2.0f * kNotifyPi * (float)freq * t) * amp;
            const int16_t s = (int16_t)(v * 32767.0f);
            buf[i * 2] = s;
            buf[i * 2 + 1] = s;
        }
        if (audio_client_write(client, buf, (size_t)n * 2 * sizeof(int16_t)) != ESP_OK) {
            return false;
        }
        done += n;
    }
    return true;
}

bool notify_write_silence(audio_client_handle_t client, int ms, int gen)
{
    const int total = (int)(kNotifyOutRate * (uint32_t)ms / 1000);
    int16_t buf[256 * 2] = {};
    int done = 0;
    while (done < total) {
        if (s_notify_gen.load() != gen || s_notify_stop.load()) {
            return false;
        }
        const int n = total - done < 256 ? total - done : 256;
        if (audio_client_write(client, buf, (size_t)n * 2 * sizeof(int16_t)) != ESP_OK) {
            return false;
        }
        done += n;
    }
    return true;
}

void notify_sound_task(void *arg)
{
    NotifyCtx *ctx = static_cast<NotifyCtx *>(arg);
    const int gen = ctx->gen;
    const NotifyPreset *preset = &kNotifyPresets[ctx->preset];
    free(ctx);

    if (!s_notify_client) {
        const audio_client_config_t cfg = {
            .name = "Notify",
            .on_preempt = nullptr,
            .user_ctx = nullptr,
        };
        if (audio_client_register(&cfg, &s_notify_client) != ESP_OK) {
            s_notify_client = nullptr;
        }
    }
    if (!s_notify_client || audio_client_acquire(s_notify_client) != ESP_OK ||
        audio_client_set_format(s_notify_client, kNotifyOutRate, 16, 2) != ESP_OK) {
        if (s_notify_client) {
            audio_client_release(s_notify_client);
        }
        if (s_notify_gen.load() == gen) {
            s_notify_busy.store(false);
        }
        vTaskDelete(nullptr);
        return;
    }
    bool ok = true;
    do {
        for (size_t i = 0; ok && i < preset->tone_count; i++) {
            ok = notify_write_tone(s_notify_client, preset->tones[i].freq, preset->tones[i].ms,
                                   preset->amp, gen);
            if (ok && i + 1 < preset->tone_count) {
                ok = notify_write_silence(s_notify_client, 40, gen);
            }
        }
        if (!ok || !preset->repeat) {
            break;
        }
        // Critical repeats: re-trigger the haptics each cycle, then a pause.
        uint16_t pattern[HAPTIC_MAX_STEPS];
        size_t count = 0;
        if (haptics_build_pattern(preset->haptic, -1, -1, pattern, &count)) {
            haptic_play(pattern, count);
        }
        ok = notify_write_silence(s_notify_client, 400, gen);
    } while (ok && preset->repeat);
    audio_client_release(s_notify_client);
    if (s_notify_gen.load() == gen) {
        s_notify_busy.store(false);
    }
    vTaskDelete(nullptr);
}

// Runs when the notification is dismissed (tap, auto-dismiss, or
// show_animation): stops the sound task.
void notify_dismiss_cb(void *ctx)
{
    (void)ctx;
    s_notify_stop.store(true);
}

cJSON *notify_alert_command(cJSON *params)
{
    cJSON *preset_json = cJSON_GetObjectItem(params, "preset");
    if (!cJSON_IsString(preset_json) || !preset_json->valuestring || !preset_json->valuestring[0]) {
        return command_error("missing_param", "preset is required");
    }
    const NotifyPreset *preset = nullptr;
    int preset_idx = -1;
    for (size_t i = 0; i < sizeof(kNotifyPresets) / sizeof(kNotifyPresets[0]); i++) {
        if (strcmp(kNotifyPresets[i].name, preset_json->valuestring) == 0) {
            preset = &kNotifyPresets[i];
            preset_idx = (int)i;
            break;
        }
    }
    if (!preset) {
        return command_error("invalid_params", "unknown preset (info, normal, urgent, critical)");
    }
    const char *text = nullptr;
    cJSON *text_json = cJSON_GetObjectItem(params, "text");
    if (text_json) {
        if (!cJSON_IsString(text_json)) {
            return command_error("invalid_params", "text must be a string");
        }
        text = text_json->valuestring;
    }
    uint32_t dismiss_after_ms = 0;
    cJSON *dismiss_json = cJSON_GetObjectItem(params, "dismiss_after_ms");
    if (dismiss_json) {
        if (!cJSON_IsNumber(dismiss_json) || dismiss_json->valueint < 0) {
            return command_error("invalid_params", "dismiss_after_ms must be >= 0");
        }
        dismiss_after_ms = (uint32_t)dismiss_json->valueint;
    }
    // A new notification replaces the previous one: bump the
    // generation (the old sound task exits on the mismatch) and play
    // the haptics for the new preset.
    const int gen = s_notify_gen.load() + 1;
    s_notify_gen.store(gen);
    uint16_t pattern[HAPTIC_MAX_STEPS];
    size_t count = 0;
    if (haptics_build_pattern(preset->haptic, -1, -1, pattern, &count)) {
        haptic_play(pattern, count);
    }
    // Show the ring + text. This dismisses any previous notification
    // (firing its dismiss callback), so clear the stop flag after it
    // and only then register this notification's dismiss callback.
    led_status_show_notify(preset->color, preset->flash_ms, text ? text : "", dismiss_after_ms);
    s_notify_stop.store(false);
    led_status_set_notify_dismiss_callback(notify_dismiss_cb, nullptr);
    NotifyCtx *ctx = static_cast<NotifyCtx *>(calloc(1, sizeof(*ctx)));
    if (!ctx) {
        return command_error("out_of_memory", "failed to allocate");
    }
    ctx->preset = preset_idx;
    ctx->gen = gen;
    s_notify_busy.store(true);
    if (xTaskCreate(notify_sound_task, "notify", 4096, ctx, 4, nullptr) != pdPASS) {
        free(ctx);
        s_notify_busy.store(false);
        return command_error("out_of_memory", "failed to start the sound task");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddStringToObject(result, "preset", preset->name);
    return result;
}

cJSON *notify_dismiss_command()
{
    const bool active = led_status_notify_active();
    if (active) {
        led_status_hide_notify();
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddBoolToObject(result, "dismissed", active);
    return result;
}

} // namespace

MuseLink *MuseLink::_instance = nullptr;

MuseLink::MuseLink(const Callbacks &callbacks) : _callbacks(callbacks)
{
    _mutex = xSemaphoreCreateMutex();
    _instance = this;
}

MuseLink::~MuseLink()
{
    disconnect();
    if (_instance == this) {
        _instance = nullptr;
    }
    if (_mutex) {
        vSemaphoreDelete(_mutex);
        _mutex = nullptr;
    }
}

bool MuseLink::init()
{
    if (_inited.load()) {
        return true;
    }
    // The node id and BLE name come from the provisioning store (the
    // stored id once paired, else the setup id). noise_ctrl_init copies
    // both into its own static buffers.
    noise_ctrl_init(
        muse_provisioning_node_id(),
        muse_provisioning_ble_name(),
        statusCallback
    );
    noise_ctrl_set_command_cb(commandCallback);
    // The display is up by the time Link starts (the app is visible):
    // restore a persisted brightness so a reboot keeps the last level.
    brightness_apply_saved();
    _inited.store(true);
    return true;
}

bool MuseLink::isRunning() const
{
    return _inited.load() && noise_ctrl_is_running();
}

void MuseLink::connect()
{
    if (!_inited.load() || _worker_running.load() || noise_ctrl_is_running()) {
        return;
    }
    _stopped.store(false);
    _worker_running.store(true);
    // Internal-RAM stack, like the token refresh task (blocking HTTPS;
    // a flash write asserts on a PSRAM stack).
    if (xTaskCreatePinnedToCore(
            connectTaskEntry, "muse_link", CONNECT_TASK_STACK_SIZE,
            this, 4, &_worker_task, 0) != pdPASS) {
        _worker_running.store(false);
        _worker_task = nullptr;
        ESP_LOGW(TAG, "link connect worker unavailable");
    }
}

void MuseLink::disconnect()
{
    if (!_inited.load()) {
        return;
    }
    // Stop first, under the mutex, so a worker resolving right now sees
    // it before it connects (see _stopped). The disconnect itself runs
    // outside the mutex: it blocks until the session task exits.
    if (_mutex) {
        xSemaphoreTake(_mutex, portMAX_DELAY);
    }
    _stopped.store(true);
    bool running = noise_ctrl_is_running();
    if (_mutex) {
        xSemaphoreGive(_mutex);
    }
    if (!running) {
        _connected.store(false);
        return;
    }
    // Blocks until the session task exits. Control task only: the
    // noise_ctrl task must never wait for itself.
    noise_ctrl_disconnect();
    _connected.store(false);
}

void MuseLink::restart()
{
    disconnect();
    connect();
}

void MuseLink::statusCallback(const char *status)
{
    if (!_instance) {
        return;
    }
    // Runs on the noise_ctrl task: set the flag directly, and only post
    // control events (non-blocking) for the states the app must act on.
    // Never disconnect inline — noise_ctrl_disconnect() would wait for
    // this very task to exit.
    if (strcmp(status, "ws_connected") == 0) {
        _instance->_connected.store(true);
        ESP_LOGI(TAG, "control WebSocket connected");
    } else if (strcmp(status, "ws_disconnected") == 0) {
        _instance->_connected.store(false);
        ESP_LOGI(TAG, "control WebSocket disconnected");
    } else if (strcmp(status, "ws_unpaired") == 0) {
        _instance->_connected.store(false);
        ESP_LOGW(TAG, "server sent node.unpaired");
        if (_instance->_callbacks.onUnpaired) {
            _instance->_callbacks.onUnpaired();
        }
    } else if (strcmp(status, "ws_auth_failed") == 0 ||
               strcmp(status, "ws_refresh_needed") == 0) {
        _instance->_connected.store(false);
        ESP_LOGW(TAG, "control WebSocket needs fresh VM credentials: %s", status);
        if (_instance->_callbacks.onAuthFailed) {
            _instance->_callbacks.onAuthFailed();
        }
    }
}

cJSON *MuseLink::commandCallback(
    const char *command, cJSON *params, const char *request_id,
    noise_ctrl_session_generation_t session_generation)
{
    // Runs on the noise_ctrl task: synchronous commands answer inline;
    // the image downloads answer later via draw_url_done ({"_async":true}).
    bool draw_file = strcmp(command, "display.draw_file") == 0;
    if (draw_file || strcmp(command, "display.draw_url") == 0) {
        cJSON *target = cJSON_GetObjectItem(params, draw_file ? "path" : "url");
        cJSON *row = cJSON_GetObjectItem(params, "row");
        if (!cJSON_IsString(target) || !target->valuestring || !target->valuestring[0]) {
            return command_error("missing_param",
                                 draw_file ? "path is required" : "url is required");
        }
        DrawUrlCtx *ctx = static_cast<DrawUrlCtx *>(calloc(1, sizeof(*ctx)));
        if (!ctx) {
            return command_error("out_of_memory", "failed to allocate");
        }
        ctx->session_generation = session_generation;
        strncpy(ctx->request_id, request_id, sizeof(ctx->request_id) - 1);
        const char *code = nullptr;
        const char *message = nullptr;
        int top = cJSON_IsNumber(row) ? row->valueint : IMAGE_FETCH_DEFAULT_ROW;
        bool started = draw_file
            ? image_fetch_start_vm(target->valuestring, top, draw_url_done, ctx, &code, &message)
            : image_fetch_start(target->valuestring, top, draw_url_done, ctx, &code, &message);
        if (!started) {
            free(ctx);
            return command_error(code, message);
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }
    if (strcmp(command, "display.show_animation") == 0) {
        led_status_show_animation();
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        return result;
    }
    if (strcmp(command, "file.download") == 0) {
        // Runs on the noise_ctrl task: validate inline, download on its
        // own task and answer later via file_download_done ({"_async":true}).
        cJSON *url = cJSON_GetObjectItem(params, "url");
        cJSON *name = cJSON_GetObjectItem(params, "name");
        if (!cJSON_IsString(url) || !url->valuestring || !url->valuestring[0]) {
            return command_error("missing_param", "url is required");
        }
        if (!cJSON_IsString(name) || !name->valuestring || !name->valuestring[0]) {
            return command_error("missing_param", "name is required");
        }
        if (strncasecmp(url->valuestring, "http://", 7) != 0 &&
            strncasecmp(url->valuestring, "https://", 8) != 0) {
            return command_error("invalid_params", "url must be http:// or https://");
        }
        if (!file_download_name_ok(name->valuestring)) {
            return command_error("invalid_params", "name must be 1-32 chars of A-Za-z0-9_");
        }
        const char *code = nullptr;
        const char *message = nullptr;
        if (!file_download_start(url->valuestring, name->valuestring, session_generation,
                                 request_id, &code, &message)) {
            return command_error(code, message);
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }
    if (strcmp(command, "voice.configure") == 0) {
        return voice_configure_command(params);
    }
    if (strcmp(command, "wakeword.disable") == 0) {
        return wakeword_disable_command();
    }
    if (strcmp(command, "display.show_text") == 0) {
        return display_show_text_command(params);
    }
    if (strcmp(command, "sensors.read") == 0) {
        return sensors_read_command();
    }
    if (strcmp(command, "file.read") == 0) {
        return file_read_command(params);
    }
    if (strcmp(command, "file.write") == 0) {
        return file_write_command(params);
    }
    if (strcmp(command, "display.set_brightness") == 0) {
        return display_set_brightness_command(params);
    }
    if (strcmp(command, "voice.play_url") == 0) {
        // Runs on the noise_ctrl task: validate inline, download and
        // play on its own task and answer later via voice_play_done
        // ({"_async":true}).
        cJSON *url = cJSON_GetObjectItem(params, "url");
        if (!cJSON_IsString(url) || !url->valuestring || !url->valuestring[0]) {
            return command_error("missing_param", "url is required");
        }
        if (strncasecmp(url->valuestring, "http://", 7) != 0 &&
            strncasecmp(url->valuestring, "https://", 8) != 0) {
            return command_error("invalid_params", "url must be http:// or https://");
        }
        const char *code = nullptr;
        const char *message = nullptr;
        if (!voice_play_start(url->valuestring, session_generation, request_id, &code,
                              &message)) {
            return command_error(code, message);
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }
    if (strcmp(command, "voice.stop") == 0) {
        return voice_stop_command();
    }
    if (strcmp(command, "file.list") == 0) {
        return file_list_command(params);
    }
    if (strcmp(command, "file.delete") == 0) {
        return file_delete_command(params);
    }
    if (strcmp(command, "display.sleep") == 0) {
        return display_sleep_command();
    }
    if (strcmp(command, "display.wake") == 0) {
        return display_wake_command();
    }
    if (strcmp(command, "display.show_qr") == 0) {
        return display_show_qr_command(params);
    }
    if (strcmp(command, "device.reboot") == 0) {
        return device_reboot_command();
    }
    if (strcmp(command, "device.info") == 0) {
        return device_info_command();
    }
    if (strcmp(command, "haptics.play") == 0) {
        return haptics_play_command(params);
    }
    if (strcmp(command, "notify.alert") == 0) {
        return notify_alert_command(params);
    }
    if (strcmp(command, "notify.dismiss") == 0) {
        return notify_dismiss_command();
    }
    if (strcmp(command, "avatar.emote") == 0) {
        return avatar_emote_command(params);
    }
    if (strcmp(command, "app.list") == 0) {
        return app_list_command();
    }
    if (strcmp(command, "app.open") == 0) {
        return app_open_command(params);
    }

    // Not implemented via Link: device.list_vms / set_vm / reset_vm /
    // unpair are handled locally by the settings page; device.discover,
    // camera.capture, ble.* and bug.report have no hardware
    // behind them on this board.
    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);
    return command_error("unsupported", msg);
}

void MuseLink::connectTaskEntry(void *arg)
{
    static_cast<MuseLink *>(arg)->connectTask();
}

void MuseLink::connectTask()
{
    // Blocking HTTPS: resolve the VM credentials ourselves (one fetch_vms
    // call, which returns the VM's auth token) rather than deviating from
    // the verbatim session file to share its resolution.
    char device_token[MUSE_TOKEN_MAX + 1] = {};
    char want_vm[MUSE_VM_MAX + 1] = {};
    char host[MUSE_HOST_MAX + 1] = {};
    muse_vm_cached_token(device_token, sizeof(device_token));
    muse_vm_cached_vm(want_vm, sizeof(want_vm));
    muse_vm_cached_host(host, sizeof(host));

    if (!device_token[0]) {
        ESP_LOGW(TAG, "no device token; Link needs pairing first");
    } else {
        muse_hatch_vm_t vm{};
        int rc = muse_hatch_api_find_vm(device_token, want_vm, &vm);
        if (rc == 0) {
            // Check-then-connect under the mutex: a disconnect between
            // the resolution and here must win (see _stopped).
            if (_mutex) {
                xSemaphoreTake(_mutex, portMAX_DELAY);
            }
            bool stopped = _stopped.load();
            if (!stopped) {
                noise_ctrl_set_host(host[0] ? host : nullptr);
                wifi_service_info_t wifi_info{};
                wifi_service_get_info(&wifi_info);
                if (!noise_ctrl_connect(vm.vm_id, vm.vm_token, wifi_info.ssid)) {
                    ESP_LOGW(TAG, "noise_ctrl_connect failed for VM %s", vm.vm_id);
                }
            }
            if (_mutex) {
                xSemaphoreGive(_mutex);
            }
            free(vm.vm_token);
        } else if (rc == MUSE_HATCH_API_AUTH) {
            ESP_LOGW(TAG, "device token rejected while resolving the VM");
            if (!_stopped.load() && _callbacks.onAuthFailed) {
                _callbacks.onAuthFailed();
            }
        } else {
            ESP_LOGW(TAG, "VM resolution failed; Link retries on next show");
        }
    }

    _worker_task = nullptr;
    _worker_running.store(false);
    vTaskDelete(nullptr);
}

} // namespace esp_brookesia::apps
