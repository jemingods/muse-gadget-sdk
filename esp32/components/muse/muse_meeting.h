/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

/*
 * Meeting recording (CONFIG_MUSE_MEETING_NOTES, docs/meeting-notes.md):
 * record the mic as Opus segments on the notes partition, then upload them
 * to a receiver (tools/meeting-notes) when recording stops. Started and
 * stopped from Settings > Sound, by holding the aux button about a second
 * and letting go (muse_input.c), or from the wired console (notes.*).
 * Without the option every entry point is a stub, so callers need no #if.
 */

#include <stdbool.h>

#include "esp_err.h"
#include "sdkconfig.h"

#if CONFIG_MUSE_MEETING_NOTES

/* Mount the notes partition if the board's table has one. Call once, after
 * the UI is up; a missing partition only logs (an OTA from an older table
 * has none) and recording then reports the error when asked to start. */
void muse_meeting_init(void);

bool muse_meeting_recording(void);
/* Start/stop are asynchronous: start spawns the recorder task, stop ends the
 * session and uploads in the background. ESP_ERR_INVALID_STATE when already
 * in that state, ESP_ERR_NOT_FOUND without a notes partition. */
esp_err_t muse_meeting_start(void);
esp_err_t muse_meeting_stop(void);
void muse_meeting_toggle(void);
/* Upload the newest stored session again (after a failed upload). */
esp_err_t muse_meeting_upload_pending(void);

/* Wired-console words: notes.start / notes.stop / notes.status /
 * notes.upload / notes.endpoint=URL / notes.token=TOKEN. True when the line
 * was one of these. The token is stored in NVS and never echoed. */
bool muse_meeting_console(const char *line);

#else

static inline void muse_meeting_init(void) {}
static inline bool muse_meeting_recording(void) { return false; }
static inline esp_err_t muse_meeting_start(void) { return ESP_ERR_NOT_SUPPORTED; }
static inline esp_err_t muse_meeting_stop(void) { return ESP_ERR_NOT_SUPPORTED; }
static inline void muse_meeting_toggle(void) {}
static inline esp_err_t muse_meeting_upload_pending(void) { return ESP_ERR_NOT_SUPPORTED; }
static inline bool muse_meeting_console(const char *line) { (void)line; return false; }

#endif
