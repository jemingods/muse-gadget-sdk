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
 * Meeting-notes segment format, pure C (host-tested, tests/test_meeting.py):
 * the bytes muse_meeting.c writes to the notes partition and the receiver
 * (tools/meeting-notes/mnote.py) reads. One segment file is a 64-byte
 * little-endian header followed by fixed 40-byte Opus packets (16 kHz mono,
 * 20 ms frames, 16 kb/s CELT: mg_opus.h). The header is written when the
 * segment opens, with packet_count unknown, so a power cut loses at most the
 * open segment and every closed segment stays self-describing.
 */

#include <stddef.h>
#include <stdint.h>

#define MUSE_MEETING_HEADER_BYTES 64
#define MUSE_MEETING_PACKET_BYTES 40
#define MUSE_MEETING_SESSION_BYTES 16
#define MUSE_MEETING_UNKNOWN_PACKETS 0xFFFFFFFFu

/* Writes the header for one segment into out[MUSE_MEETING_HEADER_BYTES].
 * start_unix_ms is 0 when the clock is not synced yet. */
void muse_meeting_header(uint8_t out[MUSE_MEETING_HEADER_BYTES],
                         const uint8_t session[MUSE_MEETING_SESSION_BYTES],
                         uint32_t index, int64_t start_unix_ms);

/* Session id as 32 lowercase hex chars + NUL (the segment file name stem). */
void muse_meeting_session_hex(const uint8_t session[MUSE_MEETING_SESSION_BYTES],
                              char out[33]);

/* "HH:MM:SS" for the recording caption; hours may exceed 99 (clamped). */
void muse_meeting_elapsed(uint32_t seconds, char out[9]);

/* A 10-cell ASCII level bar for level 0..1, e.g. "[####------]". */
void muse_meeting_level_bar(float level, char out[13]);
