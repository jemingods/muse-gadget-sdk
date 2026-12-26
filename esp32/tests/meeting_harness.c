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

/* Host checks for muse_meeting_core.c (tests/test_meeting.py). The header
 * layout must stay byte-identical to tools/meeting-notes/mnote.py. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "muse_meeting_core.h"

int main(void)
{
    uint8_t session[16];
    for (int i = 0; i < 16; i++) {
        session[i] = (uint8_t)(i * 17);
    }
    uint8_t h[MUSE_MEETING_HEADER_BYTES];
    muse_meeting_header(h, session, 3, 1700000000000LL);
    assert(memcmp(h, "MNOTE001", 8) == 0);
    assert(h[8] == 1 && h[9] == 0);          /* version */
    assert(h[10] == 64 && h[11] == 0);       /* header_len */
    assert(memcmp(h + 12, session, 16) == 0);
    assert(h[28] == 3 && h[29] == 0 && h[30] == 0 && h[31] == 0);  /* index */
    /* 1700000000000 = 0x18BCFE56800, little-endian at offset 32 */
    assert(h[32] == 0x00 && h[33] == 0x68 && h[34] == 0xE5 && h[35] == 0xCF &&
           h[36] == 0x8B && h[37] == 0x01 && h[38] == 0 && h[39] == 0);
    assert(h[40] == 0x80 && h[41] == 0x3E && h[42] == 0 && h[43] == 0);  /* 16000 */
    assert(h[44] == 1 && h[45] == 20);       /* channels, frame_ms */
    assert(h[46] == 40 && h[47] == 0);       /* packet_bytes */
    assert(h[48] == 0xFF && h[49] == 0xFF && h[50] == 0xFF && h[51] == 0xFF);
    for (int i = 52; i < 64; i++) {
        assert(h[i] == 0);
    }

    char hex[33];
    muse_meeting_session_hex(session, hex);
    assert(strcmp(hex, "00112233445566778899aabbccddeeff") == 0);

    char elapsed[9];
    muse_meeting_elapsed(0, elapsed);
    assert(strcmp(elapsed, "00:00:00") == 0);
    muse_meeting_elapsed(3725, elapsed);
    assert(strcmp(elapsed, "01:02:05") == 0);
    muse_meeting_elapsed(360000 + 61, elapsed);
    assert(strcmp(elapsed, "99:01:01") == 0);

    char bar[13];
    muse_meeting_level_bar(0.0f, bar);
    assert(strcmp(bar, "[----------]") == 0);
    muse_meeting_level_bar(0.5f, bar);
    assert(strcmp(bar, "[#####-----]") == 0);
    muse_meeting_level_bar(2.0f, bar);
    assert(strcmp(bar, "[##########]") == 0);
    muse_meeting_level_bar(-1.0f, bar);
    assert(strcmp(bar, "[----------]") == 0);

    puts("ok");
    return 0;
}
