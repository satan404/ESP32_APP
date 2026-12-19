#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define MUSE_DAILY_QUOTA_MAX  20

typedef enum {
    MUSE_ST_IDLE = 0,
    MUSE_ST_SENDING,        /* Uploading recorded WAV audio */
    MUSE_ST_THINKING,       /* Waiting for AI reply */
    MUSE_ST_OK,
    MUSE_ST_TOO_SHORT,      /* Local <0.5s guard (no upload, no quota used) */
    MUSE_ST_NO_KEY,
    MUSE_ST_NEED_WIFI_NTP,
    MUSE_ST_KEY_ERROR,      /* 401/402/403 circuit breaker */
    MUSE_ST_WAIT_5M,        /* 429 rate-limit backoff */
    MUSE_ST_DAILY_CAP,      /* Daily NVS hard quota reached */
    MUSE_ST_NET_ERROR,      /* Timeout / TLS / parse failure */
} muse_state_t;

typedef struct {
    uint32_t trips_total;
    uint32_t focus_mins_total;
    uint32_t habit_today;
    uint32_t habit_goal;
    char station_from[16];
    char station_to[16];
    char date_str[16];      /* YYYY-MM-DD (Taiwan CST-8) */
    int hour;
    int minute;
} muse_station_ctx_t;

typedef struct {
    muse_state_t state;
    bool has_reply;
    bool unread;
    bool last_was_voice;    /* True if last reply came from Push-to-Talk voice Q&A */
    char reply_utf8[320];   /* Sanitized Traditional Chinese telegram */
    char footer_info[40];   /* e.g. "08:30 TAIPEI" or "16:55 VOICE" */
    int quota_used;
    int quota_max;
    int backoff_rem_sec;
    int last_http_status;
    char last_err_hint[24];
    uint32_t seq;
} muse_status_t;

/* Start Core 0 AI briefing + voice Q&A worker task */
void muse_ai_init(void);

/* Request a text AI briefing */
bool muse_ai_request_brief(const muse_station_ctx_t *ctx, bool manual);

/* Request a Push-to-Talk Voice Q&A (takes ownership of PSRAM wav_buf and scrubs+frees it!) */
bool muse_ai_request_voice(const muse_station_ctx_t *ctx, uint8_t *wav_buf, size_t wav_len);

/* Set local too-short notice (no network call, no quota used) */
void muse_ai_notify_too_short(void);

/* Mark current dispatch as read (clears unread badge) */
void muse_ai_mark_read(void);

/* Notify module that user updated or cleared API key (resets circuit breaker) */
void muse_ai_on_credentials_changed(void);

/* Returns true while an AI HTTPS request is in flight */
bool muse_ai_is_busy(void);

/* Thread-safe status snapshot for UI */
void muse_ai_get_status(muse_status_t *out);
