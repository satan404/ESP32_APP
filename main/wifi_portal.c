#include "wifi_portal.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "wifi_portal";

#define AP_SSID             "SOLARI-SETUP"
#define AP_IP_STR           "192.168.4.1"
#define MAX_SCANNED_APS     10
#define PORTAL_TIMEOUT_US   (300LL * 1000000LL) /* 5-minute auto-close security guardrail */
#define MUSE_KEY_MAX_LEN    256

static SemaphoreHandle_t s_lock = NULL;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static httpd_handle_t s_httpd = NULL;
static TaskHandle_t s_dns_task = NULL;
static volatile bool s_dns_running = false;
static int64_t s_portal_deadline_us = 0;

static wifi_status_t s_status = {
    .state = WIFI_ST_OFFLINE,
    .ssid = "",
    .ip_str = "",
    .city = "TAIPEI",
    .ai_provider = "GEMINI",
    .ap_pass = "",
    .portal_rem_sec = 0,
    .has_credentials = false,
    .has_muse_key = false,
    .ntp_synced = false,
};

static char s_saved_ssid[33] = "";
static char s_saved_pass[65] = "";
static char s_saved_city[24] = "TAIPEI";
static char s_saved_ai_prov[16] = "GEMINI";
static char s_saved_muse_key[MUSE_KEY_MAX_LEN] = "";
static int s_retry_count = 0;
static bool s_sntp_started = false;
static volatile bool s_time_sync_pending = false;

static char s_scanned_ssids[MAX_SCANNED_APS][33];
static int s_scanned_count = 0;

static void start_sta_connect(void);

/* ───────── NVS Credentials (Never logged!) ───────── */
static void load_wifi_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("solari_wifi", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_saved_ssid);
    if (nvs_get_str(h, "ssid", s_saved_ssid, &len) != ESP_OK) s_saved_ssid[0] = '\0';
    len = sizeof(s_saved_pass);
    if (nvs_get_str(h, "pass", s_saved_pass, &len) != ESP_OK) s_saved_pass[0] = '\0';
    len = sizeof(s_saved_city);
    if (nvs_get_str(h, "city", s_saved_city, &len) != ESP_OK) strcpy(s_saved_city, "TAIPEI");
    len = sizeof(s_saved_ai_prov);
    if (nvs_get_str(h, "aiprov", s_saved_ai_prov, &len) != ESP_OK) strcpy(s_saved_ai_prov, "GEMINI");
    len = sizeof(s_saved_muse_key);
    if (nvs_get_str(h, "mkey", s_saved_muse_key, &len) != ESP_OK) s_saved_muse_key[0] = '\0';
    nvs_close(h);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.has_credentials = (s_saved_ssid[0] != '\0');
    s_status.has_muse_key    = (s_saved_muse_key[0] != '\0');
    strncpy(s_status.ssid, s_saved_ssid, sizeof(s_status.ssid) - 1);
    strncpy(s_status.city, s_saved_city, sizeof(s_status.city) - 1);
    strncpy(s_status.ai_provider, s_saved_ai_prov, sizeof(s_status.ai_provider) - 1);
    xSemaphoreGive(s_lock);
}

static void save_wifi_nvs(const char *ssid, const char *pass, const char *city,
                          const char *ai_prov, const char *new_key, bool clear_key)
{
    nvs_handle_t h;
    if (nvs_open("solari_wifi", NVS_READWRITE, &h) != ESP_OK) return;

    const char *prov = (ai_prov && strcmp(ai_prov, "MUSE") == 0) ? "MUSE" : "GEMINI";
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_set_str(h, "city", city);
    nvs_set_str(h, "aiprov", prov);

    if (clear_key) {
        nvs_erase_key(h, "mkey");
        memset(s_saved_muse_key, 0, sizeof(s_saved_muse_key));
    } else if (new_key && new_key[0] != '\0') {
        nvs_set_str(h, "mkey", new_key);
        strncpy(s_saved_muse_key, new_key, sizeof(s_saved_muse_key) - 1);
        s_saved_muse_key[sizeof(s_saved_muse_key) - 1] = '\0';
    }

    nvs_commit(h);
    nvs_close(h);

    strncpy(s_saved_ssid, ssid, sizeof(s_saved_ssid) - 1);
    s_saved_ssid[sizeof(s_saved_ssid) - 1] = '\0';
    strncpy(s_saved_pass, pass, sizeof(s_saved_pass) - 1);
    s_saved_pass[sizeof(s_saved_pass) - 1] = '\0';
    strncpy(s_saved_city, city, sizeof(s_saved_city) - 1);
    s_saved_city[sizeof(s_saved_city) - 1] = '\0';
    strncpy(s_saved_ai_prov, prov, sizeof(s_saved_ai_prov) - 1);
    s_saved_ai_prov[sizeof(s_saved_ai_prov) - 1] = '\0';

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.has_credentials = (s_saved_ssid[0] != '\0');
    s_status.has_muse_key    = (s_saved_muse_key[0] != '\0');
    strncpy(s_status.ssid, s_saved_ssid, sizeof(s_status.ssid) - 1);
    strncpy(s_status.city, s_saved_city, sizeof(s_status.city) - 1);
    strncpy(s_status.ai_provider, s_saved_ai_prov, sizeof(s_status.ai_provider) - 1);
    xSemaphoreGive(s_lock);
}

/* ───────── SNTP Taiwan Time Sync (CST-8) ───────── */
static void on_sntp_sync(struct timeval *tv)
{
    (void)tv;
    ESP_LOGI(TAG, "SNTP time synchronized (Taiwan CST-8)!");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.ntp_synced = true;
    if (s_status.state == WIFI_ST_CONNECTED) {
        s_status.state = WIFI_ST_NTP_SYNCED;
    }
    xSemaphoreGive(s_lock);
    s_time_sync_pending = true;
}

static void start_sntp_once(void)
{
    setenv("TZ", "CST-8", 1);
    tzset();
    if (s_sntp_started) {
        esp_sntp_restart();
        return;
    }
    s_sntp_started = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "tock.stdtime.gov.tw");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_setservername(2, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(on_sntp_sync);
    esp_sntp_init();
}

/* ───────── URL Form Decoding Helpers (Expanded for Long API Keys) ───────── */
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_size)
{
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 1 < dst_size; i++) {
        if (src[i] == '+') {
            dst[di++] = ' ';
        } else if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[di++] = (char)((hi << 4) | lo);
                i += 2;
            }
        } else {
            dst[di++] = src[i];
        }
    }
    dst[di] = '\0';
}

static void trim_whitespace(char *s)
{
    if (!s) return;
    size_t start = 0;
    while (s[start] && isspace((unsigned char)s[start])) start++;
    if (start > 0) memmove(s, s + start, strlen(s + start) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
}

static bool extract_form_field(const char *body, const char *key, char *out, size_t out_size)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *vstart = p + klen + 1;
            const char *vend = strchr(vstart, '&');
            size_t vlen = vend ? (size_t)(vend - vstart) : strlen(vstart);
            char raw[320]; /* Expanded from 128B to safely decode long Meta API Keys */
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, vstart, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, out_size);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

/* ───────── Portal Auto-Timeout & DNS Hijack Server (UDP 53 -> 192.168.4.1) ───────── */
static void portal_timeout_stop_task(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "Captive Portal 5-min security timeout reached — closing AP");
    wifi_portal_stop_setup();
    vTaskDelete(NULL);
}

static void dns_hijack_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    uint8_t buf[512];
    bool timed_out = false;
    while (s_dns_running) {
        /* Update 5-minute countdown & enforce auto-close security guardrail */
        int64_t rem_us = s_portal_deadline_us - esp_timer_get_time();
        if (rem_us <= 0) {
            timed_out = true;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.portal_rem_sec = 0;
            xSemaphoreGive(s_lock);
            break;
        }
        int rem_s = (int)((rem_us + 999999LL) / 1000000LL);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.portal_rem_sec = rem_s;
        xSemaphoreGive(s_lock);

        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&client, &clen);
        if (len < 12) continue;

        /* Find exact end of first DNS question (handles modern iOS/Android EDNS0 OPT records) */
        int pos = 12;
        while (pos < len && buf[pos] != 0) {
            if ((buf[pos] & 0xC0) == 0xC0) { pos += 2; break; }
            pos += buf[pos] + 1;
        }
        if (pos < len && buf[pos] == 0) pos++;
        pos += 4; /* QTYPE (2) + QCLASS (2) */
        if (pos > len || pos + 16 > (int)sizeof(buf)) continue;

        buf[2] = 0x81; buf[3] = 0x80;
        buf[4] = 0x00; buf[5] = 0x01;
        buf[6] = 0x00; buf[7] = 0x01;
        buf[8] = 0x00; buf[9] = 0x00;
        buf[10] = 0x00; buf[11] = 0x00;

        const uint8_t ans[16] = {
            0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C, 0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(buf + pos, ans, 16);
        sendto(sock, buf, pos + 16, 0, (struct sockaddr *)&client, clen);
    }

    close(sock);
    s_dns_task = NULL;
    if (timed_out) {
        xTaskCreatePinnedToCore(portal_timeout_stop_task, "portal_tmo", 3072, NULL, 2, NULL, 0);
    }
    vTaskDelete(NULL);
}

/* ───────── Captive Portal HTTP Handlers (Zero-JS Write-Only Secure Form) ───────── */
static void delayed_switch_to_sta_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));
    start_sta_connect();
    vTaskDelete(NULL);
}

static void html_escape_copy(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_size; i++) {
        char c = src[i];
        if (c == '\'' || c == '"' || c == '<' || c == '>' || c == '&') continue;
        dst[j++] = c;
    }
    dst[j] = '\0';
}

static void *alloc_psram_or_heap(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(bytes);
    return p;
}

static esp_err_t portal_root_handler(httpd_req_t *req)
{
    const size_t cap = 8192;
    char *html = alloc_psram_or_heap(cap);
    if (!html) return ESP_ERR_NO_MEM;

    bool has_key = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    has_key = s_status.has_muse_key;
    xSemaphoreGive(s_lock);

    int off = 0;
    off += snprintf(html + off, cap - off,
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Solari Station 安全設定</title>"
        "<style>"
        "body{margin:0;padding:14px;background:#0c0d11;color:#f4f1e8;font-family:-apple-system,sans-serif;}"
        ".card{max-width:420px;margin:0 auto;background:#181a21;border:2px solid #e8b652;border-radius:12px;padding:16px;}"
        "h2{margin:0 0 4px;color:#e8b652;letter-spacing:1px;font-size:20px;}"
        ".sec{margin-top:16px;padding-top:12px;border-top:1px solid #323644;}"
        ".sec-t{color:#e8b652;font-size:15px;font-weight:bold;margin:0 0 8px;}"
        "p{margin:0 0 10px;color:#9ea5b4;font-size:13px;line-height:1.45;}"
        "label{display:block;margin:10px 0 5px;color:#e8b652;font-size:13px;font-weight:bold;}"
        "input[type=text],input[type=password],select{width:100%%;box-sizing:border-box;padding:11px;border-radius:8px;border:1px solid #4a5164;background:#101218;color:#f4f1e8;font-size:16px;}"
        ".chk{display:flex;align-items:center;gap:8px;margin-top:10px;color:#f4f1e8;font-size:13px;font-weight:normal;}"
        ".chk input{width:18px;height:18px;}"
        ".warn{margin-top:12px;padding:10px 12px;border:1px solid #e5582b;border-radius:8px;background:#251814;color:#f6d9c8;font-size:12px;line-height:1.5;}"
        ".ok{color:#48d084;font-weight:bold;} .muted{color:#9ea5b4;}"
        "button{width:100%%;margin-top:18px;padding:14px;border:none;border-radius:8px;background:#e5582b;color:#fff;font-size:16px;font-weight:bold;}"
        "</style></head><body><div class='card'>"
        "<h2>SOLARI STATION</h2>"
        "<p>安全 WPA2 配網中心（5 分鐘後自動關閉熱點，僅限單機連線）。</p>"
        "<form method='POST' action='/save'>"
        "<div class='sec-t'>一、家中 2.4GHz Wi-Fi 與城市</div>"
        "<label>1. 選擇附近 Wi-Fi</label>"
        "<select name='ssid_pick'>"
        "<option value=''>-- 請選擇（或在下方保留／手動輸入）--</option>");

    for (int i = 0; i < s_scanned_count && off < (int)(cap - 2800); i++) {
        char safe[33];
        html_escape_copy(s_scanned_ssids[i], safe, sizeof(safe));
        if (safe[0] == '\0') continue;
        off += snprintf(html + off, cap - off,
                        "<option value='%s'>%s</option>", safe, safe);
    }

    char safe_saved[33];
    html_escape_copy(s_saved_ssid, safe_saved, sizeof(safe_saved));
    const char *pass_ph = (s_saved_pass[0] != '\0') ? "已儲存密碼（留空維持不變）" : "請輸入 Wi-Fi 密碼";
    const char *key_ph  = has_key ? "已設定金鑰（留空維持不變）" : "貼上 Gemini 或 Meta Muse API Key";

    off += snprintf(html + off, cap - off,
        "</select>"
        "<label>或手動輸入 Wi-Fi 名稱</label>"
        "<input name='ssid' type='text' maxlength='32' autocapitalize='none' autocorrect='off' placeholder='上面有選可留空' value='%s'>"
        "<label>2. Wi-Fi 密碼（Write-Only）</label>"
        "<input name='pass' type='password' maxlength='64' autocomplete='off' autocapitalize='none' autocorrect='off' placeholder='%s'>"
        "<label>3. 所在地城市（氣象與 AI 簡報用）</label>"
        "<select name='city'>"
        "<option value='TAIPEI'%s>台北 TAIPEI</option>"
        "<option value='TAICHUNG'%s>台中 TAICHUNG</option>"
        "<option value='TAINAN'%s>台南 TAINAN</option>"
        "<option value='KAOHSIUNG'%s>高雄 KAOHSIUNG</option>"
        "<option value='HUALIEN'%s>花蓮 HUALIEN</option>"
        "</select>"
        "<div class='sec'>"
        "<div class='sec-t'>二、AI 智慧車站電報（選填）</div>"
        "<p>金鑰狀態：%s</p>"
        "<label>AI 服務商（二選一）</label>"
        "<select name='ai_prov'>"
        "<option value='GEMINI'%s>Google Gemini（免信用卡免費申請推薦）</option>"
        "<option value='MUSE'%s>Meta Muse（muse-ember-1.1）</option>"
        "</select>"
        "<label>API Key（Write-Only 永不回顯）</label>"
        "<input name='muse_key' type='password' maxlength='240' autocomplete='off' autocapitalize='none' autocorrect='off' spellcheck='false' placeholder='%s'>"
        "<label class='chk'><input type='checkbox' name='clear_key' value='1'> 清除已儲存的 AI API Key</label>"
        "<div class='warn'>"
        "<b>安全與帳單保護提醒：</b><br>"
        "1. <b>Google Gemini</b>：到 <b>aistudio.google.com</b> 可免費申請 API Key（免綁信用卡）。<br>"
        "2. <b>Meta Muse</b>：到 <b>dev.meta.ai</b> 建立專案金鑰、設每月上限並關閉 Contributor 訓練共享。<br>"
        "3. 本機內建每日呼叫硬上限（20 次），儲存後此頁永不顯示金鑰明碼。"
        "</div>"
        "</div>"
        "<button type='submit'>儲存設定並關閉熱點</button>"
        "</form></div></body></html>",
        safe_saved,
        pass_ph,
        strcmp(s_saved_city, "TAIPEI") == 0 ? " selected" : "",
        strcmp(s_saved_city, "TAICHUNG") == 0 ? " selected" : "",
        strcmp(s_saved_city, "TAINAN") == 0 ? " selected" : "",
        strcmp(s_saved_city, "KAOHSIUNG") == 0 ? " selected" : "",
        strcmp(s_saved_city, "HUALIEN") == 0 ? " selected" : "",
        has_key ? "<span class='ok'>● 已設定（安全隱藏）</span>" : "<span class='muted'>○ 尚未設定</span>",
        strcmp(s_saved_ai_prov, "MUSE") != 0 ? " selected" : "",
        strcmp(s_saved_ai_prov, "MUSE") == 0 ? " selected" : "",
        key_ph);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, html, off);
    free(html);
    return res;
}

static esp_err_t portal_save_handler(httpd_req_t *req)
{
    const size_t bcap = 1024;
    char *body = alloc_psram_or_heap(bcap);
    if (!body) return ESP_ERR_NO_MEM;

    int total = req->content_len;
    if (total <= 0 || total >= (int)bcap) total = (int)bcap - 1;
    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, body + received, total - received);
        if (r <= 0) break;
        received += r;
    }
    body[received] = '\0';

    char ssid_pick[33] = "";
    char ssid[33] = "";
    char pass[65] = "";
    char city[24] = "TAIPEI";
    char ai_prov[16] = "GEMINI";
    char muse_key[MUSE_KEY_MAX_LEN] = "";
    char clear_key_str[8] = "";

    extract_form_field(body, "ssid_pick", ssid_pick, sizeof(ssid_pick));
    extract_form_field(body, "ssid", ssid, sizeof(ssid));
    extract_form_field(body, "pass", pass, sizeof(pass));
    extract_form_field(body, "city", city, sizeof(city));
    extract_form_field(body, "ai_prov", ai_prov, sizeof(ai_prov));
    extract_form_field(body, "muse_key", muse_key, sizeof(muse_key));
    extract_form_field(body, "clear_key", clear_key_str, sizeof(clear_key_str));

    memset(body, 0, bcap); /* Scrub sensitive POST body before freeing */
    free(body);

    trim_whitespace(ssid_pick);
    trim_whitespace(ssid);
    trim_whitespace(muse_key);

    /* Prefer dropdown if picked, else manual field, else existing saved SSID */
    if (ssid_pick[0] != '\0' && strcmp(ssid, s_saved_ssid) == 0) {
        strncpy(ssid, ssid_pick, sizeof(ssid) - 1);
        ssid[sizeof(ssid) - 1] = '\0';
    } else if (ssid[0] == '\0' && ssid_pick[0] != '\0') {
        strncpy(ssid, ssid_pick, sizeof(ssid) - 1);
        ssid[sizeof(ssid) - 1] = '\0';
    } else if (ssid[0] == '\0' && s_saved_ssid[0] != '\0') {
        strncpy(ssid, s_saved_ssid, sizeof(ssid) - 1);
        ssid[sizeof(ssid) - 1] = '\0';
    }

    if (ssid[0] == '\0') {
        memset(muse_key, 0, sizeof(muse_key));
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_sendstr(req, "<html><body style='background:#0c0d11;color:#fff;padding:20px'>請選擇或輸入 Wi-Fi 名稱！<a href='/' style='color:#e8b652'>返回</a></body></html>");
        return ESP_OK;
    }

    /* Write-Only Wi-Fi pass: preserve saved password if SSID unchanged & pass left blank */
    if (pass[0] == '\0' && strcmp(ssid, s_saved_ssid) == 0 && s_saved_pass[0] != '\0') {
        strncpy(pass, s_saved_pass, sizeof(pass) - 1);
        pass[sizeof(pass) - 1] = '\0';
    }

    bool clear_key = (clear_key_str[0] == '1');
    save_wifi_nvs(ssid, pass, city, ai_prov, muse_key, clear_key);

    /* Never log API key or Wi-Fi password! */
    ESP_LOGI(TAG, "Portal saved SSID='%s' city='%s' provider='%s' ai_key=%s",
             ssid, city, ai_prov, clear_key ? "CLEARED" : (muse_key[0] ? "UPDATED" : "UNCHANGED"));

    memset(pass, 0, sizeof(pass));
    memset(muse_key, 0, sizeof(muse_key));

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req,
        "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
        "<body style='background:#0c0d11;color:#f4f1e8;font-family:sans-serif;padding:24px;text-align:center'>"
        "<h2 style='color:#48d084'>安全設定已儲存！</h2>"
        "<p>開發板正在關閉配網熱點並連回你的家中 Wi-Fi，幾秒後就會完成台灣時間對時並啟用即時看板與 AI 電報。</p>"
        "</body></html>");

    xTaskCreatePinnedToCore(delayed_switch_to_sta_task, "wifi_sw", 3072, NULL, 2, NULL, 0);
    return ESP_OK;
}

static esp_err_t portal_redirect_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, "Redirecting to Solari Setup...", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void stop_portal_servers(void)
{
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    s_dns_running = false;
    for (int i = 0; i < 20 && s_dns_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.ap_pass[0] = '\0';
    s_status.portal_rem_sec = 0;
    xSemaphoreGive(s_lock);
}

/* ───────── Wi-Fi Event Loop (Core 0) ───────── */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool in_portal = (s_status.state == WIFI_ST_PORTAL_SCANNING || s_status.state == WIFI_ST_PORTAL_ACTIVE);
        xSemaphoreGive(s_lock);
        if (!in_portal && s_saved_ssid[0] != '\0') {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool in_portal = (s_status.state == WIFI_ST_PORTAL_SCANNING || s_status.state == WIFI_ST_PORTAL_ACTIVE);
        if (!in_portal) {
            s_status.ip_str[0] = '\0';
            if (s_retry_count < 5 && s_saved_ssid[0] != '\0') {
                s_retry_count++;
                s_status.state = WIFI_ST_CONNECTING;
                xSemaphoreGive(s_lock);
                esp_wifi_connect();
                return;
            }
            s_status.state = WIFI_ST_OFFLINE;
        }
        xSemaphoreGive(s_lock);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_retry_count = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(s_status.ip_str, sizeof(s_status.ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        s_status.state = s_status.ntp_synced ? WIFI_ST_NTP_SYNCED : WIFI_ST_CONNECTED;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "Wi-Fi connected! IP=%s", s_status.ip_str);
        start_sntp_once();
    }
}

static void start_sta_connect(void)
{
    stop_portal_servers();
    if (s_saved_ssid[0] == '\0') {
        esp_wifi_stop();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = WIFI_ST_OFFLINE;
        s_status.ip_str[0] = '\0';
        xSemaphoreGive(s_lock);
        return;
    }

    s_retry_count = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = WIFI_ST_CONNECTING;
    s_status.ip_str[0] = '\0';
    xSemaphoreGive(s_lock);

    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_config_t cfg = { 0 };
    strncpy((char *)cfg.sta.ssid, s_saved_ssid, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, s_saved_pass, sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = (s_saved_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_start();
}

static void generate_wpa2_pin(char out[12])
{
    uint32_t p1 = esp_random() % 10000U;
    uint32_t p2 = esp_random() % 10000U;
    snprintf(out, 12, "%04lu%04lu", (unsigned long)p1, (unsigned long)p2);
}

static void portal_launch_task(void *arg)
{
    (void)arg;
    stop_portal_servers();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = WIFI_ST_PORTAL_SCANNING;
    s_status.ip_str[0] = '\0';
    xSemaphoreGive(s_lock);

    /* Quick scan of nearby Wi-Fi networks before opening SoftAP */
    s_scanned_count = 0;
    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
    wifi_scan_config_t sc = { .show_hidden = false };
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        uint16_t ap_num = MAX_SCANNED_APS;
        wifi_ap_record_t recs[MAX_SCANNED_APS];
        if (esp_wifi_scan_get_ap_records(&ap_num, recs) == ESP_OK) {
            for (int i = 0; i < ap_num && s_scanned_count < MAX_SCANNED_APS; i++) {
                if (recs[i].ssid[0] == '\0') continue;
                bool dup = false;
                for (int j = 0; j < s_scanned_count; j++) {
                    if (strcmp(s_scanned_ssids[j], (const char *)recs[i].ssid) == 0) { dup = true; break; }
                }
                if (!dup) {
                    strncpy(s_scanned_ssids[s_scanned_count], (const char *)recs[i].ssid, 32);
                    s_scanned_ssids[s_scanned_count][32] = '\0';
                    s_scanned_count++;
                }
            }
        }
    }

    /* Secure WPA2 SoftAP "SOLARI-SETUP" with random 8-digit PIN, max 1 client, 5-min auto-close */
    char pin[12] = "";
    generate_wpa2_pin(pin);

    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_AP);
    wifi_config_t ap_cfg = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = sizeof(AP_SSID) - 1,
            .channel = 6,
            .max_connection = 1,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    strncpy((char *)ap_cfg.ap.password, pin, sizeof(ap_cfg.ap.password) - 1);
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    esp_wifi_start();

    s_portal_deadline_us = esp_timer_get_time() + PORTAL_TIMEOUT_US;

    /* Start DNS hijack + HTTP Captive Portal on Core 0 */
    s_dns_running = true;
    xTaskCreatePinnedToCore(dns_hijack_task, "dns_portal", 3072, NULL, 2, &s_dns_task, 0);

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.core_id = 0;
    hcfg.lru_purge_enable = true;
    hcfg.max_uri_handlers = 6;
    if (httpd_start(&s_httpd, &hcfg) == ESP_OK) {
        static const httpd_uri_t uri_root = { .uri = "/", .method = HTTP_GET, .handler = portal_root_handler };
        static const httpd_uri_t uri_save = { .uri = "/save", .method = HTTP_POST, .handler = portal_save_handler };
        httpd_register_uri_handler(s_httpd, &uri_root);
        httpd_register_uri_handler(s_httpd, &uri_save);
        httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, portal_redirect_handler);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = WIFI_ST_PORTAL_ACTIVE;
    strncpy(s_status.ip_str, AP_IP_STR, sizeof(s_status.ip_str) - 1);
    strncpy(s_status.ap_pass, pin, sizeof(s_status.ap_pass) - 1);
    s_status.portal_rem_sec = 300;
    xSemaphoreGive(s_lock);

    /* Never log the PIN either — user reads it directly off the physical 2.8" screen */
    ESP_LOGI(TAG, "Secure WPA2 Captive Portal active: SSID=%s IP=%s (max 1 client, 5m timeout, scanned %d APs)",
             AP_SSID, AP_IP_STR, s_scanned_count);

    vTaskDelete(NULL);
}

/* ───────── Public API ───────── */
void wifi_portal_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif  = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    load_wifi_nvs();
    if (s_saved_ssid[0] != '\0') {
        ESP_LOGI(TAG, "Found saved Wi-Fi '%s' (muse_key=%s), auto-connecting...",
                 s_saved_ssid, s_saved_muse_key[0] ? "SET" : "NOT_SET");
        start_sta_connect();
    } else {
        ESP_LOGI(TAG, "No saved Wi-Fi yet (use LIVE -> WIFI SETUP on screen)");
    }
}

void wifi_portal_start_setup(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = (s_status.state == WIFI_ST_PORTAL_SCANNING || s_status.state == WIFI_ST_PORTAL_ACTIVE);
    xSemaphoreGive(s_lock);
    if (busy) return;
    xTaskCreatePinnedToCore(portal_launch_task, "portal_go", 4096, NULL, 2, NULL, 0);
}

void wifi_portal_stop_setup(void)
{
    stop_portal_servers();
    if (s_saved_ssid[0] != '\0') {
        start_sta_connect();
    } else {
        esp_wifi_stop();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = WIFI_ST_OFFLINE;
        s_status.ip_str[0] = '\0';
        xSemaphoreGive(s_lock);
    }
}

void wifi_portal_reconnect(void)
{
    start_sta_connect();
}

void wifi_portal_clear_credentials(void)
{
    stop_portal_servers();
    esp_wifi_stop();
    nvs_handle_t h;
    if (nvs_open("solari_wifi", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    memset(s_saved_ssid, 0, sizeof(s_saved_ssid));
    memset(s_saved_pass, 0, sizeof(s_saved_pass));
    memset(s_saved_muse_key, 0, sizeof(s_saved_muse_key));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.has_credentials = false;
    s_status.has_muse_key = false;
    s_status.ntp_synced = false;
    s_status.ssid[0] = '\0';
    s_status.ip_str[0] = '\0';
    s_status.state = WIFI_ST_OFFLINE;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "All Wi-Fi & MuseAI credentials cleared");
}

void wifi_portal_get_status(wifi_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

bool wifi_portal_get_muse_key(char *out, size_t max_len)
{
    if (!out || max_len < 2 || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = (s_saved_muse_key[0] != '\0');
    if (ok) {
        strncpy(out, s_saved_muse_key, max_len - 1);
        out[max_len - 1] = '\0';
    } else {
        out[0] = '\0';
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool wifi_portal_consume_time_sync(struct tm *local_tm_out)
{
    if (!s_time_sync_pending) return false;
    s_time_sync_pending = false;
    time_t now = 0;
    time(&now);
    localtime_r(&now, local_tm_out);
    return (local_tm_out->tm_year + 1900) >= 2024;
}
