#include "muse_ai.h"
#include "wifi_portal.h"
#include "live_data.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "cJSON.h"

static const char *TAG = "muse_ai";

#define MUSE_API_URL          "https://api.meta.ai/v1/chat/completions"
#define MUSE_ASR_URL          "https://api.meta.ai/v1/asr/transcribe"
#define MUSE_MODEL_NAME       "muse-ember-1.1"
#define GEMINI_OPENAI_URL     "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions"
#define GEMINI_NATIVE_BASE    "https://generativelanguage.googleapis.com/v1beta/models"
#define MUSE_HTTP_TIMEOUT     20000
#define MUSE_RX_BUF_MAX       8192
#define MUSE_BACKOFF_US       (300LL * 1000000LL) /* 5-minute 429 cooldown */

static const char *const GEMINI_MODELS[4] = {
    "gemini-3.5-flash-lite",
    "gemini-3.1-flash-lite",
    "gemini-2.5-flash-lite",
    "gemini-2.5-flash",
};

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_task = NULL;

typedef enum {
    REQ_NONE = 0,
    REQ_BRIEF,
    REQ_VOICE,
} req_kind_t;

static volatile req_kind_t s_req_kind = REQ_NONE;
static volatile bool s_req_manual = false;
static volatile bool s_busy = false;
static muse_station_ctx_t s_req_ctx;
static uint8_t *s_req_wav = NULL;
static size_t s_req_wav_len = 0;

static char s_quota_date[16] = "";
static int s_quota_used = 0;
static bool s_circuit_broken = false;
static int64_t s_backoff_until_us = 0;

static muse_status_t s_status = {
    .state = MUSE_ST_IDLE,
    .has_reply = false,
    .unread = false,
    .last_was_voice = false,
    .reply_utf8 = "",
    .footer_info = "",
    .quota_used = 0,
    .quota_max = MUSE_DAILY_QUOTA_MAX,
    .backoff_rem_sec = 0,
    .last_http_status = 0,
    .last_err_hint = "",
    .seq = 0,
};

/* ───────── NVS Daily Quota Guardrail (Hard Cost Protection) ───────── */
static void load_quota_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("solari_ai", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_quota_date);
    if (nvs_get_str(h, "qdate", s_quota_date, &len) != ESP_OK) s_quota_date[0] = '\0';
    int32_t used = 0;
    if (nvs_get_i32(h, "qused", &used) == ESP_OK && used >= 0 && used <= 999) {
        s_quota_used = (int)used;
    }
    nvs_close(h);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.quota_used = s_quota_used;
    xSemaphoreGive(s_lock);
}

static void save_quota_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("solari_ai", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "qdate", s_quota_date);
    nvs_set_i32(h, "qused", (int32_t)s_quota_used);
    nvs_commit(h);
    nvs_close(h);
}

static void sync_quota_day(const char *today_date)
{
    if (!today_date || strlen(today_date) < 8) return;
    if (strcmp(s_quota_date, today_date) != 0) {
        strncpy(s_quota_date, today_date, sizeof(s_quota_date) - 1);
        s_quota_date[sizeof(s_quota_date) - 1] = '\0';
        s_quota_used = 0;
        save_quota_nvs();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.quota_used = 0;
        xSemaphoreGive(s_lock);
    }
}

/* ───────── Sanitize Markdown & Control Chars for Clean 5-Line Telegram ───────── */
static void sanitize_reply_utf8(const char *src, char *dst, size_t dst_cap)
{
    size_t di = 0;
    int char_count = 0;
    const int max_chars = 76; /* Fits cleanly in 5 lines x 16 chars without scrolling */

    const uint8_t *p = (const uint8_t *)src;
    while (*p && di + 5 < dst_cap && char_count < max_chars) {
        if (*p < 0x80) {
            char c = (char)*p++;
            if (c == '#' || c == '*' || c == '`' || c == '\r' || c == '\t') continue;
            if (c == '\n') c = ' ';
            if (c == ' ' && (di == 0 || dst[di - 1] == ' ')) continue;
            dst[di++] = c;
            char_count++;
        } else {
            int seq_len = 1;
            if ((*p & 0xE0) == 0xC0) seq_len = 2;
            else if ((*p & 0xF0) == 0xE0) seq_len = 3;
            else if ((*p & 0xF8) == 0xF0) seq_len = 4;

            bool ok = true;
            for (int k = 1; k < seq_len; k++) {
                if (!p[k]) { ok = false; break; }
            }
            if (!ok) break;
            if (seq_len == 4) { p += 4; continue; }
            if (di + seq_len >= dst_cap) break;
            for (int k = 0; k < seq_len; k++) dst[di++] = (char)*p++;
            char_count++;
        }
    }
    while (di > 0 && dst[di - 1] == ' ') di--;
    dst[di] = '\0';
}

/* ───────── PSRAM Helpers & Chunked Streaming HTTPS POST ───────── */
static void *alloc_psram_buf(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(n);
    return p;
}

static void set_state_locked(muse_state_t st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = st;
    s_status.seq++;
    xSemaphoreGive(s_lock);
}

static void record_http_hint(esp_err_t err, int http_status)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.last_http_status = http_status;
    if (http_status > 0) {
        snprintf(s_status.last_err_hint, sizeof(s_status.last_err_hint), "HTTP %d", http_status);
    } else {
        snprintf(s_status.last_err_hint, sizeof(s_status.last_err_hint), "%.20s", esp_err_to_name(err));
    }
    xSemaphoreGive(s_lock);
}

/* Chunked-write HTTPS POST (streams large payloads in 4KB chunks — zero internal SRAM bloat!) */
static esp_err_t https_post_stream(const char *url,
                                   const char *hdr_name, const char *hdr_val,
                                   const char *content_type,
                                   const char *body, size_t body_len,
                                   char *rx_buf, size_t rx_cap, int *rx_len_out,
                                   int *http_status_out)
{
    *rx_len_out = 0;
    *http_status_out = 0;
    rx_buf[0] = '\0';

    esp_http_client_config_t hcfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = MUSE_HTTP_TIMEOUT,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .user_agent = "SolariStation/1.0",
    };

    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) return ESP_ERR_NO_MEM;

    esp_http_client_set_header(client, "Content-Type", content_type);
    if (hdr_name && hdr_val) {
        esp_http_client_set_header(client, hdr_name, hdr_val);
    }

    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err == ESP_OK) {
        size_t sent = 0;
        while (sent < body_len) {
            size_t chunk = (body_len - sent > 4096) ? 4096 : (body_len - sent);
            int w = esp_http_client_write(client, body + sent, (int)chunk);
            if (w <= 0) { err = ESP_FAIL; break; }
            sent += (size_t)w;
        }
        if (err == ESP_OK) {
            int content_len = esp_http_client_fetch_headers(client);
            (void)content_len;
            *http_status_out = esp_http_client_get_status_code(client);
            size_t got = 0;
            while (got + 1 < rx_cap) {
                int r = esp_http_client_read(client, rx_buf + got, (int)(rx_cap - 1 - got));
                if (r <= 0) break;
                got += (size_t)r;
            }
            rx_buf[got] = '\0';
            *rx_len_out = (int)got;
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

static bool preflight_checks(const muse_station_ctx_t *ctx, bool manual,
                             wifi_status_t *ws_out, char api_key_out[256])
{
    wifi_portal_get_status(ws_out);

    if (ws_out->state != WIFI_ST_NTP_SYNCED) {
        set_state_locked(MUSE_ST_NEED_WIFI_NTP);
        return false;
    }

    if (!wifi_portal_get_muse_key(api_key_out, 256)) {
        set_state_locked(MUSE_ST_NO_KEY);
        return false;
    }

    if (s_circuit_broken && !manual) {
        memset(api_key_out, 0, 256);
        set_state_locked(MUSE_ST_KEY_ERROR);
        return false;
    }

    sync_quota_day(ctx->date_str);
    if (s_quota_used >= MUSE_DAILY_QUOTA_MAX) {
        memset(api_key_out, 0, 256);
        set_state_locked(MUSE_ST_DAILY_CAP);
        return false;
    }

    int64_t now_us = esp_timer_get_time();
    if (now_us < s_backoff_until_us) {
        memset(api_key_out, 0, 256);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = MUSE_ST_WAIT_5M;
        s_status.backoff_rem_sec = (int)((s_backoff_until_us - now_us) / 1000000LL);
        s_status.seq++;
        xSemaphoreGive(s_lock);
        return false;
    }
    return true;
}

static void wait_live_data_idle(void)
{
    for (int i = 0; i < 16; i++) {
        live_data_t ld_chk;
        live_data_get(&ld_chk);
        if (!ld_chk.fetching) break;
        vTaskDelay(pdMS_TO_TICKS(150));
    }
}

static void commit_success_reply(const char *raw_content, const char *footer_text, bool is_voice)
{
    char clean[320];
    sanitize_reply_utf8(raw_content, clean, sizeof(clean));
    s_circuit_broken = false;
    s_quota_used++;
    save_quota_nvs();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strncpy(s_status.reply_utf8, clean, sizeof(s_status.reply_utf8) - 1);
    s_status.reply_utf8[sizeof(s_status.reply_utf8) - 1] = '\0';
    strncpy(s_status.footer_info, footer_text, sizeof(s_status.footer_info) - 1);
    s_status.footer_info[sizeof(s_status.footer_info) - 1] = '\0';
    s_status.has_reply = true;
    s_status.unread = true;
    s_status.last_was_voice = is_voice;
    s_status.quota_used = s_quota_used;
    s_status.state = MUSE_ST_OK;
    s_status.seq++;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "AI %s ready (quota %d/%d)", is_voice ? "voice reply" : "briefing",
             s_quota_used, MUSE_DAILY_QUOTA_MAX);
}

static void handle_http_failure(esp_err_t err, int http_status, const char *rx_buf, int rx_len)
{
    record_http_hint(err, http_status);
    if (rx_len > 0) {
        ESP_LOGW(TAG, "AI error snippet: %.160s", rx_buf);
    }
    if (http_status == 401 || http_status == 402 || http_status == 403) {
        s_circuit_broken = true;
        set_state_locked(MUSE_ST_KEY_ERROR);
    } else if (http_status == 429) {
        s_backoff_until_us = esp_timer_get_time() + MUSE_BACKOFF_US;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = MUSE_ST_WAIT_5M;
        s_status.backoff_rem_sec = 300;
        s_status.seq++;
        xSemaphoreGive(s_lock);
    } else {
        set_state_locked(MUSE_ST_NET_ERROR);
    }
}

/* ───────── Phase 4A: Text Briefing Request ───────── */
static void run_briefing_request(const muse_station_ctx_t *ctx, bool manual)
{
    wifi_status_t ws;
    char api_key[256] = "";
    if (!preflight_checks(ctx, manual, &ws, api_key)) return;

    s_busy = true;
    set_state_locked(MUSE_ST_THINKING);
    wait_live_data_idle();

    live_data_t ld;
    live_data_get(&ld);

    char user_prompt[384];
    snprintf(user_prompt, sizeof(user_prompt),
             "時間:%s %02d:%02d 城市:%s 氣溫:%d度 降雨機率:%d%% 天氣:%s | "
             "USD/TWD:%.2f 100JPY/TWD:%.2f BTC:%.1fK | "
             "專注累積:%lu趟(%lu分) 今日習慣:%lu/%lu 路線:%s往%s。請寫一則60字內繁體中文車站電報簡報。",
             ctx->date_str, ctx->hour, ctx->minute,
             ld.weather_valid ? ld.city : ws.city,
             ld.weather_valid ? ld.temp_c : 24,
             ld.weather_valid ? ld.rain_prob : 0,
             ld.weather_valid ? ld.cond_code : "UNKNOWN",
             ld.fx_valid ? ld.usd_twd : 0.0f,
             ld.fx_valid ? ld.jpy100_twd : 0.0f,
             ld.btc_valid ? (ld.btc_usd / 1000.0f) : 0.0f,
             (unsigned long)ctx->trips_total,
             (unsigned long)ctx->focus_mins_total,
             (unsigned long)ctx->habit_today,
             (unsigned long)ctx->habit_goal,
             ctx->station_from, ctx->station_to);

    bool use_muse = (strcmp(ws.ai_provider, "MUSE") == 0);
    const char *api_url = use_muse ? MUSE_API_URL : GEMINI_OPENAI_URL;
    static const char *const MUSE_MODELS[4] = { MUSE_MODEL_NAME, NULL, NULL, NULL };
    const char *const *models = use_muse ? MUSE_MODELS : GEMINI_MODELS;

    char *rx_buf = alloc_psram_buf(MUSE_RX_BUF_MAX);
    if (!rx_buf) {
        memset(api_key, 0, sizeof(api_key));
        s_busy = false;
        set_state_locked(MUSE_ST_NET_ERROR);
        return;
    }

    char auth_hdr[280];
    snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", api_key);
    memset(api_key, 0, sizeof(api_key));

    int http_status = 0, rx_len = 0;
    esp_err_t err = ESP_FAIL;

    for (int attempt = 0; attempt < 4 && models[attempt] != NULL; attempt++) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "model", models[attempt]);
        cJSON_AddNumberToObject(root, "max_tokens", 240);
        cJSON_AddNumberToObject(root, "temperature", 0.6);

        cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
        cJSON *m_sys = cJSON_CreateObject();
        cJSON_AddStringToObject(m_sys, "role", "system");
        cJSON_AddStringToObject(m_sys, "content",
            "你是台灣復古火車站「Solari Station」的智慧電報員。"
            "請用親切精簡的繁體中文（台灣用語）寫今日車站電報簡報。"
            "嚴格規則：純文字、禁止任何Markdown符號（不可用#*`-）、不要條列換行、"
            "總長度必須在62個字以內（含標點），重點提醒帶傘、匯率與專注鼓勵。");
        cJSON_AddItemToArray(msgs, m_sys);

        cJSON *m_usr = cJSON_CreateObject();
        cJSON_AddStringToObject(m_usr, "role", "user");
        cJSON_AddStringToObject(m_usr, "content", user_prompt);
        cJSON_AddItemToArray(msgs, m_usr);

        char *post_body = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!post_body) break;

        err = https_post_stream(api_url, "Authorization", auth_hdr, "application/json",
                                post_body, strlen(post_body),
                                rx_buf, MUSE_RX_BUF_MAX, &rx_len, &http_status);
        free(post_body);

        ESP_LOGI(TAG, "AI BRIEF [%s/%s]: err=%s status=%d rx_len=%d",
                 use_muse ? "MUSE" : "GEMINI", models[attempt],
                 esp_err_to_name(err), http_status, rx_len);

        if (err == ESP_OK && http_status >= 200 && http_status < 300) break;
        if (http_status != 404 && http_status != 400) break;
    }

    memset(auth_hdr, 0, sizeof(auth_hdr));

    if (err == ESP_OK && http_status >= 200 && http_status < 300 && rx_len > 0) {
        cJSON *resp = cJSON_Parse(rx_buf);
        const char *content = NULL;
        if (resp) {
            cJSON *choices = cJSON_GetObjectItem(resp, "choices");
            cJSON *c0 = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
            cJSON *msg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
            cJSON *txt = msg ? cJSON_GetObjectItem(msg, "content") : NULL;
            if (cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                content = txt->valuestring;
            }
        }
        if (content) {
            char footer[40];
            snprintf(footer, sizeof(footer), "%02d:%02d %.10s",
                     ctx->hour, ctx->minute, ld.weather_valid ? ld.city : ws.city);
            commit_success_reply(content, footer, false);
        } else {
            handle_http_failure(err, http_status, rx_buf, rx_len);
        }
        cJSON_Delete(resp);
    } else {
        handle_http_failure(err, http_status, rx_buf, rx_len);
    }

    free(rx_buf);
    s_busy = false;
}

/* ───────── Phase 4B: Push-to-Talk Voice Q&A (Gemini Single-Call Audio + Meta Muse ASR->Chat) ───────── */
static void run_voice_request(const muse_station_ctx_t *ctx, uint8_t *wav_buf, size_t wav_len)
{
    wifi_status_t ws;
    char api_key[256] = "";
    if (!preflight_checks(ctx, true, &ws, api_key)) {
        memset(wav_buf, 0, wav_len);
        free(wav_buf);
        return;
    }

    s_busy = true;
    set_state_locked(MUSE_ST_SENDING);
    wait_live_data_idle();

    live_data_t ld;
    live_data_get(&ld);

    bool use_muse = (strcmp(ws.ai_provider, "MUSE") == 0);
    char *rx_buf = alloc_psram_buf(MUSE_RX_BUF_MAX);
    if (!rx_buf) {
        memset(api_key, 0, sizeof(api_key));
        memset(wav_buf, 0, wav_len);
        free(wav_buf);
        s_busy = false;
        set_state_locked(MUSE_ST_NET_ERROR);
        return;
    }

    char ctx_hint[512];
    int usd_c = ld.fx_valid ? (int)(ld.usd_twd * 100.0f) : 0;
    int jpy_c = ld.fx_valid ? (int)(ld.jpy100_twd * 100.0f) : 0;
    int btc_k = ld.btc_valid ? (int)(ld.btc_usd / 100.0f) : 0;
    snprintf(ctx_hint, sizeof(ctx_hint),
             "你是台灣復古火車站Solari Station語音助理。請聽這段中文語音提問並直接回答"
             "（站內即時：%.10s %d度 降雨%d%%、美金%d.%02d、日圓%d.%02d、BTC %d.%dK、專注%lu趟）。"
             "規則：繁體中文台灣用語、純文字禁Markdown符號、不換行、限62字內。若無聲音請溫和提醒再說一次。",
             ld.weather_valid ? ld.city : ws.city,
             (ld.weather_valid ? ld.temp_c : 24) % 100,
             (ld.weather_valid ? ld.rain_prob : 0) % 100,
             (usd_c / 100) % 1000, abs(usd_c) % 100,
             (jpy_c / 100) % 1000, abs(jpy_c) % 100,
             (btc_k / 10) % 1000, abs(btc_k) % 10,
             (unsigned long)(ctx->trips_total % 10000));

    int http_status = 0, rx_len = 0;
    esp_err_t err = ESP_FAIL;

    if (!use_muse) {
        /* Google Gemini Native Audio: 1 single HTTPS POST with x-goog-api-key header + Base64 WAV */
        size_t b64_cap = ((wav_len + 2) / 3) * 4 + 8;
        char *b64_buf = alloc_psram_buf(b64_cap);
        size_t b64_len = 0;
        if (b64_buf && mbedtls_base64_encode((unsigned char *)b64_buf, b64_cap, &b64_len, wav_buf, wav_len) == 0) {
            b64_buf[b64_len] = '\0';
        } else {
            free(b64_buf);
            b64_buf = NULL;
        }
        /* Scrub raw WAV immediately once Base64 encoded */
        memset(wav_buf, 0, wav_len);
        free(wav_buf);
        wav_buf = NULL;

        if (!b64_buf) {
            memset(api_key, 0, sizeof(api_key));
            free(rx_buf);
            s_busy = false;
            set_state_locked(MUSE_ST_NET_ERROR);
            return;
        }

        /* Build native Gemini JSON cleanly in PSRAM */
        size_t json_cap = b64_len + 1280;
        char *json_body = alloc_psram_buf(json_cap);
        if (json_body) {
            int head_len = snprintf(json_body, json_cap,
                "{\"contents\":[{\"parts\":[{\"text\":\"%s\"},"
                "{\"inline_data\":{\"mime_type\":\"audio/wav\",\"data\":\"",
                ctx_hint);
            memcpy(json_body + head_len, b64_buf, b64_len);
            const char *tail = "\"}}]}],\"generationConfig\":{\"maxOutputTokens\":240,\"temperature\":0.5}}";
            size_t tail_len = strlen(tail);
            memcpy(json_body + head_len + b64_len, tail, tail_len + 1);
            size_t json_len = (size_t)head_len + b64_len + tail_len;

            memset(b64_buf, 0, b64_cap);
            free(b64_buf);
            b64_buf = NULL;

            set_state_locked(MUSE_ST_THINKING);

            for (int attempt = 0; attempt < 4; attempt++) {
                char url[160];
                snprintf(url, sizeof(url), "%s/%s:generateContent",
                         GEMINI_NATIVE_BASE, GEMINI_MODELS[attempt]);
                err = https_post_stream(url, "x-goog-api-key", api_key, "application/json",
                                        json_body, json_len,
                                        rx_buf, MUSE_RX_BUF_MAX, &rx_len, &http_status);
                ESP_LOGI(TAG, "GEMINI VOICE [%s]: err=%s status=%d rx_len=%d",
                         GEMINI_MODELS[attempt], esp_err_to_name(err), http_status, rx_len);
                if (err == ESP_OK && http_status >= 200 && http_status < 300) break;
                if (http_status != 404 && http_status != 400) break;
            }

            memset(json_body, 0, json_cap);
            free(json_body);
        } else {
            memset(b64_buf, 0, b64_cap);
            free(b64_buf);
        }

        memset(api_key, 0, sizeof(api_key));

        if (err == ESP_OK && http_status >= 200 && http_status < 300 && rx_len > 0) {
            cJSON *resp = cJSON_Parse(rx_buf);
            const char *content = NULL;
            if (resp) {
                cJSON *cands = cJSON_GetObjectItem(resp, "candidates");
                cJSON *c0 = cJSON_IsArray(cands) ? cJSON_GetArrayItem(cands, 0) : NULL;
                cJSON *cnt = c0 ? cJSON_GetObjectItem(c0, "content") : NULL;
                cJSON *parts = cnt ? cJSON_GetObjectItem(cnt, "parts") : NULL;
                cJSON *p0 = cJSON_IsArray(parts) ? cJSON_GetArrayItem(parts, 0) : NULL;
                cJSON *txt = p0 ? cJSON_GetObjectItem(p0, "text") : NULL;
                if (cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                    content = txt->valuestring;
                }
            }
            if (content) {
                char footer[40];
                snprintf(footer, sizeof(footer), "%02d:%02d VOICE", ctx->hour, ctx->minute);
                commit_success_reply(content, footer, true);
            } else {
                handle_http_failure(err, http_status, rx_buf, rx_len);
            }
            cJSON_Delete(resp);
        } else {
            handle_http_failure(err, http_status, rx_buf, rx_len);
        }
    } else {
        /* Meta Muse 2-Step: POST /v1/asr/transcribe (multipart WAV) -> POST /v1/chat/completions */
        char auth_hdr[280];
        snprintf(auth_hdr, sizeof(auth_hdr), "Bearer %s", api_key);
        memset(api_key, 0, sizeof(api_key));

        const char *bnd = "SolariWavBoundary4B";
        char head_part[320];
        int hlen = snprintf(head_part, sizeof(head_part),
            "--%s\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nmuse-voice-transcribe-1.0\r\n"
            "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
            "Content-Type: audio/wav\r\n\r\n", bnd, bnd);
        char tail_part[64];
        int tlen = snprintf(tail_part, sizeof(tail_part), "\r\n--%s--\r\n", bnd);

        size_t mp_len = (size_t)hlen + wav_len + (size_t)tlen;
        char *mp_buf = alloc_psram_buf(mp_len + 4);
        char transcript[256] = "";

        if (mp_buf) {
            memcpy(mp_buf, head_part, hlen);
            memcpy(mp_buf + hlen, wav_buf, wav_len);
            memcpy(mp_buf + hlen + wav_len, tail_part, tlen);
        }
        memset(wav_buf, 0, wav_len);
        free(wav_buf);

        if (mp_buf) {
            char ct[64];
            snprintf(ct, sizeof(ct), "multipart/form-data; boundary=%s", bnd);
            err = https_post_stream(MUSE_ASR_URL, "Authorization", auth_hdr, ct,
                                    mp_buf, mp_len, rx_buf, MUSE_RX_BUF_MAX, &rx_len, &http_status);
            memset(mp_buf, 0, mp_len);
            free(mp_buf);
            ESP_LOGI(TAG, "MUSE ASR: err=%s status=%d rx_len=%d", esp_err_to_name(err), http_status, rx_len);

            if (err == ESP_OK && http_status >= 200 && http_status < 300 && rx_len > 0) {
                cJSON *asr = cJSON_Parse(rx_buf);
                cJSON *txt = asr ? cJSON_GetObjectItem(asr, "text") : NULL;
                if (cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                    strncpy(transcript, txt->valuestring, sizeof(transcript) - 1);
                }
                cJSON_Delete(asr);
            }
        }

        if (transcript[0] != '\0') {
            set_state_locked(MUSE_ST_THINKING);
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "model", MUSE_MODEL_NAME);
            cJSON_AddNumberToObject(root, "max_tokens", 200);
            cJSON_AddNumberToObject(root, "temperature", 0.5);
            cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
            cJSON *ms = cJSON_CreateObject();
            cJSON_AddStringToObject(ms, "role", "system");
            cJSON_AddStringToObject(ms, "content", ctx_hint);
            cJSON_AddItemToArray(msgs, ms);
            cJSON *mu = cJSON_CreateObject();
            cJSON_AddStringToObject(mu, "role", "user");
            cJSON_AddStringToObject(mu, "content", transcript);
            cJSON_AddItemToArray(msgs, mu);

            char *post_body = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            if (post_body) {
                err = https_post_stream(MUSE_API_URL, "Authorization", auth_hdr, "application/json",
                                        post_body, strlen(post_body),
                                        rx_buf, MUSE_RX_BUF_MAX, &rx_len, &http_status);
                free(post_body);
            }

            if (err == ESP_OK && http_status >= 200 && http_status < 300 && rx_len > 0) {
                cJSON *resp = cJSON_Parse(rx_buf);
                cJSON *choices = resp ? cJSON_GetObjectItem(resp, "choices") : NULL;
                cJSON *c0 = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
                cJSON *msg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
                cJSON *txt = msg ? cJSON_GetObjectItem(msg, "content") : NULL;
                if (cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                    char footer[40];
                    snprintf(footer, sizeof(footer), "%02d:%02d VOICE", ctx->hour, ctx->minute);
                    commit_success_reply(txt->valuestring, footer, true);
                } else {
                    handle_http_failure(err, http_status, rx_buf, rx_len);
                }
                cJSON_Delete(resp);
            } else {
                handle_http_failure(err, http_status, rx_buf, rx_len);
            }
        } else {
            handle_http_failure(err, http_status, rx_buf, rx_len);
        }
        memset(auth_hdr, 0, sizeof(auth_hdr));
    }

    free(rx_buf);
    s_busy = false;
}

static void muse_ai_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "AI briefing & voice worker ready on Core %d", xPortGetCoreID());

    while (1) {
        if (s_req_kind != REQ_NONE) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            req_kind_t kind = s_req_kind;
            muse_station_ctx_t local_ctx = s_req_ctx;
            bool manual = s_req_manual;
            uint8_t *wav = s_req_wav;
            size_t wav_len = s_req_wav_len;
            s_req_kind = REQ_NONE;
            s_req_wav = NULL;
            s_req_wav_len = 0;
            xSemaphoreGive(s_lock);

            if (kind == REQ_BRIEF) {
                run_briefing_request(&local_ctx, manual);
            } else if (kind == REQ_VOICE && wav && wav_len > 44) {
                run_voice_request(&local_ctx, wav, wav_len);
            } else if (wav) {
                memset(wav, 0, wav_len);
                free(wav);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void muse_ai_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    load_quota_nvs();
    xTaskCreatePinnedToCore(muse_ai_task, "muse_ai", 8192, NULL, 2, &s_task, 0);
}

bool muse_ai_request_brief(const muse_station_ctx_t *ctx, bool manual)
{
    if (!ctx || !s_lock || s_busy || s_req_kind != REQ_NONE) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req_ctx = *ctx;
    s_req_manual = manual;
    s_req_kind = REQ_BRIEF;
    xSemaphoreGive(s_lock);
    return true;
}

bool muse_ai_request_voice(const muse_station_ctx_t *ctx, uint8_t *wav_buf, size_t wav_len)
{
    if (!ctx || !wav_buf || wav_len <= 44 || !s_lock || s_busy || s_req_kind != REQ_NONE) {
        if (wav_buf) {
            memset(wav_buf, 0, wav_len);
            free(wav_buf);
        }
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req_ctx = *ctx;
    s_req_wav = wav_buf;
    s_req_wav_len = wav_len;
    s_req_kind = REQ_VOICE;
    xSemaphoreGive(s_lock);
    return true;
}

void muse_ai_notify_too_short(void)
{
    if (!s_lock) return;
    set_state_locked(MUSE_ST_TOO_SHORT);
}

void muse_ai_mark_read(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.unread = false;
    xSemaphoreGive(s_lock);
}

void muse_ai_on_credentials_changed(void)
{
    if (!s_lock) return;
    s_circuit_broken = false;
    s_backoff_until_us = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.state == MUSE_ST_KEY_ERROR || s_status.state == MUSE_ST_NO_KEY) {
        s_status.state = MUSE_ST_IDLE;
        s_status.seq++;
    }
    xSemaphoreGive(s_lock);
}

bool muse_ai_is_busy(void)
{
    return s_busy || (s_req_kind != REQ_NONE);
}

void muse_ai_get_status(muse_status_t *out)
{
    if (!out || !s_lock) return;
    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    if (s_backoff_until_us > now_us) {
        out->backoff_rem_sec = (int)((s_backoff_until_us - now_us) / 1000000LL);
    } else {
        out->backoff_rem_sec = 0;
    }
    xSemaphoreGive(s_lock);
}
