#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    /* Live Weather (Open-Meteo, zero API key) */
    bool weather_valid;
    bool weather_stale;
    int temp_c;            /* Rounded temperature in Celsius */
    int rain_prob;         /* Max precipitation probability in next 3h (0..99 %) */
    int humidity;          /* Relative humidity (0..99 %) */
    char cond_code[8];     /* Short Solari flap text: SUN/FAIR/CLD/FOG/DRIZ/RAIN/STRM */
    char city[24];         /* Matched Taiwan city from NVS */
    int64_t weather_ts_us;

    /* Live FX (open.er-api.com, zero API key) */
    bool fx_valid;
    bool fx_stale;
    float usd_twd;         /* e.g. 32.45 */
    float jpy100_twd;      /* 100 JPY in TWD, e.g. 21.18 */
    int64_t fx_ts_us;

    /* Live Crypto (Coinbase / Binance public spot, zero API key) */
    bool btc_valid;
    bool btc_stale;
    float btc_usd;         /* e.g. 94520.0 */
    int64_t btc_ts_us;

    bool fetching;         /* True while an HTTPS fetch is active on Core 0 */
    uint32_t update_seq;   /* Increments whenever fresh data arrives */
} live_data_t;

/* Start Core 0 background live fetcher task */
void live_data_init(void);

/* Pause fetches while real-time MS mode or Captive Portal is active */
void live_data_set_paused(bool paused);

/* Trigger an immediate manual sync (debounced to 8s) */
void live_data_request_sync(void);

/* Thread-safe snapshot of latest live data */
void live_data_get(live_data_t *out);
