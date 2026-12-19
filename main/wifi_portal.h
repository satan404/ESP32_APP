#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

typedef enum {
    WIFI_ST_OFFLINE = 0,     /* No credentials saved or idle offline */
    WIFI_ST_CONNECTING,      /* Connecting to saved home Wi-Fi (STA) */
    WIFI_ST_CONNECTED,       /* Connected to home Wi-Fi, waiting for NTP */
    WIFI_ST_NTP_SYNCED,      /* Connected AND Taiwan time synced! */
    WIFI_ST_PORTAL_SCANNING, /* Scanning nearby SSIDs before opening AP */
    WIFI_ST_PORTAL_ACTIVE,   /* Secure WPA2 Captive Portal AP "SOLARI-SETUP" running */
} wifi_portal_state_t;

typedef struct {
    wifi_portal_state_t state;
    char ssid[33];
    char ip_str[20];
    char city[24];
    char ai_provider[16];    /* "GEMINI" (default) or "MUSE" */
    char ap_pass[12];        /* Random 8-digit WPA2 PIN shown on screen while portal active */
    int portal_rem_sec;      /* 5-minute auto-close countdown (seconds) */
    bool has_credentials;
    bool has_muse_key;       /* True if Meta Muse API Key is stored (never exposes value) */
    bool ntp_synced;
} wifi_status_t;

/* Initialize Wi-Fi stack (runs on Core 0); auto-connects if NVS credentials exist */
void wifi_portal_init(void);

/* Start secure WPA2 Captive Portal AP ("SOLARI-SETUP", random 8-digit PIN, 5-min timeout) */
void wifi_portal_start_setup(void);

/* Cancel Captive Portal AP and return to STA (if saved) or offline */
void wifi_portal_stop_setup(void);

/* Trigger manual reconnect attempt using saved credentials */
void wifi_portal_reconnect(void);

/* Clear saved Wi-Fi AND Meta Muse API credentials from NVS */
void wifi_portal_clear_credentials(void);

/* Thread-safe status snapshot for UI (never contains API key) */
void wifi_portal_get_status(wifi_status_t *out);

/* Thread-safe retrieval of stored Meta Muse API Key for HTTPS Authorization header ONLY */
bool wifi_portal_get_muse_key(char *out, size_t max_len);

/* Returns true once whenever fresh SNTP time sync occurred (and writes local CST-8 time) */
bool wifi_portal_consume_time_sync(struct tm *local_tm_out);
