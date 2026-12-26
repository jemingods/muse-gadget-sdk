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

/*
 * Meeting recording, Phase 1 (docs/meeting-notes.md): mic -> Opus
 * (mg_opus, 16 kb/s) -> one-minute segment files on the notes LittleFS
 * partition -> HTTP(S) POST of each segment to a configured receiver when
 * recording stops. Segments are deleted only after the receiver accepts
 * every one; a failed upload keeps them for notes.upload. Nothing here runs
 * unless CONFIG_MUSE_MEETING_NOTES is on, and starting a recording is always
 * an explicit user action (Settings switch, aux-button hold, console).
 */

#include "muse_meeting.h"
#include "muse_meeting_core.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mg_opus.h"
#include "muse_audio.h"
#include "muse_mem.h"
#include "muse_state.h"
#include "nvs.h"

static const char *TAG = "muse_meeting";

#define NOTES_BASE "/notes"
#define NOTES_LABEL "notes"
#define SEGMENT_PACKETS (CONFIG_MUSE_MEETING_SEGMENT_S * 50)  /* 50 packets/s */
#define ENDPOINT_MAX 256
#define TOKEN_MAX 128

static volatile bool s_mounted;
static volatile bool s_recording;
static volatile bool s_stop;
static volatile bool s_uploading;
static char s_session[33];       /* current/last session, hex */
static uint32_t s_elapsed_s;

bool muse_meeting_recording(void)
{
    return s_recording;
}

/* --- notes partition ---------------------------------------------------- */

static bool mount_notes(void)
{
    if (s_mounted) {
        return true;
    }
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, NOTES_LABEL);
    if (!p) {
        ESP_LOGW(TAG, "no notes partition in this table; recording unavailable "
                      "(flash a table with one over USB, docs/meeting-notes.md)");
        return false;
    }
    const esp_vfs_littlefs_conf_t conf = {
        .base_path = NOTES_BASE,
        .partition_label = NOTES_LABEL,
        .format_if_mount_failed = false,
    };
    if (esp_vfs_littlefs_register(&conf) == ESP_OK) {
        s_mounted = true;
        return true;
    }
    /* First use: format only a partition that is verifiably blank, never
     * one whose filesystem merely failed to mount (avatar_files.c's rule). */
    uint32_t block[128];
    bool blank = true;
    for (size_t off = 0; blank && off < p->size; off += sizeof(block)) {
        size_t n = p->size - off;
        if (n > sizeof(block)) {
            n = sizeof(block);
        }
        if (esp_partition_read(p, off, block, n) != ESP_OK) {
            blank = false;
            break;
        }
        for (size_t i = 0; i < n / sizeof(uint32_t); i++) {
            if (block[i] != UINT32_MAX) {
                blank = false;
                break;
            }
        }
        taskYIELD();
    }
    if (blank && esp_littlefs_format(NOTES_LABEL) == ESP_OK &&
        esp_vfs_littlefs_register(&conf) == ESP_OK) {
        ESP_LOGI(TAG, "notes partition formatted (%u KB)", (unsigned)(p->size / 1024));
        s_mounted = true;
        return true;
    }
    ESP_LOGE(TAG, "notes partition present but not mountable; not formatting it");
    return false;
}

void muse_meeting_init(void)
{
    if (mount_notes()) {
        size_t total = 0, used = 0;
        if (esp_littlefs_info(NOTES_LABEL, &total, &used) == ESP_OK) {
            ESP_LOGI(TAG, "notes: %u KB used of %u KB",
                     (unsigned)(used / 1024), (unsigned)(total / 1024));
        }
    }
}

/* --- endpoint/token in NVS (never in the repo or the image) ------------- */

static bool nvs_get(const char *key, char *out, size_t cap)
{
    nvs_handle_t h;
    out[0] = '\0';
    if (nvs_open("mnote", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t n = cap;
    esp_err_t err = nvs_get_str(h, key, out, &n);
    nvs_close(h);
    return err == ESP_OK && out[0];
}

static esp_err_t nvs_put(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("mnote", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* --- upload -------------------------------------------------------------- */

static int segment_index_of(const char *name, const char *session)
{
    /* "<session>_<index>.mnote" -> index, or -1 */
    size_t sl = strlen(session);
    if (strncmp(name, session, sl) != 0 || name[sl] != '_') {
        return -1;
    }
    char *end = NULL;
    long idx = strtol(name + sl + 1, &end, 10);
    if (!end || strcmp(end, ".mnote") != 0 || idx < 0 || idx > 100000) {
        return -1;
    }
    return (int)idx;
}

static int collect_segments(const char *session, int *indices, int cap)
{
    DIR *dir = opendir(NOTES_BASE);
    if (!dir) {
        return 0;
    }
    int count = 0;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        int idx = segment_index_of(e->d_name, session);
        if (idx >= 0 && count < cap) {
            indices[count++] = idx;
        }
    }
    closedir(dir);
    for (int i = 1; i < count; i++) {   /* insertion sort; counts are small */
        int v = indices[i], j = i - 1;
        while (j >= 0 && indices[j] > v) {
            indices[j + 1] = indices[j];
            j--;
        }
        indices[j + 1] = v;
    }
    return count;
}

static esp_err_t upload_one(const char *endpoint, const char *token,
                            const char *session, int index, bool final, int total)
{
    char path[64];
    snprintf(path, sizeof(path), NOTES_BASE "/%s_%04d.mnote", session, index);
    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_ERR_NOT_FOUND;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 1024 * 1024) {
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = heap_caps_malloc(size, MUSE_BIG_CAPS);
    if (!buf) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t got = fread(buf, 1, size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        return ESP_FAIL;
    }

    esp_http_client_config_t cfg = {
        .url = endpoint,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* https; ignored for http */
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        free(buf);
        return ESP_ERR_NO_MEM;
    }
    char num[16];
    esp_http_client_set_header(c, "Content-Type", "application/octet-stream");
    esp_http_client_set_header(c, "X-Mnote-Session", session);
    snprintf(num, sizeof(num), "%d", index);
    esp_http_client_set_header(c, "X-Mnote-Segment", num);
    if (final) {
        esp_http_client_set_header(c, "X-Mnote-Final", "1");
        snprintf(num, sizeof(num), "%d", total);
        esp_http_client_set_header(c, "X-Mnote-Total", num);
    }
    if (token[0]) {
        char auth[TOKEN_MAX + 16];
        snprintf(auth, sizeof(auth), "Bearer %s", token);
        esp_http_client_set_header(c, "Authorization", auth);
    }
    esp_http_client_set_post_field(c, (const char *)buf, size);
    esp_err_t err = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    free(buf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "upload segment %d: %s", index, esp_err_to_name(err));
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "upload segment %d: HTTP %d", index, status);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Upload every stored segment of a session; delete them only if all land. */
static esp_err_t upload_session(const char *session)
{
    char endpoint[ENDPOINT_MAX], token[TOKEN_MAX];
    if (!nvs_get("endpoint", endpoint, sizeof(endpoint))) {
        ESP_LOGW(TAG, "no upload endpoint set (notes.endpoint=URL); segments kept");
        return ESP_ERR_INVALID_STATE;
    }
    nvs_get("token", token, sizeof(token));
    int indices[512];
    int count = collect_segments(session, indices, 512);
    if (count == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    s_uploading = true;
    muse_state_set_caption("Uploading meeting (%d segments)...", count);
    esp_err_t err = ESP_OK;
    for (int i = 0; i < count; i++) {
        err = upload_one(endpoint, token, session, indices[i],
                         i == count - 1, count);
        if (err != ESP_OK) {
            break;
        }
        muse_state_set_caption("Uploading meeting %d/%d...", i + 1, count);
    }
    s_uploading = false;
    if (err == ESP_OK) {
        for (int i = 0; i < count; i++) {
            char path[64];
            snprintf(path, sizeof(path), NOTES_BASE "/%s_%04d.mnote",
                     session, indices[i]);
            unlink(path);
        }
        ESP_LOGI(TAG, "session %s uploaded (%d segments), local copies deleted",
                 session, count);
        muse_state_set_caption("Meeting uploaded");
        muse_audio_chirp(1);
    } else {
        ESP_LOGW(TAG, "upload failed (%s); segments kept, retry with notes.upload",
                 esp_err_to_name(err));
        muse_state_set_caption("Meeting kept on device (upload failed)");
    }
    return err;
}

esp_err_t muse_meeting_upload_pending(void)
{
    if (s_recording || s_uploading) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!mount_notes()) {
        return ESP_ERR_NOT_FOUND;
    }
    /* The session of the first segment file found; one call per session. */
    DIR *dir = opendir(NOTES_BASE);
    if (!dir) {
        return ESP_ERR_NOT_FOUND;
    }
    char session[33] = "";
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        size_t len = strlen(e->d_name);
        if (len > 38 && strcmp(e->d_name + len - 6, ".mnote") == 0 &&
            e->d_name[32] == '_') {
            memcpy(session, e->d_name, 32);
            session[32] = '\0';
            break;
        }
    }
    closedir(dir);
    if (!session[0]) {
        return ESP_ERR_NOT_FOUND;
    }
    return upload_session(session);
}

/* --- recorder task -------------------------------------------------------- */

static void recorder_task(void *arg)
{
    (void)arg;
    uint8_t session_bytes[MUSE_MEETING_SESSION_BYTES];
    esp_fill_random(session_bytes, sizeof(session_bytes));
    muse_meeting_session_hex(session_bytes, s_session);

    mg_opus_enc_t *enc = heap_caps_malloc(sizeof(*enc), MUSE_BIG_CAPS);
    int16_t *pcm = heap_caps_malloc(MUSE_AUDIO_CHUNK * sizeof(int16_t), MUSE_BIG_CAPS);
    uint8_t *packets = heap_caps_malloc(50 * MUSE_MEETING_PACKET_BYTES, MUSE_BIG_CAPS);
    if (!enc || !pcm || !packets || !mg_opus_enc_init(enc)) {
        ESP_LOGE(TAG, "recorder: no memory or opus init failed");
        muse_state_set_caption("Meeting recording failed to start");
        goto done;
    }

    muse_audio_chirp(1);
    muse_state_set_mode(MUSE_MODE_LISTENING);
    ESP_LOGI(TAG, "recording session %s", s_session);

    int64_t started_us = esp_timer_get_time();
    int segment = 0;
    bool failed = false;
    while (!s_stop && !failed) {
        char path[64];
        snprintf(path, sizeof(path), NOTES_BASE "/%s_%04d.mnote", s_session, segment);
        FILE *f = fopen(path, "wb");
        if (!f) {
            ESP_LOGE(TAG, "cannot open %s (notes partition full?)", path);
            failed = true;
            break;
        }
        int64_t start_ms = (int64_t)time(NULL) * 1000;
        if (start_ms < 1700000000000LL) {
            start_ms = 0;   /* clock not synced; the receiver says so */
        }
        uint8_t header[MUSE_MEETING_HEADER_BYTES];
        muse_meeting_header(header, session_bytes, segment, start_ms);
        fwrite(header, 1, sizeof(header), f);

        int in_segment = 0;
        while (!s_stop && in_segment < SEGMENT_PACKETS) {
            int batch = 0;
            float level = 0.0f;
            while (batch < 50 && in_segment + batch < SEGMENT_PACKETS && !s_stop) {
                if (muse_audio_read(pcm, MUSE_AUDIO_CHUNK) != ESP_OK) {
                    /* Codecs resting (screen asleep on battery): wait, the
                     * caption poke below keeps the next second awake. */
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
                size_t n = mg_opus_encode(enc, pcm,
                                          packets + batch * MUSE_MEETING_PACKET_BYTES);
                if (n != MUSE_MEETING_PACKET_BYTES) {
                    ESP_LOGE(TAG, "opus encode failed");
                    failed = true;
                    break;
                }
                float l = muse_audio_level(pcm, MUSE_AUDIO_CHUNK);
                if (l > level) {
                    level = l;
                }
                batch++;
            }
            if (batch > 0) {
                if (fwrite(packets, MUSE_MEETING_PACKET_BYTES, batch, f) != (size_t)batch) {
                    ESP_LOGE(TAG, "segment write failed (partition full?)");
                    failed = true;
                }
                fflush(f);
                in_segment += batch;
            }
            s_elapsed_s = (uint32_t)((esp_timer_get_time() - started_us) / 1000000);
            char elapsed[9], bar[13];
            muse_meeting_elapsed(s_elapsed_s, elapsed);
            muse_meeting_level_bar(level, bar);
            muse_state_set_caption("REC %s %s", elapsed, bar);
            muse_state_set_level(level);
            muse_state_poke();   /* a live mic keeps the screen (mic_live) */
        }
        fflush(f);
        fsync(fileno(f));
        fclose(f);
        segment++;
        size_t total = 0, used = 0;
        if (esp_littlefs_info(NOTES_LABEL, &total, &used) == ESP_OK &&
            total - used < 256 * 1024) {
            ESP_LOGW(TAG, "notes partition nearly full; stopping");
            muse_state_set_caption("Meeting stopped: storage full");
            break;
        }
    }

    muse_audio_chirp(0);
    muse_state_set_level(0);
    muse_state_set_mode(MUSE_MODE_IDLE);
    ESP_LOGI(TAG, "recorded %u s in %d segments", (unsigned)s_elapsed_s, segment);
    s_recording = false;
    upload_session(s_session);

done:
    free(enc);
    free(pcm);
    free(packets);
    s_recording = false;
    s_stop = false;
    vTaskDelete(NULL);
}

esp_err_t muse_meeting_start(void)
{
    if (s_recording || s_uploading) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!mount_notes()) {
        muse_state_set_caption("No notes storage on this board");
        return ESP_ERR_NOT_FOUND;
    }
    s_stop = false;
    s_elapsed_s = 0;
    s_recording = true;
    /* Encode scratch (20 KB) + TLS upload headroom, stack in PSRAM. */
    if (xTaskCreatePinnedToCoreWithCaps(recorder_task, "muse_meeting",
                                        16384 + MG_OPUS_ENCODE_STACK, NULL, 5, NULL,
                                        MUSE_AUDIO_CORE, MUSE_BIG_CAPS) != pdPASS) {
        s_recording = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t muse_meeting_stop(void)
{
    if (!s_recording) {
        return ESP_ERR_INVALID_STATE;
    }
    s_stop = true;   /* the task closes the segment, then uploads */
    return ESP_OK;
}

void muse_meeting_toggle(void)
{
    if (s_recording) {
        muse_meeting_stop();
    } else {
        muse_meeting_start();
    }
}

/* --- wired console -------------------------------------------------------- */

bool muse_meeting_console(const char *line)
{
    if (strncmp(line, "notes.", 6) != 0) {
        return false;
    }
    line += 6;
    if (!strcmp(line, "start")) {
        printf("@notes start %s\n", esp_err_to_name(muse_meeting_start()));
    } else if (!strcmp(line, "stop")) {
        printf("@notes stop %s\n", esp_err_to_name(muse_meeting_stop()));
    } else if (!strcmp(line, "upload")) {
        printf("@notes upload %s\n", esp_err_to_name(muse_meeting_upload_pending()));
    } else if (!strcmp(line, "status")) {
        char endpoint[ENDPOINT_MAX], token[TOKEN_MAX];
        bool have_endpoint = nvs_get("endpoint", endpoint, sizeof(endpoint));
        bool have_token = nvs_get("token", token, sizeof(token));
        size_t total = 0, used = 0;
        bool mounted = mount_notes();
        if (mounted) {
            esp_littlefs_info(NOTES_LABEL, &total, &used);
        }
        printf("@notes {\"recording\":%s,\"elapsed_s\":%u,\"mounted\":%s,"
               "\"used_kb\":%u,\"total_kb\":%u,\"endpoint_set\":%s,\"token_set\":%s}\n",
               s_recording ? "true" : "false", (unsigned)s_elapsed_s,
               mounted ? "true" : "false", (unsigned)(used / 1024),
               (unsigned)(total / 1024), have_endpoint ? "true" : "false",
               have_token ? "true" : "false");
    } else if (!strncmp(line, "endpoint=", 9)) {
        const char *url = line + 9;
        if ((strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) ||
            strlen(url) >= ENDPOINT_MAX) {
            printf("@notes endpoint rejected (want http(s):// URL)\n");
        } else {
            printf("@notes endpoint %s\n", esp_err_to_name(nvs_put("endpoint", url)));
        }
    } else if (!strncmp(line, "token=", 6)) {
        const char *token = line + 6;
        if (!token[0] || strlen(token) >= TOKEN_MAX) {
            printf("@notes token rejected\n");
        } else {
            /* Stored in NVS only; the value is never printed back. */
            printf("@notes token %s\n", esp_err_to_name(nvs_put("token", token)));
        }
    } else {
        return false;
    }
    fflush(stdout);
    return true;
}
