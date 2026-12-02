/*
 * SPDX-FileCopyrightText: 2026 koneho-ai
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

/* Mood detection for the video avatar: maps a reply or user text to the
 * name of the avatar clip that best matches its mood. Pure string matching
 * (no ESP-IDF dependency) so it can be unit-tested on the host.
 *
 * Returns a clip name (e.g. "surprised", "happy", "sad") or "speaking"
 * when nothing matches. The returned pointer is to static storage.
 */
#ifdef __cplusplus
extern "C" {
#endif

const char *muse_mood_for_text(const char *text);

#ifdef __cplusplus
}
#endif
