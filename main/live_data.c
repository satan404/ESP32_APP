#include "live_data.h"
#include "wifi_portal.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "live_data";

#define WEATHER_INTERVAL_US   (15LL * 60LL * 1000000LL) /* 15 min */
#define MARKET_INTERVAL_US    (3LL  * 60LL * 1000000LL) /* 3 min */
#define WEATHER_STALE_US      (45LL * 60LL * 1000000LL) /* 45 min */
#define MARKET_STALE_US       (15LL * 60LL * 1000000LL) /* 15 min */
#define HTTP_TIMEOUT_MS       6000
#define HTTP_BUF_MAX          8192

static SemaphoreHandle_t s_lock = NULL;
static volatile bool s_paused = false;
static volatile bool s_sync_req = false;
static int64_t s_last_manual_sync_us = 0;

static live_data_t s_data = {
    .weather_valid = false,
    .weather_stale = false,
    .temp_c = 0,
    .rain_prob = 0,
    .humidity = 0,
    .cond_code = "--",
    .city = "TAIPEI",
    .fx_valid = false,
    .fx_stale = false,
    .usd_twd = 0.0f,
    .jpy100_twd = 0.0f,
    .btc_valid = false,
    .btc_stale = false,
    .btc_usd = 0.0f,
    .fetching = false,
    .update_seq = 0,
};

/* ───────── Taiwan City Coordinates ───────── */
typedef struct {
    const char *name;
    const char *lat;
    const char *lon;
} city_coord_t;

static const city_coord_t CITY_TABLE[] = {
    { "TAIPEI",    "25.033", "121.565" },
    { "TAICHUNG",  "24.147", "120.673" },
    { "TAINAN",    "22.999", "120.227" },
    { "KAOHSIUNG", "22.627", "120.301" },
    { "HUALIEN",   "23.987", "121.601" },
};

static const city_coord_t *lookup_city(const char *city)
{
    if (city && city[0]) {
        for (size_t i = 0; i < sizeof(CITY_TABLE) / sizeof(CITY_TABLE[0]); i++) {
            if (strcmp(city, CITY_TABLE[i].name) == 0) {
                return &CITY_TABLE[i];
            }
        }
    }
    return &CITY_TABLE[0]; /* Default: TAIPEI */
}

static const char *wmo_to_solari(int code)
{
    if (code == 0) return "SUN";
    if (code == 1 || code == 2) return "FAIR";
    if (code == 3) return "CLD";
    if (code == 45 || code == 48) return "FOG";
    if (code >= 51 && code <= 57) return "DRIZ";
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return "RAIN";
    if ((code >= 71 && code <= 77) || (code >= 85 && code <= 86)) return "SNOW";
    if (code >= 95 && code <= 99) return "STRM";
    return "CLD";
}

/* ───────── Lightweight PSRAM-Backed HTTPS GET ───────── */
typedef struct {
    char *buf;
    int len;
    int cap;
} http_rx_t;

static esp_err_t http_evt_cb(esp_http_client_event_t *evt)
{
    http_rx_t *rx = (http_rx_t *)evt->user_data;
    if (!rx || !rx->buf) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        int space = (rx->cap - 1) - rx->len;
        if (space > 0) {
            int to_copy = (evt->data_len < space) ? evt->data_len : space;
            memcpy(rx->buf + rx->len, evt->data, to_copy);
            rx->len += to_copy;
            rx->buf[rx->len] = '\0';
        }
    }
    return ESP_OK;
}

static char *https_get_psram(const char *url)
{
    char *buf = heap_caps_malloc(HTTP_BUF_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(HTTP_BUF_MAX);
    if (!buf) return NULL;
    buf[0] = '\0';

    http_rx_t rx = { .buf = buf, .len = 0, .cap = HTTP_BUF_MAX };
    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = http_evt_cb,
        .user_data = &rx,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .user_agent = "SolariStation/1.0",
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(buf);
        return NULL;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status < 200 || status >= 300 || rx.len <= 0) {
        ESP_LOGW(TAG, "HTTPS GET failed (%s): err=%s status=%d len=%d",
                 url, esp_err_to_name(err), status, rx.len);
        free(buf);
        return NULL;
    }
    return buf;
}

/* ───────── 1. Open-Meteo Taiwan Weather Fetcher ───────── */
static bool fetch_weather(const char *city)
{
    const city_coord_t *cc = lookup_city(city);
    char url[256];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%s&longitude=%s"
             "&current=temperature_2m,relative_humidity_2m,weather_code"
             "&hourly=precipitation_probability&forecast_hours=3&timezone=Asia%%2FTaipei",
             cc->lat, cc->lon);

    char *json_str = https_get_psram(url);
    if (!json_str) return false;

    cJSON *root = cJSON_Parse(json_str);
    free(json_str);
    if (!root) return false;

    bool ok = false;
    cJSON *cur = cJSON_GetObjectItem(root, "current");
    if (cur) {
        cJSON *j_temp = cJSON_GetObjectItem(cur, "temperature_2m");
        cJSON *j_hum  = cJSON_GetObjectItem(cur, "relative_humidity_2m");
        cJSON *j_code = cJSON_GetObjectItem(cur, "weather_code");
        if (cJSON_IsNumber(j_temp) && cJSON_IsNumber(j_code)) {
            int temp = (int)lround(j_temp->valuedouble);
            int hum  = cJSON_IsNumber(j_hum) ? (int)lround(j_hum->valuedouble) : 0;
            int wmo  = j_code->valueint;
            int max_rain = 0;

            cJSON *hourly = cJSON_GetObjectItem(root, "hourly");
            if (hourly) {
                cJSON *arr = cJSON_GetObjectItem(hourly, "precipitation_probability");
                if (cJSON_IsArray(arr)) {
                    int n = cJSON_GetArraySize(arr);
                    if (n > 3) n = 3;
                    for (int i = 0; i < n; i++) {
                        cJSON *it = cJSON_GetArrayItem(arr, i);
                        if (cJSON_IsNumber(it) && it->valueint > max_rain) {
                            max_rain = it->valueint;
                        }
                    }
                }
            }
            if (max_rain > 99) max_rain = 99;
            if (max_rain < 0) max_rain = 0;
            if (hum > 99) hum = 99;
            if (hum < 0) hum = 0;

            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_data.weather_valid = true;
            s_data.weather_stale = false;
            s_data.temp_c = temp;
            s_data.rain_prob = max_rain;
            s_data.humidity = hum;
            strncpy(s_data.cond_code, wmo_to_solari(wmo), sizeof(s_data.cond_code) - 1);
            s_data.cond_code[sizeof(s_data.cond_code) - 1] = '\0';
            strncpy(s_data.city, cc->name, sizeof(s_data.city) - 1);
            s_data.city[sizeof(s_data.city) - 1] = '\0';
            s_data.weather_ts_us = esp_timer_get_time();
            s_data.update_seq++;
            xSemaphoreGive(s_lock);

            ESP_LOGI(TAG, "Weather [%s]: %dC, rain=%d%%, hum=%d%%, cond=%s (WMO=%d)",
                     cc->name, temp, max_rain, hum, wmo_to_solari(wmo), wmo);
            ok = true;
        }
    }

    cJSON_Delete(root);
    return ok;
}

/* ───────── 2. Live FX Fetcher (USD/TWD & 100 JPY/TWD) ───────── */
static bool parse_fx_json(const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) return false;

    bool ok = false;
    cJSON *rates = cJSON_GetObjectItem(root, "rates");
    if (rates) {
        cJSON *j_twd = cJSON_GetObjectItem(rates, "TWD");
        cJSON *j_jpy = cJSON_GetObjectItem(rates, "JPY");
        if (cJSON_IsNumber(j_twd) && cJSON_IsNumber(j_jpy) &&
            j_twd->valuedouble > 1.0 && j_jpy->valuedouble > 1.0) {
            float usd_twd = (float)j_twd->valuedouble;
            float jpy100_twd = (float)((j_twd->valuedouble / j_jpy->valuedouble) * 100.0);

            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_data.fx_valid = true;
            s_data.fx_stale = false;
            s_data.usd_twd = usd_twd;
            s_data.jpy100_twd = jpy100_twd;
            s_data.fx_ts_us = esp_timer_get_time();
            s_data.update_seq++;
            xSemaphoreGive(s_lock);

            ESP_LOGI(TAG, "FX: USD/TWD=%.2f, 100JPY/TWD=%.2f", usd_twd, jpy100_twd);
            ok = true;
        }
    }

    cJSON_Delete(root);
    return ok;
}

static bool fetch_fx(void)
{
    static const char *const FX_URLS[2] = {
        "https://open.er-api.com/v6/latest/USD",
        "https://api.exchangerate-api.com/v4/latest/USD",
    };
    for (int i = 0; i < 2; i++) {
        char *json_str = https_get_psram(FX_URLS[i]);
        if (!json_str) continue;
        bool ok = parse_fx_json(json_str);
        free(json_str);
        if (ok) return true;
    }
    return false;
}

/* ───────── 3. Live BTC/USD Spot Fetcher (Coinbase + Binance Fallback) ───────── */
static bool fetch_btc(void)
{
    /* Primary: Coinbase spot */
    char *json_str = https_get_psram("https://api.coinbase.com/v2/prices/BTC-USD/spot");
    if (json_str) {
        cJSON *root = cJSON_Parse(json_str);
        free(json_str);
        if (root) {
            cJSON *data = cJSON_GetObjectItem(root, "data");
            cJSON *amt = data ? cJSON_GetObjectItem(data, "amount") : NULL;
            if (cJSON_IsString(amt) && amt->valuestring) {
                float price = strtof(amt->valuestring, NULL);
                if (price > 1000.0f) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_data.btc_valid = true;
                    s_data.btc_stale = false;
                    s_data.btc_usd = price;
                    s_data.btc_ts_us = esp_timer_get_time();
                    s_data.update_seq++;
                    xSemaphoreGive(s_lock);
                    ESP_LOGI(TAG, "BTC/USD (Coinbase): %.1f", price);
                    cJSON_Delete(root);
                    return true;
                }
            }
            cJSON_Delete(root);
        }
    }

    /* Fallback: Binance public ticker */
    json_str = https_get_psram("https://api.binance.com/api/v3/ticker/price?symbol=BTCUSDT");
    if (json_str) {
        cJSON *root = cJSON_Parse(json_str);
        free(json_str);
        if (root) {
            cJSON *pr = cJSON_GetObjectItem(root, "price");
            if (cJSON_IsString(pr) && pr->valuestring) {
                float price = strtof(pr->valuestring, NULL);
                if (price > 1000.0f) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_data.btc_valid = true;
                    s_data.btc_stale = false;
                    s_data.btc_usd = price;
                    s_data.btc_ts_us = esp_timer_get_time();
                    s_data.update_seq++;
                    xSemaphoreGive(s_lock);
                    ESP_LOGI(TAG, "BTC/USD (Binance): %.1f", price);
                    cJSON_Delete(root);
                    return true;
                }
            }
            cJSON_Delete(root);
        }
    }
    return false;
}

/* ───────── Core 0 Background Fetcher Loop ───────── */
static void net_fetch_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Live data fetcher running on Core %d", xPortGetCoreID());

    int64_t next_weather_us = 0;
    int64_t next_market_us  = 0;
    int weather_fail_cnt = 0;
    int market_fail_cnt  = 0;
    char last_city[24]   = "";

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(500));

        wifi_status_t ws;
        wifi_portal_get_status(&ws);
        int64_t now_us = esp_timer_get_time();

        bool online = (ws.state == WIFI_ST_CONNECTED || ws.state == WIFI_ST_NTP_SYNCED);

        /* Update stale flags cleanly */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_data.weather_valid) {
            s_data.weather_stale = (!online) || ((now_us - s_data.weather_ts_us) > WEATHER_STALE_US);
        }
        if (s_data.fx_valid) {
            s_data.fx_stale = (!online) || ((now_us - s_data.fx_ts_us) > MARKET_STALE_US);
        }
        if (s_data.btc_valid) {
            s_data.btc_stale = (!online) || ((now_us - s_data.btc_ts_us) > MARKET_STALE_US);
        }
        xSemaphoreGive(s_lock);

        if (!online || s_paused) {
            continue;
        }

        /* Detect city change from Captive Portal */
        bool city_changed = (strcmp(ws.city, last_city) != 0);
        if (city_changed) {
            strncpy(last_city, ws.city, sizeof(last_city) - 1);
            last_city[sizeof(last_city) - 1] = '\0';
            next_weather_us = 0;
        }

        bool manual = s_sync_req;
        if (manual) {
            s_sync_req = false;
            next_weather_us = 0;
            next_market_us = 0;
        }

        bool need_weather = (now_us >= next_weather_us);
        bool need_market  = (now_us >= next_market_us);
        if (!need_weather && !need_market) continue;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_data.fetching = true;
        xSemaphoreGive(s_lock);

        if (need_weather && !s_paused) {
            if (fetch_weather(ws.city)) {
                weather_fail_cnt = 0;
                next_weather_us = esp_timer_get_time() + WEATHER_INTERVAL_US;
            } else {
                weather_fail_cnt++;
                int64_t backoff_s = (weather_fail_cnt == 1) ? 60 : ((weather_fail_cnt == 2) ? 300 : 900);
                next_weather_us = esp_timer_get_time() + backoff_s * 1000000LL;
            }
        }

        if (need_market && !s_paused) {
            bool fx_ok  = fetch_fx();
            bool btc_ok = !s_paused ? fetch_btc() : false;
            if (fx_ok || btc_ok) {
                market_fail_cnt = 0;
                next_market_us = esp_timer_get_time() + MARKET_INTERVAL_US;
            } else {
                market_fail_cnt++;
                int64_t backoff_s = (market_fail_cnt == 1) ? 60 : ((market_fail_cnt == 2) ? 300 : 900);
                next_market_us = esp_timer_get_time() + backoff_s * 1000000LL;
            }
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_data.fetching = false;
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "Post-fetch memory: int_dma=%uKB, psram=%uKB",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    }
}

void live_data_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(net_fetch_task, "net_fetch", 8192, NULL, 2, NULL, 0);
}

void live_data_set_paused(bool paused)
{
    s_paused = paused;
}

void live_data_request_sync(void)
{
    int64_t now_us = esp_timer_get_time();
    if (now_us - s_last_manual_sync_us >= 8000000LL) {
        s_last_manual_sync_us = now_us;
        s_sync_req = true;
    }
}

void live_data_get(live_data_t *out)
{
    if (!out || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_data;
    xSemaphoreGive(s_lock);
}
