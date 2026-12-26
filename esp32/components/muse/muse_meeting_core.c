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

#include "muse_meeting_core.h"

#include <string.h>

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_i64(uint8_t *p, int64_t v)
{
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(u >> (8 * i));
    }
}

void muse_meeting_header(uint8_t out[MUSE_MEETING_HEADER_BYTES],
                         const uint8_t session[MUSE_MEETING_SESSION_BYTES],
                         uint32_t index, int64_t start_unix_ms)
{
    memset(out, 0, MUSE_MEETING_HEADER_BYTES);
    memcpy(out, "MNOTE001", 8);                    /* magic */
    put_u16(out + 8, 1);                           /* version */
    put_u16(out + 10, MUSE_MEETING_HEADER_BYTES);  /* header_len */
    memcpy(out + 12, session, MUSE_MEETING_SESSION_BYTES);
    put_u32(out + 28, index);
    put_i64(out + 32, start_unix_ms);
    put_u32(out + 40, 16000);                      /* sample_rate */
    out[44] = 1;                                   /* channels */
    out[45] = 20;                                  /* frame_ms */
    put_u16(out + 46, MUSE_MEETING_PACKET_BYTES);
    put_u32(out + 48, MUSE_MEETING_UNKNOWN_PACKETS);
    /* 52..63 reserved, zero */
}

void muse_meeting_session_hex(const uint8_t session[MUSE_MEETING_SESSION_BYTES],
                              char out[33])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < MUSE_MEETING_SESSION_BYTES; i++) {
        out[2 * i] = hex[session[i] >> 4];
        out[2 * i + 1] = hex[session[i] & 0xF];
    }
    out[32] = '\0';
}

void muse_meeting_elapsed(uint32_t seconds, char out[9])
{
    uint32_t h = seconds / 3600;
    if (h > 99) {
        h = 99;
    }
    uint32_t m = (seconds / 60) % 60;
    uint32_t s = seconds % 60;
    out[0] = (char)('0' + h / 10);
    out[1] = (char)('0' + h % 10);
    out[2] = ':';
    out[3] = (char)('0' + m / 10);
    out[4] = (char)('0' + m % 10);
    out[5] = ':';
    out[6] = (char)('0' + s / 10);
    out[7] = (char)('0' + s % 10);
    out[8] = '\0';
}

void muse_meeting_level_bar(float level, char out[13])
{
    if (!(level > 0.0f)) {   /* also catches NaN */
        level = 0.0f;
    }
    if (level > 1.0f) {
        level = 1.0f;
    }
    int filled = (int)(level * 10.0f + 0.5f);
    out[0] = '[';
    for (int i = 0; i < 10; i++) {
        out[1 + i] = i < filled ? '#' : '-';
    }
    out[11] = ']';
    out[12] = '\0';
}
