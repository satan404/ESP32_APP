#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "wifi_portal.h"
#include "live_data.h"
#include "cjk_font.h"
#include "muse_ai.h"

static const char *TAG = "solari_station";

/* ───────── ES3C28P Verified Pinout ───────── */
#define LCD_HOST          SPI2_HOST
#define PIN_LCD_CS        10
#define PIN_LCD_DC        46
#define PIN_LCD_SCLK      12
#define PIN_LCD_MOSI      11
#define PIN_LCD_MISO      13
#define PIN_LCD_BL        45

#define PIN_I2C_SDA       16
#define PIN_I2C_SCL       15
#define PIN_TOUCH_RST     18
#define PIN_TOUCH_INT     17

#define PIN_I2S_MCLK      4
#define PIN_I2S_BCLK      5
#define PIN_I2S_LRCK      7
#define PIN_I2S_DOUT      8
#define PIN_I2S_DIN       6
#define PIN_AMP           1   /* Active LOW: 0 = speaker ON, 1 = muted */
#define ES8311_I2C_ADDR   0x18

#define PIN_LED           42  /* Rear WS2812B ambient LED */

/* ───────── Screen & Layout Geometry (Landscape 320 x 240) ───────── */
#define SCREEN_W          320
#define SCREEN_H          240

#define TOP_BAR_H         38
#define CARD_W            92
#define CARD_H            116
#define CARD_HALF_H       (CARD_H / 2)
#define CARD_Y            44
#define CARD_1_X          10
#define CARD_2_X          114
#define CARD_3_X          218
#define CARD_RADIUS       9

#define GLYPH_W           12
#define GLYPH_H           24
#define DIGIT_SCALE       3
#define DIGIT_W           (GLYPH_W * DIGIT_SCALE)
#define DIGIT_H           (GLYPH_H * DIGIT_SCALE)

#define BTN_BAR_Y         188
#define BTN_BAR_H         48
#define BTN_Y_LOCAL       5
#define BTN_H             38
#define BTN_W             74
#define BTN_0_X           6
#define BTN_1_X           84
#define BTN_2_X           162
#define BTN_3_X           240

#define AUDIO_SAMPLE_RATE 48000
#define IDLE_DIM_US       (90LL * 1000000LL) /* Auto-dim after 90s idle */
#define BL_BRIGHT         82
#define BL_DIM            8

/* ───────── RGB565 Helpers & Palette ───────── */
static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t bswap16(uint16_t c)
{
    return (uint16_t)((c >> 8) | (c << 8));
}

static inline uint16_t scale_rgb565(uint16_t c, uint8_t factor)
{
    uint32_t r = ((c >> 11) & 0x1F) * factor / 255;
    uint32_t g = ((c >> 5) & 0x3F) * factor / 255;
    uint32_t b = (c & 0x1F) * factor / 255;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

#define COL_BG            rgb565(12, 13, 17)
#define COL_BAR_BG        rgb565(20, 22, 28)
#define COL_BAR_LINE      rgb565(50, 54, 66)
#define COL_CARD_BORDER   rgb565(64, 70, 84)
#define COL_CARD_GAP      rgb565(6, 7, 9)
#define COL_HINGE         rgb565(122, 128, 142)
#define COL_HINGE_DARK    rgb565(42, 46, 54)
#define COL_DIGIT         rgb565(246, 243, 232)
#define COL_DIGIT_MS      rgb565(250, 214, 120)
#define COL_DIGIT_GREEN   rgb565(120, 232, 162)
#define COL_BRASS         rgb565(232, 182, 82)
#define COL_BRASS_DIM     rgb565(108, 84, 40)
#define COL_TOMATO        rgb565(229, 88, 43)
#define COL_TOMATO_DARK   rgb565(92, 34, 18)
#define COL_GREEN         rgb565(72, 208, 132)
#define COL_GREEN_DARK    rgb565(24, 78, 48)
#define COL_BLUE          rgb565(76, 158, 232)
#define COL_TEXT_MUTED    rgb565(156, 162, 176)
#define COL_TEXT_LIGHT    rgb565(236, 234, 226)
#define COL_BTN_BG        rgb565(28, 31, 39)
#define COL_BTN_ACTIVE_BG rgb565(56, 46, 24)
#define COL_FLAP_EDGE     rgb565(168, 175, 192)
#define COL_REC_RED       rgb565(235, 36, 36)  /* Pure warning red for hardware MIC recording */

/* Vintage Edmondson Cardboard Ticket Palette */
#define COL_TKT_PAPER     rgb565(238, 226, 198)
#define COL_TKT_EDGE      rgb565(184, 152, 92)
#define COL_TKT_INK       rgb565(32, 30, 26)
#define COL_TKT_SUB       rgb565(112, 98, 72)
#define COL_TKT_STAMP     rgb565(198, 46, 42)
#define COL_TKT_PERF      rgb565(168, 154, 122)

/* ───────── Taiwan Scenic Express Route (8 Stations) ───────── */
#define ROUTE_LEN 8
static const char *const STATION_CODE[ROUTE_LEN] = {
    "TPE", "ILA", "HUA", "RUI", "CHI", "TTT", "KHH", "TNN"
};
static const char *const STATION_NAME[ROUTE_LEN] = {
    "TAIPEI", "YILAN", "HUALIEN", "RUISUI", "CHISHANG", "TAITUNG", "KAOHSIUNG", "TAINAN"
};

/* ───────── Bold 12x24 Swiss/DIN Split-Flap Numerals ───────── */
static const char *const BIG_DIGITS[10][GLYPH_H] = {
    {
        "   ######   ", "  ########  ", " ########## ", " ####  #### ",
        "###      ###", "###      ###", "###      ###", "###      ###",
        "###      ###", "###      ###", "###      ###", "###      ###",
        "###      ###", "###      ###", "###      ###", "###      ###",
        "###      ###", "###      ###", "###      ###", "###      ###",
        " ####  #### ", " ########## ", "  ########  ", "   ######   ",
    },
    {
        "     ####   ", "    #####   ", "   ######   ", "  #######   ",
        " ########   ", " ###  ###   ", "      ###   ", "      ###   ",
        "      ###   ", "      ###   ", "      ###   ", "      ###   ",
        "      ###   ", "      ###   ", "      ###   ", "      ###   ",
        "      ###   ", "      ###   ", "      ###   ", "      ###   ",
        "      ###   ", "  ######### ", "  ######### ", "  ######### ",
    },
    {
        "   ######   ", "  ########  ", " ########## ", " ###    ### ",
        "###      ###", "###      ###", "         ###", "         ###",
        "        ### ", "       #### ", "      ####  ", "     ####   ",
        "    ####    ", "   ####     ", "  ####      ", " ####       ",
        "####        ", "###         ", "###         ", "###         ",
        "###         ", "############", "############", "############",
    },
    {
        "   ######   ", "  ########  ", " ########## ", " ###    ### ",
        "###      ###", "         ###", "         ###", "         ###",
        "        ### ", "     ###### ", "     #####  ", "     ###### ",
        "        ### ", "         ###", "         ###", "         ###",
        "         ###", "         ###", "###      ###", "###      ###",
        " ###    ### ", " ########## ", "  ########  ", "   ######   ",
    },
    {
        "       ###  ", "      ####  ", "     #####  ", "    ######  ",
        "    ######  ", "   ### ###  ", "  ###  ###  ", "  ###  ###  ",
        " ###   ###  ", "###    ###  ", "###    ###  ", "###    ###  ",
        "###    ###  ", "############", "############", "############",
        "       ###  ", "       ###  ", "       ###  ", "       ###  ",
        "       ###  ", "       ###  ", "       ###  ", "       ###  ",
    },
    {
        "########### ", "########### ", "########### ", "###         ",
        "###         ", "###         ", "###         ", "###         ",
        "###         ", "#########   ", "##########  ", "########### ",
        "        ####", "         ###", "         ###", "         ###",
        "         ###", "         ###", "###      ###", "###      ###",
        " ###    ### ", " ########## ", "  ########  ", "   ######   ",
    },
    {
        "   ######   ", "  ########  ", " ########## ", " ###    ### ",
        "###      ###", "###         ", "###         ", "###         ",
        "###         ", "### #####   ", "##########  ", "########### ",
        "####    ####", "###      ###", "###      ###", "###      ###",
        "###      ###", "###      ###", "###      ###", "###      ###",
        " ###    ### ", " ########## ", "  ########  ", "   ######   ",
    },
    {
        "############", "############", "############", "         ###",
        "         ###", "        ### ", "        ### ", "       ###  ",
        "       ###  ", "      ###   ", "      ###   ", "     ###    ",
        "     ###    ", "     ###    ", "    ###     ", "    ###     ",
        "    ###     ", "   ###      ", "   ###      ", "   ###      ",
        "   ###      ", "   ###      ", "   ###      ", "   ###      ",
    },
    {
        "   ######   ", "  ########  ", " ########## ", " ###    ### ",
        "###      ###", "###      ###", "###      ###", "###      ###",
        " ###    ### ", "  ########  ", "   ######   ", "  ########  ",
        " ###    ### ", "###      ###", "###      ###", "###      ###",
        "###      ###", "###      ###", "###      ###", "###      ###",
        " ###    ### ", " ########## ", "  ########  ", "   ######   ",
    },
    {
        "   ######   ", "  ########  ", " ########## ", " ###    ### ",
        "###      ###", "###      ###", "###      ###", "###      ###",
        "###      ###", "###      ###", "####    ####", " ###########",
        "  ##########", "   ##### ###", "         ###", "         ###",
        "         ###", "         ###", "###      ###", "###      ###",
        " ###    ### ", " ########## ", "  ########  ", "   ######   ",
    },
};

/* ───────── Expanded 5x7 Bitmap Font (adds %, degree *, $, comma, down-caret v) ───────── */
typedef struct {
    char ch;
    uint8_t rows[7];
} small_glyph_t;

static const small_glyph_t SMALL_FONT[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
    {'>', {0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10}},
    {'v', {0x00, 0x00, 0x1F, 0x0E, 0x04, 0x00, 0x00}}, /* Menu dropdown caret */
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
    {'*', {0x06, 0x09, 0x09, 0x06, 0x00, 0x00, 0x00}}, /* Degree symbol */
    {'$', {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04}},
    {',', {0x00, 0x00, 0x00, 0x00, 0x06, 0x04, 0x08}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'/', {0x01, 0x02, 0x04, 0x04, 0x08, 0x10, 0x00}},
    {'!', {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04}},
    {'#', {0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}},
    {'3', {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
};

/* ───────── Hardware Handles & Buffers ───────── */
static i2c_master_bus_handle_t s_i2c_bus = NULL;
static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_touch_handle_t s_touch = NULL;
static rmt_channel_handle_t s_led_ch = NULL;
static rmt_encoder_handle_t s_led_enc = NULL;
static i2s_chan_handle_t s_i2s_tx = NULL;
static i2s_chan_handle_t s_i2s_rx = NULL;
static bool s_audio_ready = false;
static volatile int64_t s_mic_blank_until_us = 0;

/* Phase 4B Safe PSRAM 16kHz Mono PCM Voice Recorder (shares I2S RX cleanly with mic_knock_task) */
#define REC_SAMPLE_RATE   16000
#define REC_MAX_SECONDS   8
#define REC_MAX_SAMPLES   (REC_SAMPLE_RATE * REC_MAX_SECONDS)
#define REC_WAV_CAP       (44 + REC_MAX_SAMPLES * 2)

static volatile bool s_rec_active = false;
static volatile bool s_rec_stop_req = false;
static volatile bool s_rec_cancel_req = false;
static volatile bool s_rec_ready_to_send = false;
static volatile uint32_t s_rec_samples = 0;
static volatile int s_rec_vu_level = 0;
static uint8_t *s_rec_wav_buf = NULL;

static SemaphoreHandle_t s_tx_done = NULL;
static bool s_dma_in_flight = false;

/* Non-DMA buffers live in 8MB OPI PSRAM; DMA buffers live in internal SRAM */
static uint16_t *s_card_old_a = NULL;
static uint16_t *s_card_new_a = NULL;
static uint16_t *s_card_old_b = NULL;
static uint16_t *s_card_new_b = NULL;
static uint16_t *s_card_dma[2] = { NULL, NULL };
static int s_dma_idx = 0;

static uint16_t *s_strip_native = NULL; /* 320 x 48 in PSRAM */
static uint16_t *s_strip_dma = NULL;    /* 320 x 48 in internal DMA SRAM */

typedef enum {
    SND_CLACK = 0,
    SND_TICK,
    SND_DEPART,
    SND_ARRIVE,
    SND_STAMP,
} sound_id_t;

static QueueHandle_t s_audio_q = NULL;
static volatile bool s_sound_muted = false;

typedef enum {
    EVT_TAP = 0,
    EVT_SWIPE_UP,
    EVT_SWIPE_DOWN,
    EVT_SWIPE_LEFT,
    EVT_SWIPE_RIGHT,
    EVT_DOUBLE_KNOCK,
} input_type_t;

typedef struct {
    input_type_t type;
    int16_t x;
    int16_t y;
} input_evt_t;

static QueueHandle_t s_input_q = NULL;

/* ───────── 4 Primary Modes + Sub-Views ───────── */
typedef enum {
    MODE_CLOCK = 0,
    MODE_FOCUS = 1,
    MODE_COUNT = 2,
    MODE_LIVE  = 3,
    MODE_TOTAL = 4
} app_mode_t;

static const char *const MODE_TOP_NAME[MODE_TOTAL] = {
    "CLOCK v", "FOCUS v", "COUNT v", "LIVE v"
};

typedef enum {
    SUBVIEW_MAIN   = 0,
    SUBVIEW_MENU   = 1, /* 2x2 full-screen beginner mode picker */
    SUBVIEW_TICKET = 2, /* Vintage Edmondson ticket under Focus */
    SUBVIEW_AI     = 3, /* Phase 4A Vintage Railway AI Telegram Slip under Live */
} subview_t;

typedef enum {
    PRESET_FOCUS_25M = 0,
    PRESET_BREAK_5M  = 1,
    PRESET_DEMO_1M   = 2,
    PRESET_COUNT
} preset_t;

typedef enum {
    LIVE_BOARD_WEATHER = 0,
    LIVE_BOARD_USD     = 1,
    LIVE_BOARD_JPY     = 2,
    LIVE_BOARD_BTC     = 3,
    LIVE_BOARD_AI      = 4,
    LIVE_BOARD_COUNT   = 5
} live_board_t;

#define LIVE_CYCLE_US     (8LL * 1000000LL)

static const int PRESET_SECONDS[PRESET_COUNT] = { 25 * 60, 5 * 60, 60 };
static const char *const PRESET_BTN_LABEL[PRESET_COUNT] = { "25M", "5M", "1M" };

typedef struct {
    app_mode_t mode;
    subview_t subview;
    bool dimmed;
    int64_t last_activity_us;

    /* Clock state (seconds since midnight, updated by microsecond timer) */
    int clk_sec_of_day;
    int64_t clk_next_sec_us;
    char date_str[40];

    /* Focus Express state */
    preset_t preset;
    bool pomo_running;
    bool pomo_finished;
    bool ms_mode;
    bool ticket_stamped;
    int64_t pomo_total_us;
    int64_t pomo_rem_us;
    int64_t pomo_last_us;
    uint32_t trips_total;
    uint32_t focus_mins_total;
    uint32_t station_idx;

    /* Daily Habit Counter state */
    uint32_t habit_today;
    uint32_t habit_goal;
    uint32_t habit_total;

    /* Phase 3 & 4A Live Board + AI Telegram state */
    live_board_t live_board;
    bool live_auto_cycle;
    bool live_show_wifi;
    int64_t live_next_cycle_us;
    uint32_t last_live_seq;
    bool last_live_fetching;
    uint32_t last_muse_seq;
    int last_portal_sec;
    int64_t reset_confirm_until_us;
    char auto_brief_date[16];

    /* Currently rendered 3 cards & last Wi-Fi state */
    int disp_c1, disp_c2, disp_c3;
    char disp_s1[8], disp_s2[8], disp_s3[8];
    uint16_t disp_col1, disp_col2, disp_col3;
    wifi_portal_state_t last_wifi_state;
} station_state_t;

/* ───────── NVS Persistence ───────── */
static void nvs_load(station_state_t *st)
{
    nvs_handle_t h;
    if (nvs_open("solari_st", NVS_READONLY, &h) != ESP_OK) return;
    nvs_get_u32(h, "trips", &st->trips_total);
    nvs_get_u32(h, "mins", &st->focus_mins_total);
    nvs_get_u32(h, "stn", &st->station_idx);
    nvs_get_u32(h, "htoday", &st->habit_today);
    nvs_get_u32(h, "hgoal", &st->habit_goal);
    nvs_get_u32(h, "htotal", &st->habit_total);
    uint8_t muted = 0;
    if (nvs_get_u8(h, "muted", &muted) == ESP_OK) s_sound_muted = (muted != 0);
    st->station_idx %= ROUTE_LEN;
    if (st->habit_goal == 0 || st->habit_goal > 99) st->habit_goal = 8;
    nvs_close(h);
}

static void nvs_save(const station_state_t *st)
{
    nvs_handle_t h;
    if (nvs_open("solari_st", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, "trips", st->trips_total);
    nvs_set_u32(h, "mins", st->focus_mins_total);
    nvs_set_u32(h, "stn", st->station_idx);
    nvs_set_u32(h, "htoday", st->habit_today);
    nvs_set_u32(h, "hgoal", st->habit_goal);
    nvs_set_u32(h, "htotal", st->habit_total);
    nvs_set_u8(h, "muted", s_sound_muted ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

/* ───────── Shared I2C0 Bus ───────── */
static void init_i2c_shared(void)
{
    i2c_master_bus_config_t icfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&icfg, &s_i2c_bus));
}

/* ───────── ES8311 Full-Duplex Audio + Double-Knock Detector (Core 1) ───────── */
static esp_err_t es8311_write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(dev, buf, 2, 100);
}

static bool init_es8311_audio(void)
{
    gpio_set_level(PIN_AMP, 1);
    gpio_config_t amp_cfg = { .pin_bit_mask = 1ULL << PIN_AMP, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&amp_cfg);
    gpio_set_level(PIN_AMP, 1);

    /* 8 DMA descriptors x 240 frames = 40ms jitter-proof audio buffer (Auditor Fix) */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear = true;
    if (i2s_new_channel(&chan_cfg, &s_i2s_tx, &s_i2s_rx) != ESP_OK) return false;

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = PIN_I2S_MCLK, .bclk = PIN_I2S_BCLK, .ws = PIN_I2S_LRCK,
            .dout = PIN_I2S_DOUT, .din  = PIN_I2S_DIN,
            .invert_flags = { false, false, false },
        },
    };
    if (i2s_channel_init_std_mode(s_i2s_tx, &std_cfg) != ESP_OK ||
        i2s_channel_init_std_mode(s_i2s_rx, &std_cfg) != ESP_OK ||
        i2s_channel_enable(s_i2s_rx) != ESP_OK ||
        i2s_channel_enable(s_i2s_tx) != ESP_OK) {
        return false;
    }

    if (i2c_master_probe(s_i2c_bus, ES8311_I2C_ADDR, 100) != ESP_OK) return false;
    i2c_device_config_t dcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ES8311_I2C_ADDR,
        .scl_speed_hz = 100000,
    };
    i2c_master_dev_handle_t es_dev = NULL;
    if (i2c_master_bus_add_device(s_i2c_bus, &dcfg, &es_dev) != ESP_OK) return false;

    es8311_write_reg(es_dev, 0x44, 0x08);
    es8311_write_reg(es_dev, 0x00, 0x1F);
    vTaskDelay(pdMS_TO_TICKS(20));
    es8311_write_reg(es_dev, 0x00, 0x80);
    es8311_write_reg(es_dev, 0x01, 0x3F);
    es8311_write_reg(es_dev, 0x02, 0x00);
    es8311_write_reg(es_dev, 0x03, 0x10);
    es8311_write_reg(es_dev, 0x04, 0x10);
    es8311_write_reg(es_dev, 0x05, 0x00);
    es8311_write_reg(es_dev, 0x06, 0x03);
    es8311_write_reg(es_dev, 0x07, 0x00);
    es8311_write_reg(es_dev, 0x08, 0xFF);
    es8311_write_reg(es_dev, 0x09, 0x0C);
    es8311_write_reg(es_dev, 0x0A, 0x0C);
    es8311_write_reg(es_dev, 0x0D, 0x01);
    es8311_write_reg(es_dev, 0x0E, 0x02);
    es8311_write_reg(es_dev, 0x12, 0x00);
    es8311_write_reg(es_dev, 0x13, 0x10);
    es8311_write_reg(es_dev, 0x14, 0x1A); /* Analog mic (DMIC=0) +30dB PGA */
    es8311_write_reg(es_dev, 0x15, 0x00);
    es8311_write_reg(es_dev, 0x16, 0x04);
    es8311_write_reg(es_dev, 0x17, 0xC8);
    es8311_write_reg(es_dev, 0x1B, 0x0A);
    es8311_write_reg(es_dev, 0x1C, 0x6A);
    es8311_write_reg(es_dev, 0x31, 0x00);
    es8311_write_reg(es_dev, 0x32, 0xB8);
    es8311_write_reg(es_dev, 0x37, 0x08);
    return true;
}

static uint32_t s_rng = 0x12345678;
static inline float fast_noise(void)
{
    s_rng = s_rng * 1664525UL + 1013904223UL;
    return ((float)((int32_t)(s_rng >> 16) - 32768)) / 32768.0f;
}

static void write_silence_ms(int ms)
{
    static int16_t zeros[240 * 2];
    int total_frames = (AUDIO_SAMPLE_RATE * ms) / 1000;
    size_t written = 0;
    while (total_frames > 0) {
        int chunk = total_frames > 240 ? 240 : total_frames;
        i2s_channel_write(s_i2s_tx, zeros, chunk * 4, &written, pdMS_TO_TICKS(100));
        total_frames -= chunk;
    }
}

static void play_synthesized_sound(sound_id_t id)
{
    static int16_t pcm[240 * 2];
    size_t written = 0;
    const float two_pi = 6.2831853f;

    if (id == SND_CLACK || id == SND_TICK) {
        bool fast = (id == SND_TICK);
        int total_frames = fast ? (AUDIO_SAMPLE_RATE * 11 / 1000) : (AUDIO_SAMPLE_RATE * 24 / 1000);
        float vol = fast ? 0.28f : 0.60f;
        for (int f = 0; f < total_frames; ) {
            int chunk = (total_frames - f > 240) ? 240 : (total_frames - f);
            for (int i = 0; i < chunk; i++) {
                float t = (float)(f + i) / (float)AUDIO_SAMPLE_RATE;
                float env1 = expf(-t * (fast ? 620.0f : 380.0f));
                float click = (0.65f * fast_noise() + 0.35f * sinf(two_pi * 1750.0f * t)) * env1;
                float thud = (!fast && t > 0.007f)
                                 ? (0.55f * sinf(two_pi * 480.0f * (t - 0.007f)) * expf(-(t - 0.007f) * 240.0f))
                                 : 0.0f;
                float s = (click + thud) * vol;
                if (s > 0.95f) s = 0.95f;
                if (s < -0.95f) s = -0.95f;
                int16_t v = (int16_t)(s * 30000.0f);
                pcm[2 * i] = v;
                pcm[2 * i + 1] = v;
            }
            i2s_channel_write(s_i2s_tx, pcm, chunk * 4, &written, pdMS_TO_TICKS(100));
            f += chunk;
        }
    } else if (id == SND_STAMP) {
        int total_frames = (AUDIO_SAMPLE_RATE * 60) / 1000;
        for (int f = 0; f < total_frames; ) {
            int chunk = (total_frames - f > 240) ? 240 : (total_frames - f);
            for (int i = 0; i < chunk; i++) {
                float t = (float)(f + i) / (float)AUDIO_SAMPLE_RATE;
                float s1 = (0.7f * fast_noise() + 0.3f * sinf(two_pi * 2400.0f * t)) * expf(-t * 280.0f);
                float s2 = (t > 0.018f)
                               ? ((0.8f * sinf(two_pi * 260.0f * (t - 0.018f)) + 0.3f * fast_noise()) * expf(-(t - 0.018f) * 140.0f))
                               : 0.0f;
                float s = (s1 + s2) * 0.65f;
                if (s > 0.95f) s = 0.95f;
                if (s < -0.95f) s = -0.95f;
                int16_t v = (int16_t)(s * 30000.0f);
                pcm[2 * i] = v;
                pcm[2 * i + 1] = v;
            }
            i2s_channel_write(s_i2s_tx, pcm, chunk * 4, &written, pdMS_TO_TICKS(100));
            f += chunk;
        }
    } else {
        const float notes_depart[2] = { 659.25f, 880.00f };
        const float notes_arrive[4] = { 523.25f, 659.25f, 783.99f, 1046.5f };
        const float *notes = (id == SND_DEPART) ? notes_depart : notes_arrive;
        int count = (id == SND_DEPART) ? 2 : 4;
        int note_ms = (id == SND_DEPART) ? 180 : 250;
        for (int n = 0; n < count; n++) {
            int dur_ms = (n == count - 1) ? (note_ms * 2) : note_ms;
            int total_frames = (AUDIO_SAMPLE_RATE * dur_ms) / 1000;
            float freq = notes[n];
            for (int f = 0; f < total_frames; ) {
                int chunk = (total_frames - f > 240) ? 240 : (total_frames - f);
                for (int i = 0; i < chunk; i++) {
                    float t = (float)(f + i) / (float)AUDIO_SAMPLE_RATE;
                    float attack = (t < 0.006f) ? (t / 0.006f) : 1.0f;
                    float env = attack * expf(-t * ((n == count - 1) ? 4.2f : 7.0f));
                    float wave = 0.68f * sinf(two_pi * freq * t)
                               + 0.22f * sinf(two_pi * freq * 2.0f * t) * expf(-t * 6.0f)
                               + 0.10f * sinf(two_pi * freq * 3.0f * t) * expf(-t * 12.0f);
                    int16_t v = (int16_t)(wave * env * 0.55f * 30000.0f);
                    pcm[2 * i] = v;
                    pcm[2 * i + 1] = v;
                }
                i2s_channel_write(s_i2s_tx, pcm, chunk * 4, &written, pdMS_TO_TICKS(100));
                f += chunk;
            }
        }
    }
}

static void audio_task(void *arg)
{
    bool amp_on = false;
    sound_id_t id;
    while (1) {
        TickType_t wait_ticks = amp_on ? pdMS_TO_TICKS(200) : portMAX_DELAY;
        if (xQueueReceive(s_audio_q, &id, wait_ticks) == pdTRUE) {
            if (s_sound_muted) continue;
            if (!amp_on) {
                gpio_set_level(PIN_AMP, 0);
                vTaskDelay(pdMS_TO_TICKS(6));
                amp_on = true;
            }
            int64_t blank_ms = (id == SND_TICK || id == SND_CLACK) ? 45 : 150;
            s_mic_blank_until_us = esp_timer_get_time() + 1500000LL;
            play_synthesized_sound(id);
            s_mic_blank_until_us = esp_timer_get_time() + blank_ms * 1000LL;
        } else if (amp_on) {
            write_silence_ms(10);
            gpio_set_level(PIN_AMP, 1);
            amp_on = false;
        }
    }
}

static void audio_play(sound_id_t id)
{
    if (!s_audio_q || s_sound_muted) return;
    xQueueSend(s_audio_q, &id, 0);
}

static void write_wav_header(uint8_t *hdr, uint32_t num_samples)
{
    uint32_t data_bytes = num_samples * 2;
    uint32_t riff_size  = 36 + data_bytes;
    uint32_t sample_rate = REC_SAMPLE_RATE;
    uint32_t byte_rate   = REC_SAMPLE_RATE * 2;
    uint16_t audio_fmt   = 1; /* PCM */
    uint16_t channels    = 1; /* Mono */
    uint16_t block_align = 2;
    uint16_t bits_ps     = 16;

    memcpy(hdr + 0,  "RIFF", 4);
    memcpy(hdr + 4,  &riff_size, 4);
    memcpy(hdr + 8,  "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    uint32_t fmt_sz = 16;
    memcpy(hdr + 16, &fmt_sz, 4);
    memcpy(hdr + 20, &audio_fmt, 2);
    memcpy(hdr + 22, &channels, 2);
    memcpy(hdr + 24, &sample_rate, 4);
    memcpy(hdr + 28, &byte_rate, 4);
    memcpy(hdr + 32, &block_align, 2);
    memcpy(hdr + 34, &bits_ps, 2);
    memcpy(hdr + 36, "data", 4);
    memcpy(hdr + 40, &data_bytes, 4);
}

static bool voice_rec_start(void)
{
    if (!s_audio_ready || s_rec_active || s_rec_ready_to_send || muse_ai_is_busy()) return false;
    uint8_t *buf = heap_caps_malloc(REC_WAV_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return false;
    memset(buf, 0, 44);

    /* Ensure speaker amp is muted so button sounds never bleed into recording */
    gpio_set_level(PIN_AMP, 1);
    s_rec_wav_buf = buf;
    s_rec_samples = 0;
    s_rec_vu_level = 0;
    s_rec_stop_req = false;
    s_rec_cancel_req = false;
    s_rec_ready_to_send = false;
    s_rec_active = true;
    ESP_LOGI(TAG, "Voice REC started (max %ds @ 16kHz mono in PSRAM)", REC_MAX_SECONDS);
    return true;
}

static void mic_knock_task(void *arg)
{
    static int16_t rx_buf[480 * 2];
    size_t bytes_read = 0;
    float noise_floor = 600.0f;
    int64_t warmup_until_us = esp_timer_get_time() + 1200000LL;
    int64_t knock1_us = 0, last_hit_us = 0, cooldown_until_us = 0;
    bool logged_ready = false;

    while (1) {
        if (i2s_channel_read(s_i2s_rx, rx_buf, sizeof(rx_buf), &bytes_read, pdMS_TO_TICKS(50)) != ESP_OK ||
            bytes_read < 64) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        int frames = (int)(bytes_read / 4);
        int64_t sum_l = 0, sum_r = 0;
        for (int i = 0; i < frames; i++) { sum_l += rx_buf[2 * i]; sum_r += rx_buf[2 * i + 1]; }
        int32_t mean_l = (int32_t)(sum_l / frames);
        int32_t mean_r = (int32_t)(sum_r / frames);

        /* ── Phase 4B Exclusive Voice Recording Mode (pauses knock detection) ── */
        if (s_rec_active && s_rec_wav_buf) {
            if (s_rec_cancel_req) {
                memset(s_rec_wav_buf, 0, REC_WAV_CAP);
                free(s_rec_wav_buf);
                s_rec_wav_buf = NULL;
                s_rec_samples = 0;
                s_rec_vu_level = 0;
                s_rec_active = false;
                s_rec_cancel_req = false;
                knock1_us = 0;
                ESP_LOGI(TAG, "Voice REC cancelled & scrubbed");
                continue;
            }

            /* Pick active mono channel automatically (handles L-only, R-only, or dual-mono ES8311) */
            int64_t ac_l = 0, ac_r = 0;
            for (int i = 0; i < frames; i++) {
                ac_l += abs((int32_t)rx_buf[2 * i] - mean_l);
                ac_r += abs((int32_t)rx_buf[2 * i + 1] - mean_r);
            }
            bool use_l = (ac_l >= ac_r * 2);
            bool use_r = (ac_r >= ac_l * 2);

            /* 3:1 integer decimation (48kHz -> 16kHz) with 2x gentle speech gain */
            int16_t *dst = (int16_t *)(s_rec_wav_buf + 44);
            uint32_t cur = s_rec_samples;
            int32_t vu_peak = 0;

            for (int i = 0; i + 2 < frames && cur < REC_MAX_SAMPLES; i += 3) {
                int32_t acc = 0;
                for (int k = 0; k < 3; k++) {
                    int32_t sl = (int32_t)rx_buf[2 * (i + k)] - mean_l;
                    int32_t sr = (int32_t)rx_buf[2 * (i + k) + 1] - mean_r;
                    acc += use_l ? sl : (use_r ? sr : ((sl + sr) >> 1));
                }
                int32_t s16 = (acc * 2) / 3; /* Boxcar average + 2x speech boost */
                if (s16 > 32767) s16 = 32767;
                if (s16 < -32768) s16 = -32768;
                dst[cur++] = (int16_t)s16;
                int32_t av = abs(s16);
                if (av > vu_peak) vu_peak = av;
            }
            s_rec_samples = cur;

            int vu = (int)(vu_peak / 2200);
            if (vu > 9) vu = 9;
            s_rec_vu_level = vu;

            if (s_rec_stop_req || cur >= REC_MAX_SAMPLES) {
                write_wav_header(s_rec_wav_buf, cur);
                s_rec_active = false;
                s_rec_stop_req = false;
                s_rec_vu_level = 0;
                s_rec_ready_to_send = true;
                knock1_us = 0;
                ESP_LOGI(TAG, "Voice REC finished: %lu samples (%.1fs)",
                         (unsigned long)cur, (float)cur / (float)REC_SAMPLE_RATE);
            }
            continue;
        }

        int32_t peak = 0;
        int64_t abs_sum = 0;
        for (int i = 0; i < frames; i++) {
            int32_t dl = abs(rx_buf[2 * i] - mean_l);
            int32_t dr = abs(rx_buf[2 * i + 1] - mean_r);
            int32_t m = (dl > dr) ? dl : dr;
            if (m > peak) peak = m;
            abs_sum += m;
        }
        float block_avg = (float)abs_sum / (float)frames;
        int64_t now_us = esp_timer_get_time();

        if (now_us < warmup_until_us || now_us < s_mic_blank_until_us) {
            if (now_us < warmup_until_us) noise_floor = noise_floor * 0.90f + block_avg * 0.10f;
            continue;
        }

        if (!logged_ready) {
            logged_ready = true;
            ESP_LOGI(TAG, "Mic ready on Core %d (ambient=%.0f)", xPortGetCoreID(), noise_floor);
        }

        float eff_floor = (noise_floor < 350.0f) ? 350.0f : noise_floor;
        bool is_impulse = (peak > 2200) && ((float)peak > eff_floor * 3.8f);
        if (!is_impulse) noise_floor = noise_floor * 0.96f + block_avg * 0.04f;

        if (is_impulse && now_us >= cooldown_until_us && (now_us - last_hit_us) >= 110000LL) {
            last_hit_us = now_us;
            int64_t gap_us = now_us - knock1_us;
            if (knock1_us > 0 && gap_us >= 140000LL && gap_us <= 650000LL) {
                knock1_us = 0;
                cooldown_until_us = now_us + 900000LL;
                ESP_LOGI(TAG, "DOUBLE KNOCK detected (gap=%lldms peak=%ld)", (long long)(gap_us / 1000LL), (long)peak);
                if (s_input_q) {
                    input_evt_t evt = { .type = EVT_DOUBLE_KNOCK, .x = 0, .y = 0 };
                    xQueueSend(s_input_q, &evt, 0);
                }
            } else {
                knock1_us = now_us;
            }
        }
    }
}

/* ───────── SPI DMA Sync & Backlight ───────── */
static bool IRAM_ATTR on_lcd_tx_done(esp_lcd_panel_io_handle_t io,
                                     esp_lcd_panel_io_event_data_t *ev,
                                     void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_tx_done, &woken);
    return woken == pdTRUE;
}

static void lcd_wait_dma(void)
{
    if (s_dma_in_flight) {
        xSemaphoreTake(s_tx_done, portMAX_DELAY);
        s_dma_in_flight = false;
    }
}

static void lcd_draw_dma_async(int x1, int y1, int x2, int y2, const void *buf)
{
    lcd_wait_dma();
    s_dma_in_flight = true;
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(s_panel, x1, y1, x2, y2, buf));
}

static void set_backlight_percent(uint8_t percent)
{
    if (percent > 100) percent = 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)percent * 1023 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* ───────── Rear WS2812B LED ───────── */
static void led_init(void)
{
    rmt_tx_channel_config_t cfg = {
        .gpio_num = PIN_LED, .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000, .mem_block_symbols = 64, .trans_queue_depth = 1,
    };
    if (rmt_new_tx_channel(&cfg, &s_led_ch) != ESP_OK) return;
    rmt_bytes_encoder_config_t enc = {
        .bit0 = { .level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9 },
        .bit1 = { .level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3 },
        .flags.msb_first = 1,
    };
    if (rmt_new_bytes_encoder(&enc, &s_led_enc) != ESP_OK) return;
    rmt_enable(s_led_ch);
}

static void led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led_ch || !s_led_enc) return;
    uint8_t grb[3] = { (uint8_t)((g + 3) / 4), (uint8_t)((r + 3) / 4), (uint8_t)((b + 3) / 4) };
    rmt_transmit_config_t tx = { .loop_count = 0, .flags.eot_level = 0 };
    if (rmt_transmit(s_led_ch, s_led_enc, grb, sizeof(grb), &tx) == ESP_OK) {
        rmt_tx_wait_all_done(s_led_ch, 20);
    }
    esp_rom_delay_us(60);
}

static void update_ambient_led(const station_state_t *st, int64_t now_us)
{
    /* HIGHEST PRIORITY PRIVACY OVERRIDE: Solid pure RED while microphone is recording! */
    if (s_rec_active) {
        led_set_rgb(255, 0, 0);
        return;
    }
    if (st->dimmed) {
        led_set_rgb(16, 10, 2); /* Ultra-soft night-stand ember */
        return;
    }
    float t = (float)(now_us / 1000LL) * 0.001f;
    if (st->mode == MODE_FOCUS) {
        if (st->pomo_finished) {
            float w = 0.5f + 0.5f * sinf(t * 5.0f);
            led_set_rgb((uint8_t)(40 + 160 * (1.0f - w)), (uint8_t)(140 + 90 * w), (uint8_t)(20 + 60 * w));
        } else if (!st->pomo_running) {
            led_set_rgb(48, 34, 6);
        } else if (st->preset == PRESET_BREAK_5M) {
            float b = 0.45f + 0.55f * (0.5f + 0.5f * sinf(t * 1.6f));
            led_set_rgb((uint8_t)(16 * b), (uint8_t)(120 * b), (uint8_t)(62 * b));
        } else if (st->pomo_rem_us <= 60000000LL) {
            float b = 0.30f + 0.70f * (0.5f + 0.5f * sinf(t * 4.5f));
            led_set_rgb((uint8_t)(210 * b), (uint8_t)(28 * b), (uint8_t)(12 * b));
        } else {
            float b = 0.50f + 0.50f * (0.5f + 0.5f * sinf(t * 1.4f));
            led_set_rgb((uint8_t)(135 * b), (uint8_t)(44 * b), (uint8_t)(10 * b));
        }
    } else if (st->mode == MODE_COUNT) {
        if (st->habit_today >= st->habit_goal) led_set_rgb(20, 120, 64);
        else led_set_rgb(60, 44, 12);
    } else if (st->mode == MODE_LIVE) {
        wifi_status_t ws;
        live_data_t ld;
        wifi_portal_get_status(&ws);
        live_data_get(&ld);
        if (muse_ai_is_busy()) {
            /* Gentle cyan-amber pulse while Meta Muse is preparing telegram */
            float b = 0.35f + 0.65f * (0.5f + 0.5f * sinf(t * 3.0f));
            led_set_rgb((uint8_t)(40 * b), (uint8_t)(140 * b), (uint8_t)(210 * b));
        } else if (ws.state == WIFI_ST_PORTAL_ACTIVE) {
            led_set_rgb(180, 120, 10);
        } else if (ld.weather_valid && ld.rain_prob >= 50) {
            /* Phase 3 Umbrella Alert: vivid breathing rain-blue glow! */
            float b = 0.40f + 0.60f * (0.5f + 0.5f * sinf(t * 2.2f));
            led_set_rgb((uint8_t)(12 * b), (uint8_t)(95 * b), (uint8_t)(240 * b));
        } else if (ws.state == WIFI_ST_NTP_SYNCED) {
            led_set_rgb(20, 110, 68);
        } else {
            led_set_rgb(20, 56, 110);
        }
    } else {
        /* MODE_CLOCK: Classic warm railway brass ambient glow */
        led_set_rgb(76, 52, 12);
    }
}

/* ───────── Drawing Helpers ───────── */
static const uint8_t *find_small_glyph(char c)
{
    if (c != 'v' && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (size_t i = 0; i < sizeof(SMALL_FONT) / sizeof(SMALL_FONT[0]); i++) {
        if (SMALL_FONT[i].ch == c) return SMALL_FONT[i].rows;
    }
    return SMALL_FONT[0].rows;
}

static void buf_fill(uint16_t *buf, int w, int h, uint16_t col)
{
    int n = w * h;
    for (int i = 0; i < n; i++) buf[i] = col;
}

static void buf_rect(uint16_t *buf, int bw, int bh, int x, int y, int w, int h, uint16_t col)
{
    for (int dy = 0; dy < h; dy++) {
        int py = y + dy;
        if (py < 0 || py >= bh) continue;
        for (int dx = 0; dx < w; dx++) {
            int px = x + dx;
            if (px < 0 || px >= bw) continue;
            buf[py * bw + px] = col;
        }
    }
}

static void buf_round_rect(uint16_t *buf, int bw, int bh,
                           int x, int y, int w, int h, int r,
                           uint16_t fill, uint16_t border)
{
    for (int dy = 0; dy < h; dy++) {
        int py = y + dy;
        if (py < 0 || py >= bh) continue;
        for (int dx = 0; dx < w; dx++) {
            int px = x + dx;
            if (px < 0 || px >= bw) continue;
            int cx = 0, cy = 0;
            bool in_corner = false;
            if (dx < r && dy < r) { cx = r - 1 - dx; cy = r - 1 - dy; in_corner = true; }
            else if (dx >= w - r && dy < r) { cx = dx - (w - r); cy = r - 1 - dy; in_corner = true; }
            else if (dx < r && dy >= h - r) { cx = r - 1 - dx; cy = dy - (h - r); in_corner = true; }
            else if (dx >= w - r && dy >= h - r) { cx = dx - (w - r); cy = dy - (h - r); in_corner = true; }
            if (in_corner && (cx * cx + cy * cy) > (r * r)) continue;
            bool is_edge = (dx == 0 || dx == w - 1 || dy == 0 || dy == h - 1);
            if (in_corner && (cx * cx + cy * cy) >= ((r - 1) * (r - 1))) is_edge = true;
            buf[py * bw + px] = is_edge ? border : fill;
        }
    }
}

static void buf_draw_text(uint16_t *buf, int bw, int bh,
                          int x, int y, const char *str,
                          uint16_t col, int scale)
{
    int cx = x;
    while (*str) {
        const uint8_t *rows = find_small_glyph(*str++);
        for (int r = 0; r < 7; r++) {
            uint8_t bits = rows[r];
            for (int c = 0; c < 5; c++) {
                if (bits & (1 << (4 - c))) {
                    buf_rect(buf, bw, bh, cx + c * scale, y + r * scale, scale, scale, col);
                }
            }
        }
        cx += 6 * scale;
    }
}

static void buf_draw_text_centered(uint16_t *buf, int bw, int bh,
                                   int box_x, int box_y, int box_w, int box_h,
                                   const char *str, uint16_t col, int scale)
{
    int len = (int)strlen(str);
    int tw = len > 0 ? (len * 6 - 1) * scale : 0;
    int th = 7 * scale;
    int tx = box_x + (box_w - tw) / 2;
    int ty = box_y + (box_h - th) / 2;
    buf_draw_text(buf, bw, bh, tx, ty, str, col, scale);
}

static void push_strip(int x, int y, int w, int h)
{
    lcd_wait_dma();
    int n = w * h;
    for (int i = 0; i < n; i++) s_strip_dma[i] = bswap16(s_strip_native[i]);
    lcd_draw_dma_async(x, y, x + w, y + h, s_strip_dma);
    lcd_wait_dma();
}

static void clear_screen_bg(void)
{
    buf_fill(s_strip_native, SCREEN_W, 48, COL_BG);
    for (int y = 0; y < SCREEN_H; y += 48) push_strip(0, y, SCREEN_W, 48);
}

/* ───────── Split-Flap Card Renderer ───────── */
static bool point_inside_card(int x, int y)
{
    int r = CARD_RADIUS;
    if (x < r && y < r) { int dx = r - 1 - x, dy = r - 1 - y; return dx * dx + dy * dy <= r * r; }
    if (x >= CARD_W - r && y < r) { int dx = x - (CARD_W - r), dy = r - 1 - y; return dx * dx + dy * dy <= r * r; }
    if (x < r && y >= CARD_H - r) { int dx = r - 1 - x, dy = y - (CARD_H - r); return dx * dx + dy * dy <= r * r; }
    if (x >= CARD_W - r && y >= CARD_H - r) { int dx = x - (CARD_W - r), dy = y - (CARD_H - r); return dx * dx + dy * dy <= r * r; }
    return true;
}

static void draw_big_digit(uint16_t *card, int ox, int oy, int digit, uint16_t col)
{
    if (digit < 0 || digit > 9) digit = 0;
    for (int gy = 0; gy < GLYPH_H; gy++) {
        for (int gx = 0; gx < GLYPH_W; gx++) {
            if (BIG_DIGITS[digit][gy][gx] != '#') continue;
            bool up    = (gy > 0) && (BIG_DIGITS[digit][gy - 1][gx] == '#');
            bool down  = (gy < GLYPH_H - 1) && (BIG_DIGITS[digit][gy + 1][gx] == '#');
            bool left  = (gx > 0) && (BIG_DIGITS[digit][gy][gx - 1] == '#');
            bool right = (gx < GLYPH_W - 1) && (BIG_DIGITS[digit][gy][gx + 1] == '#');
            for (int sy = 0; sy < DIGIT_SCALE; sy++) {
                for (int sx = 0; sx < DIGIT_SCALE; sx++) {
                    if (sx == 0 && sy == 0 && !up && !left) continue;
                    if (sx == DIGIT_SCALE - 1 && sy == 0 && !up && !right) continue;
                    if (sx == 0 && sy == DIGIT_SCALE - 1 && !down && !left) continue;
                    if (sx == DIGIT_SCALE - 1 && sy == DIGIT_SCALE - 1 && !down && !right) continue;
                    int px = ox + gx * DIGIT_SCALE + sx;
                    int py = oy + gy * DIGIT_SCALE + sy;
                    if (px >= 0 && px < CARD_W && py >= 0 && py < CARD_H) card[py * CARD_W + px] = col;
                }
            }
        }
    }
}

static void draw_card_base_and_hinges(uint16_t *card, bool hinges_only)
{
    if (!hinges_only) {
        for (int y = 0; y < CARD_H; y++) {
            uint16_t base_col;
            if (y < CARD_HALF_H - 1) {
                int t = y * 255 / (CARD_HALF_H - 1);
                base_col = rgb565((uint8_t)(46 - (t * 14) / 255), (uint8_t)(50 - (t * 15) / 255), (uint8_t)(60 - (t * 17) / 255));
            } else {
                int t = (y - CARD_HALF_H) * 255 / CARD_HALF_H;
                base_col = rgb565((uint8_t)(30 - (t * 10) / 255), (uint8_t)(33 - (t * 11) / 255), (uint8_t)(41 - (t * 13) / 255));
            }
            for (int x = 0; x < CARD_W; x++) {
                if (!point_inside_card(x, y)) { card[y * CARD_W + x] = COL_BG; continue; }
                bool edge = (x == 0 || x == CARD_W - 1 || y == 0 || y == CARD_H - 1 ||
                             !point_inside_card(x - 1, y) || !point_inside_card(x + 1, y) ||
                             !point_inside_card(x, y - 1) || !point_inside_card(x, y + 1));
                card[y * CARD_W + x] = edge ? COL_CARD_BORDER : base_col;
            }
        }
    } else {
        for (int x = 1; x < CARD_W - 1; x++) {
            card[(CARD_HALF_H - 1) * CARD_W + x] = COL_CARD_GAP;
            card[CARD_HALF_H * CARD_W + x] = COL_CARD_GAP;
        }
        for (int dy = -6; dy <= 6; dy++) {
            int y = CARD_HALF_H + dy;
            for (int dx = 1; dx <= 4; dx++) {
                uint16_t hc = (dx == 2 || dx == 3) ? COL_HINGE : COL_HINGE_DARK;
                card[y * CARD_W + dx] = hc;
                card[y * CARD_W + (CARD_W - 1 - dx)] = hc;
            }
        }
    }
}

static void render_card(uint16_t *card, int value, uint16_t digit_col)
{
    int tens = (value / 10) % 10;
    int ones = value % 10;
    draw_card_base_and_hinges(card, false);

    int oy = (CARD_H - DIGIT_H) / 2; /* 22 */
    draw_big_digit(card, 7, oy, tens, digit_col);
    draw_big_digit(card, 49, oy, ones, digit_col);
    draw_card_base_and_hinges(card, true);
}

/* Text-capable Solari flap card (delegates 2-digit numbers to giant DIN numerals) */
static void render_card_text(uint16_t *card, const char *str, uint16_t col)
{
    if (!str || !str[0]) str = "--";
    size_t len = strlen(str);
    if (len == 2 && str[0] >= '0' && str[0] <= '9' && str[1] >= '0' && str[1] <= '9') {
        render_card(card, (str[0] - '0') * 10 + (str[1] - '0'), col);
        return;
    }

    draw_card_base_and_hinges(card, false);
    int scale = (len <= 2) ? 5 : ((len == 3) ? 4 : 3);
    buf_draw_text_centered(card, CARD_W, CARD_H, 6, 8, CARD_W - 12, CARD_H - 16, str, col, scale);
    draw_card_base_and_hinges(card, true);
}

static void push_card_static(int card_x, const uint16_t *card_native)
{
    uint16_t *dst = s_card_dma[s_dma_idx];
    int n = CARD_W * CARD_H;
    for (int i = 0; i < n; i++) dst[i] = bswap16(card_native[i]);
    lcd_draw_dma_async(card_x, CARD_Y, card_x + CARD_W, CARD_Y + CARD_H, dst);
    s_dma_idx ^= 1;
}

static void push_card_flip_frame(int card_x, const uint16_t *old_card,
                                 const uint16_t *new_card, float p)
{
    if (p <= 0.0f) { push_card_static(card_x, old_card); return; }
    if (p >= 1.0f) { push_card_static(card_x, new_card); return; }
    uint16_t *dst = s_card_dma[s_dma_idx];
    const float pi = 3.14159265f;

    if (p < 0.5f) {
        float c = cosf(p * pi);
        int flap_h = (int)(c * (float)(CARD_HALF_H - 1));
        if (flap_h < 1) flap_h = 1;
        int flap_top = CARD_HALF_H - 1 - flap_h;
        uint8_t shade = (uint8_t)(105 + (int)(150.0f * c));
        int shadow_rows = (int)((1.0f - c) * 14.0f);

        for (int y = 0; y < CARD_H; y++) {
            if (y < flap_top) {
                for (int x = 0; x < CARD_W; x++) dst[y * CARD_W + x] = bswap16(new_card[y * CARD_W + x]);
            } else if (y < CARD_HALF_H - 1) {
                int src_y = ((y - flap_top) * (CARD_HALF_H - 1)) / flap_h;
                if (src_y >= CARD_HALF_H - 1) src_y = CARD_HALF_H - 2;
                bool is_lip = (y == flap_top);
                for (int x = 0; x < CARD_W; x++) {
                    uint16_t px = old_card[src_y * CARD_W + x];
                    if (px != COL_BG) px = is_lip ? COL_FLAP_EDGE : scale_rgb565(px, shade);
                    dst[y * CARD_W + x] = bswap16(px);
                }
            } else if (y <= CARD_HALF_H) {
                for (int x = 0; x < CARD_W; x++) dst[y * CARD_W + x] = bswap16(old_card[y * CARD_W + x]);
            } else {
                int dist = y - CARD_HALF_H;
                uint8_t bot_shade = (shadow_rows > 0 && dist <= shadow_rows)
                                        ? (uint8_t)(160 + (95 * dist) / shadow_rows) : 255;
                for (int x = 0; x < CARD_W; x++) {
                    uint16_t px = old_card[y * CARD_W + x];
                    if (px != COL_BG && bot_shade < 255) px = scale_rgb565(px, bot_shade);
                    dst[y * CARD_W + x] = bswap16(px);
                }
            }
        }
    } else {
        float c = -cosf(p * pi);
        int flap_h = (int)(c * (float)(CARD_HALF_H - 1));
        if (flap_h < 1) flap_h = 1;
        int flap_bot = CARD_HALF_H + flap_h;
        if (flap_bot >= CARD_H) flap_bot = CARD_H - 1;
        uint8_t shade = (uint8_t)(110 + (int)(145.0f * c));

        for (int y = 0; y < CARD_H; y++) {
            if (y < CARD_HALF_H) {
                for (int x = 0; x < CARD_W; x++) dst[y * CARD_W + x] = bswap16(new_card[y * CARD_W + x]);
            } else if (y <= flap_bot) {
                int src_y = CARD_HALF_H + ((y - CARD_HALF_H) * (CARD_HALF_H - 1)) / flap_h;
                if (src_y >= CARD_H) src_y = CARD_H - 1;
                bool is_lip = (y == flap_bot);
                for (int x = 0; x < CARD_W; x++) {
                    uint16_t px = new_card[src_y * CARD_W + x];
                    if (px != COL_BG) px = is_lip ? COL_FLAP_EDGE : scale_rgb565(px, shade);
                    dst[y * CARD_W + x] = bswap16(px);
                }
            } else {
                int dist = y - flap_bot;
                uint8_t bot_shade = (dist <= 6) ? (uint8_t)(130 + dist * 20) : 255;
                for (int x = 0; x < CARD_W; x++) {
                    uint16_t px = old_card[y * CARD_W + x];
                    if (px != COL_BG && bot_shade < 255) px = scale_rgb565(px, bot_shade);
                    dst[y * CARD_W + x] = bswap16(px);
                }
            }
        }
    }
    lcd_draw_dma_async(card_x, CARD_Y, card_x + CARD_W, CARD_Y + CARD_H, dst);
    s_dma_idx ^= 1;
}

/* ───────── Top Bar (38px, UI Reviewer Must-Fix Layout) ───────── */
static void draw_top_bar(const station_state_t *st)
{
    buf_fill(s_strip_native, SCREEN_W, TOP_BAR_H, COL_BAR_BG);

    uint16_t accent = COL_BRASS;
    if (st->mode == MODE_FOCUS) accent = (st->preset == PRESET_BREAK_5M || st->pomo_finished) ? COL_GREEN : COL_TOMATO;
    else if (st->mode == MODE_COUNT) accent = COL_GREEN;
    else if (st->mode == MODE_LIVE) accent = COL_BLUE;

    buf_rect(s_strip_native, SCREEN_W, TOP_BAR_H, 0, 0, SCREEN_W, 3, accent);
    buf_rect(s_strip_native, SCREEN_W, TOP_BAR_H, 0, TOP_BAR_H - 1, SCREEN_W, 1, COL_BAR_LINE);

    /* Left: Mode Menu Picker Pill (x = 6..126, y = 6..32, large readable text) */
    buf_round_rect(s_strip_native, SCREEN_W, TOP_BAR_H, 6, 6, 120, 26, 5, COL_BTN_BG, accent);
    buf_draw_text_centered(s_strip_native, SCREEN_W, TOP_BAR_H, 6, 6, 120, 26,
                           MODE_TOP_NAME[st->mode], COL_BRASS, 2);

    /* Center: 4 Mode Page Indicator Dots (x = 136..184) */
    for (int i = 0; i < MODE_TOTAL; i++) {
        int dx = 138 + i * 13;
        bool active = (i == (int)st->mode);
        buf_rect(s_strip_native, SCREEN_W, TOP_BAR_H, dx, active ? 16 : 17, active ? 7 : 5, active ? 7 : 5,
                 active ? accent : COL_BAR_LINE);
    }

    /* Contextual Pill (x = 198..252): TKT on Focus, AI on Live, DIM on Clock/Count */
    const char *mid_label = (st->mode == MODE_FOCUS) ? "TKT" : ((st->mode == MODE_LIVE) ? "AI" : "DIM");
    bool is_ai_pill = (st->mode == MODE_LIVE);
    buf_round_rect(s_strip_native, SCREEN_W, TOP_BAR_H, 198, 6, 54, 26, 5,
                   is_ai_pill ? COL_BTN_ACTIVE_BG : COL_BTN_BG,
                   is_ai_pill ? COL_BRASS : COL_BRASS_DIM);
    buf_draw_text_centered(s_strip_native, SCREEN_W, TOP_BAR_H, 198, 6, 54, 26, mid_label,
                           is_ai_pill ? COL_BRASS : COL_TEXT_LIGHT, 1);
    if (is_ai_pill) {
        muse_status_t ms;
        muse_ai_get_status(&ms);
        if (ms.unread) {
            /* Unread AI dispatch notification badge */
            buf_rect(s_strip_native, SCREEN_W, TOP_BAR_H, 202, 9, 5, 5, COL_TOMATO);
        }
    }

    /* Sound Pill (x = 258..314) */
    buf_round_rect(s_strip_native, SCREEN_W, TOP_BAR_H, 258, 6, 56, 26, 5,
                   s_sound_muted ? COL_BTN_BG : COL_BTN_ACTIVE_BG,
                   s_sound_muted ? COL_BAR_LINE : COL_BRASS);
    buf_draw_text_centered(s_strip_native, SCREEN_W, TOP_BAR_H, 258, 6, 56, 26,
                           s_sound_muted ? "MUTE" : "SND",
                           s_sound_muted ? COL_TEXT_MUTED : COL_BRASS, 1);

    push_strip(0, 0, SCREEN_W, TOP_BAR_H);
}

static bool live_board_active(const station_state_t *st, const wifi_status_t *ws, const live_data_t *ld)
{
    if (st->live_show_wifi) return false;
    if (ws->state == WIFI_ST_PORTAL_ACTIVE || ws->state == WIFI_ST_PORTAL_SCANNING) return false;
    return (ws->state == WIFI_ST_CONNECTED || ws->state == WIFI_ST_NTP_SYNCED ||
            ld->weather_valid || ld->fx_valid || ld->btc_valid);
}

static void compute_live_cards(const station_state_t *st, const live_data_t *ld,
                               char s1[8], char s2[8], char s3[8],
                               uint16_t *col1, uint16_t *col2, uint16_t *col3)
{
    if (st->live_board == LIVE_BOARD_WEATHER) {
        if (ld->weather_valid) {
            int t = ld->temp_c;
            if (t < -9) t = -9;
            if (t > 99) t = 99;
            if (t < 0) snprintf(s1, 8, "%d", t);
            else snprintf(s1, 8, "%02d", t);
            snprintf(s2, 8, "%02d", ld->rain_prob % 100);
            snprintf(s3, 8, "%.6s", ld->cond_code);
            *col1 = (t >= 31) ? COL_TOMATO : ((t <= 17) ? COL_BLUE : COL_DIGIT);
            *col2 = (ld->rain_prob >= 50) ? COL_BLUE : COL_DIGIT;
            *col3 = (ld->rain_prob >= 50) ? COL_BLUE : COL_BRASS;
        } else {
            strcpy(s1, "--"); strcpy(s2, "--"); strcpy(s3, "SYNC");
            *col1 = COL_TEXT_MUTED; *col2 = COL_TEXT_MUTED; *col3 = COL_BRASS;
        }
    } else if (st->live_board == LIVE_BOARD_USD) {
        strcpy(s1, "USD");
        *col1 = COL_BRASS;
        if (ld->fx_valid) {
            int cents = (int)lroundf(ld->usd_twd * 100.0f);
            if (cents < 0) cents = 0;
            if (cents > 99999) cents = 99999;
            snprintf(s2, 8, "%02d", (cents / 100) % 1000);
            snprintf(s3, 8, "%02d", cents % 100);
            *col2 = COL_DIGIT;
            *col3 = COL_DIGIT_MS;
        } else {
            strcpy(s2, "--"); strcpy(s3, "--");
            *col2 = COL_TEXT_MUTED; *col3 = COL_TEXT_MUTED;
        }
    } else if (st->live_board == LIVE_BOARD_JPY) {
        strcpy(s1, "JPY");
        *col1 = COL_BRASS;
        if (ld->fx_valid) {
            int cents = (int)lroundf(ld->jpy100_twd * 100.0f);
            if (cents < 0) cents = 0;
            if (cents > 99999) cents = 99999;
            snprintf(s2, 8, "%02d", (cents / 100) % 1000);
            snprintf(s3, 8, "%02d", cents % 100);
            *col2 = COL_DIGIT;
            *col3 = COL_DIGIT_MS;
        } else {
            strcpy(s2, "--"); strcpy(s3, "--");
            *col2 = COL_TEXT_MUTED; *col3 = COL_TEXT_MUTED;
        }
    } else if (st->live_board == LIVE_BOARD_BTC) {
        /* LIVE_BOARD_BTC: shows price in thousands USD, e.g. [BTC] [94] . [52] K */
        strcpy(s1, "BTC");
        *col1 = COL_TOMATO;
        if (ld->btc_valid) {
            int k100 = (int)lroundf(ld->btc_usd / 10.0f);
            if (k100 < 0) k100 = 0;
            if (k100 > 99999) k100 = 99999;
            snprintf(s2, 8, "%02d", (k100 / 100) % 1000);
            snprintf(s3, 8, "%02d", k100 % 100);
            *col2 = COL_DIGIT;
            *col3 = COL_DIGIT_MS;
        } else {
            strcpy(s2, "--"); strcpy(s3, "--");
            *col2 = COL_TEXT_MUTED; *col3 = COL_TEXT_MUTED;
        }
    } else {
        /* LIVE_BOARD_AI: Solari summary flap [AI] [RDY/NEW/KEY] [LEFT] */
        wifi_status_t ws;
        muse_status_t ms;
        wifi_portal_get_status(&ws);
        muse_ai_get_status(&ms);
        int left = ms.quota_max - ms.quota_used;
        if (left < 0) left = 0;

        strcpy(s1, "AI");
        *col1 = COL_BRASS;
        if (!ws.has_muse_key) {
            strcpy(s2, "KEY");
            *col2 = COL_TOMATO;
        } else if (ms.state == MUSE_ST_THINKING) {
            strcpy(s2, "WAIT");
            *col2 = COL_BLUE;
        } else if (ms.state == MUSE_ST_KEY_ERROR) {
            strcpy(s2, "ERR");
            *col2 = COL_TOMATO;
        } else if (ms.unread) {
            strcpy(s2, "NEW");
            *col2 = COL_GREEN;
        } else if (ms.has_reply) {
            strcpy(s2, "RDY");
            *col2 = COL_GREEN;
        } else {
            strcpy(s2, "GO");
            *col2 = COL_DIGIT;
        }
        snprintf(s3, 8, "%02d", left % 100);
        *col3 = (left > 0) ? COL_DIGIT_MS : COL_TOMATO;
    }
}

static void draw_separators(const station_state_t *st, bool bright)
{
    uint16_t col = bright ? COL_BRASS : COL_BRASS_DIM;

    /* Sep 1 */
    buf_fill(s_strip_native, 12, CARD_H, COL_BG);
    if (st->mode == MODE_COUNT) {
        buf_draw_text_centered(s_strip_native, 12, CARD_H, 0, 0, 12, CARD_H, "/", COL_BRASS_DIM, 2);
    } else if (st->mode == MODE_LIVE) {
        if (st->live_board == LIVE_BOARD_WEATHER) {
            buf_draw_text_centered(s_strip_native, 12, CARD_H, 0, 24, 12, 14, "*", COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, 12, CARD_H, 0, 38, 12, 14, "C", COL_BRASS, 1);
        } else {
            buf_rect(s_strip_native, 12, CARD_H, 5, 22, 2, 72, COL_BAR_LINE);
        }
    } else {
        buf_rect(s_strip_native, 12, CARD_H, 3, 36, 6, 8, col);
        buf_rect(s_strip_native, 12, CARD_H, 3, 72, 6, 8, col);
    }
    push_strip(102, CARD_Y, 12, CARD_H);

    /* Sep 2 */
    buf_fill(s_strip_native, 12, CARD_H, COL_BG);
    if (st->mode == MODE_FOCUS && st->ms_mode) {
        buf_rect(s_strip_native, 12, CARD_H, 3, 86, 6, 8, COL_BRASS);
    } else if (st->mode == MODE_COUNT) {
        buf_rect(s_strip_native, 12, CARD_H, 5, 20, 2, 76, COL_BAR_LINE);
    } else if (st->mode == MODE_LIVE) {
        if (st->live_board == LIVE_BOARD_WEATHER) {
            buf_draw_text_centered(s_strip_native, 12, CARD_H, 0, 30, 12, 14, "%", COL_BLUE, 1);
        } else if (st->live_board == LIVE_BOARD_AI) {
            buf_rect(s_strip_native, 12, CARD_H, 5, 22, 2, 72, COL_BAR_LINE);
        } else {
            /* Bold decimal point between integer & fractional market flaps */
            buf_rect(s_strip_native, 12, CARD_H, 3, 86, 6, 8, COL_BRASS);
        }
    } else {
        buf_rect(s_strip_native, 12, CARD_H, 3, 36, 6, 8, col);
        buf_rect(s_strip_native, 12, CARD_H, 3, 72, 6, 8, col);
    }
    push_strip(206, CARD_Y, 12, CARD_H);
}

static void draw_captions(const station_state_t *st)
{
    buf_fill(s_strip_native, SCREEN_W, 20, COL_BG);
    if (st->mode == MODE_CLOCK) {
        buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, "HOUR", COL_BRASS, 1);
        buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "MIN",  COL_BRASS, 1);
        buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16, "SEC",  COL_BRASS, 1);
    } else if (st->mode == MODE_FOCUS) {
        char leg[24];
        uint32_t next_s = (st->station_idx + 1) % ROUTE_LEN;
        snprintf(leg, sizeof(leg), "%s>%s", STATION_CODE[st->station_idx], STATION_CODE[next_s]);
        if (st->ms_mode) {
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, leg, COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "SEC", COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16, "MS 1/100", COL_TOMATO, 1);
        } else {
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, leg, COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "MIN", COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16, "SEC", COL_BRASS, 1);
        }
    } else if (st->mode == MODE_COUNT) {
        buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, "TODAY", COL_GREEN, 1);
        buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "GOAL",  COL_BRASS, 1);
        buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16, "TOTAL", COL_TEXT_MUTED, 1);
    } else if (st->mode == MODE_LIVE) {
        live_data_t ld;
        live_data_get(&ld);
        if (st->live_board == LIVE_BOARD_WEATHER) {
            bool rain_alert = ld.weather_valid && (ld.rain_prob >= 50);
            char city_cap[16];
            snprintf(city_cap, sizeof(city_cap), "%.10s", ld.weather_stale ? "STALE" : ld.city);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, "TEMP *C", COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16,
                                   rain_alert ? "UMBRELLA!" : "RAIN %",
                                   rain_alert ? COL_BLUE : COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16,
                                   city_cap, ld.weather_stale ? COL_TOMATO : COL_TEXT_LIGHT, 1);
        } else if (st->live_board == LIVE_BOARD_USD) {
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, "USD/TWD", COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "TWD", COL_TEXT_LIGHT, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16,
                                   ld.fx_stale ? "STALE" : "LIVE FX", ld.fx_stale ? COL_TOMATO : COL_GREEN, 1);
        } else if (st->live_board == LIVE_BOARD_JPY) {
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, "100 JPY", COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "TWD", COL_TEXT_LIGHT, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16,
                                   ld.fx_stale ? "STALE" : "LIVE FX", ld.fx_stale ? COL_TOMATO : COL_GREEN, 1);
        } else if (st->live_board == LIVE_BOARD_BTC) {
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, "BTC/USD", COL_TOMATO, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "K USD", COL_TEXT_LIGHT, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16,
                                   ld.btc_stale ? "STALE" : "SPOT", ld.btc_stale ? COL_TOMATO : COL_GREEN, 1);
        } else {
            wifi_status_t ws_cap;
            wifi_portal_get_status(&ws_cap);
            const char *prov_cap = (strcmp(ws_cap.ai_provider, "MUSE") == 0) ? "MUSE EMBER" : "GEMINI AI";
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_1_X, 2, CARD_W, 16, prov_cap, COL_BRASS, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_2_X, 2, CARD_W, 16, "TAP TO READ", COL_GREEN, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 20, CARD_3_X, 2, CARD_W, 16, "LEFT / 20", COL_DIGIT_MS, 1);
        }
    }
    push_strip(0, 164, SCREEN_W, 20);
}

static void draw_bottom_buttons(const station_state_t *st)
{
    buf_fill(s_strip_native, SCREEN_W, BTN_BAR_H, COL_BAR_BG);
    buf_rect(s_strip_native, SCREEN_W, BTN_BAR_H, 0, 0, SCREEN_W, 1, COL_BAR_LINE);

    if (st->mode == MODE_CLOCK) {
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, COL_BRASS_DIM);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, "H +1", COL_BRASS, 1);
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, COL_BRASS_DIM);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, "M +1", COL_BRASS, 1);
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, COL_CARD_BORDER);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, "CHIME", COL_TEXT_LIGHT, 1);
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_ACTIVE_BG, COL_BRASS);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, "MENU", COL_BRASS, 1);
    } else if (st->mode == MODE_FOCUS) {
        uint16_t b0_bg  = st->pomo_running ? COL_BTN_ACTIVE_BG : COL_GREEN_DARK;
        uint16_t b0_bd  = st->pomo_running ? COL_BRASS : COL_GREEN;
        uint16_t b0_txt = st->pomo_running ? COL_BRASS : COL_GREEN;
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, b0_bg, b0_bd);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                               st->pomo_running ? "PAUSE" : "START", b0_txt, 1);

        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, COL_CARD_BORDER);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, "RESET", COL_TEXT_LIGHT, 1);

        uint16_t b2_bg  = st->ms_mode ? COL_TOMATO_DARK : COL_BTN_BG;
        uint16_t b2_bd  = st->ms_mode ? COL_TOMATO : COL_BRASS_DIM;
        uint16_t b2_txt = st->ms_mode ? COL_DIGIT_MS : COL_TEXT_MUTED;
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, b2_bg, b2_bd);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                               st->ms_mode ? "MS:ON" : "MS:OFF", b2_txt, 1);

        uint16_t b3_c = (st->preset == PRESET_BREAK_5M) ? COL_GREEN : COL_BRASS;
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, b3_c);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                               PRESET_BTN_LABEL[st->preset], b3_c, 1);
    } else if (st->mode == MODE_COUNT) {
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_GREEN_DARK, COL_GREEN);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, "+1 ADD", COL_GREEN, 1);
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, COL_CARD_BORDER);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, "-1 UNDO", COL_TEXT_LIGHT, 1);
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, COL_BRASS_DIM);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, "GOAL +", COL_BRASS, 1);
        buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_TOMATO_DARK, COL_TOMATO);
        buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, "CLR DAY", COL_DIGIT_MS, 1);
    } else {
        /* MODE_LIVE buttons: 3-card Live Board OR Wi-Fi Captive Portal controls */
        wifi_status_t ws;
        live_data_t ld;
        wifi_portal_get_status(&ws);
        live_data_get(&ld);

        if (live_board_active(st, &ws, &ld)) {
            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_ACTIVE_BG, COL_BRASS);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, "NEXT", COL_BRASS, 1);

            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6,
                           st->live_auto_cycle ? COL_GREEN_DARK : COL_BTN_BG,
                           st->live_auto_cycle ? COL_GREEN : COL_CARD_BORDER);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                                   st->live_auto_cycle ? "AUTO" : "HOLD",
                                   st->live_auto_cycle ? COL_GREEN : COL_TEXT_MUTED, 1);

            if (st->live_board == LIVE_BOARD_AI) {
                buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6,
                               COL_TOMATO_DARK, COL_BRASS);
                buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                                       "OPEN", COL_DIGIT_MS, 1);
            } else {
                buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6,
                               ld.fetching ? COL_BTN_ACTIVE_BG : COL_BTN_BG,
                               ld.fetching ? COL_BLUE : COL_BRASS_DIM);
                buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                                       ld.fetching ? "BUSY" : "SYNC",
                                       ld.fetching ? COL_BLUE : COL_TEXT_LIGHT, 1);
            }

            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG, COL_BLUE);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, "WIFI", COL_BLUE, 1);
        } else if (ws.state == WIFI_ST_PORTAL_ACTIVE || ws.state == WIFI_ST_PORTAL_SCANNING) {
            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, 10, BTN_Y_LOCAL, 146, BTN_H, 6, COL_TOMATO_DARK, COL_TOMATO);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, 10, BTN_Y_LOCAL, 146, BTN_H, "CANCEL SETUP", COL_DIGIT_MS, 1);
            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, 164, BTN_Y_LOCAL, 146, BTN_H, 6, COL_BTN_BG, COL_BRASS);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, 164, BTN_Y_LOCAL, 146, BTN_H, "MODE MENU", COL_BRASS, 1);
        } else {
            bool can_back = (ws.state == WIFI_ST_CONNECTED || ws.state == WIFI_ST_NTP_SYNCED ||
                             ld.weather_valid || ld.fx_valid || ld.btc_valid);
            bool confirming = (esp_timer_get_time() < st->reset_confirm_until_us);
            bool has_any = ws.has_credentials || ws.has_muse_key;

            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_TOMATO_DARK, COL_TOMATO);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_0_X, BTN_Y_LOCAL, BTN_W, BTN_H, "SETUP", COL_DIGIT_MS, 1);

            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6, COL_BTN_BG,
                           ws.has_credentials ? COL_GREEN : COL_BAR_LINE);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_1_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                                   ws.has_credentials ? "RECON" : "NO WIFI",
                                   ws.has_credentials ? COL_GREEN : COL_TEXT_MUTED, 1);

            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6,
                           confirming ? COL_TOMATO_DARK : COL_BTN_BG,
                           confirming ? COL_TOMATO : (has_any ? COL_BRASS_DIM : COL_BAR_LINE));
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_2_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                                   confirming ? "SURE?" : "RESET",
                                   confirming ? COL_DIGIT_MS : (has_any ? COL_TEXT_LIGHT : COL_TEXT_MUTED), 1);

            buf_round_rect(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H, 6,
                           can_back ? COL_GREEN_DARK : COL_BTN_BG,
                           can_back ? COL_GREEN : COL_BRASS);
            buf_draw_text_centered(s_strip_native, SCREEN_W, BTN_BAR_H, BTN_3_X, BTN_Y_LOCAL, BTN_W, BTN_H,
                                   can_back ? "BACK" : "MENU",
                                   can_back ? COL_GREEN : COL_BRASS, 1);
        }
    }

    push_strip(0, BTN_BAR_Y, SCREEN_W, BTN_BAR_H);
}

/* ───────── 2x2 Full-Screen Mode Menu (Beginner Safety Net) ───────── */
static void draw_mode_menu(const station_state_t *st)
{
    const char *titles[4] = { "CLOCK", "FOCUS", "COUNT", "LIVE" };
    const char *subs[4]   = { "STATION TIME", "POMO EXPRESS", "DAILY HABIT", "WEATHER + AI" };
    const uint16_t cols[4] = { COL_BRASS, COL_TOMATO, COL_GREEN, COL_BLUE };

    /* Top header strip (y = 0..47) */
    buf_fill(s_strip_native, SCREEN_W, 48, COL_BG);
    buf_rect(s_strip_native, SCREEN_W, 48, 0, 0, SCREEN_W, 38, COL_BAR_BG);
    buf_rect(s_strip_native, SCREEN_W, 48, 0, 0, SCREEN_W, 3, COL_BRASS);
    buf_rect(s_strip_native, SCREEN_W, 48, 0, 37, SCREEN_W, 1, COL_BAR_LINE);
    buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 0, 3, SCREEN_W, 34, "SELECT STATION MODE", COL_BRASS, 2);
    push_strip(0, 0, SCREEN_W, 48);

    /* Top Row Tiles: CLOCK (0) & FOCUS (1), y = 48..143 (rendered as two 48px strips) */
    for (int row = 0; row < 2; row++) {
        int base_y = 48 + row * 96;
        int idx_l = row * 2;
        int idx_r = row * 2 + 1;

        for (int half = 0; half < 2; half++) {
            buf_fill(s_strip_native, SCREEN_W, 48, COL_BG);
            for (int side = 0; side < 2; side++) {
                int idx = (side == 0) ? idx_l : idx_r;
                int bx = (side == 0) ? 10 : 164;
                bool sel = ((int)st->mode == idx);
                uint16_t bg = sel ? COL_BTN_ACTIVE_BG : COL_BTN_BG;
                uint16_t bd = sel ? cols[idx] : COL_CARD_BORDER;

                if (half == 0) {
                    /* Upper 44px of 84px tile (y_local = 4..47) */
                    buf_rect(s_strip_native, SCREEN_W, 48, bx, 4, 146, 44, bg);
                    buf_rect(s_strip_native, SCREEN_W, 48, bx, 4, 146, 2, bd);
                    buf_rect(s_strip_native, SCREEN_W, 48, bx, 4, 2, 44, bd);
                    buf_rect(s_strip_native, SCREEN_W, 48, bx + 144, 4, 2, 44, bd);
                    buf_rect(s_strip_native, SCREEN_W, 48, bx + 8, 12, 8, 8, cols[idx]);
                    buf_draw_text_centered(s_strip_native, SCREEN_W, 48, bx, 18, 146, 24, titles[idx],
                                           sel ? COL_DIGIT : cols[idx], 2);
                } else {
                    /* Lower 40px of 84px tile (y_local = 0..39) */
                    buf_rect(s_strip_native, SCREEN_W, 48, bx, 0, 146, 40, bg);
                    buf_rect(s_strip_native, SCREEN_W, 48, bx, 38, 146, 2, bd);
                    buf_rect(s_strip_native, SCREEN_W, 48, bx, 0, 2, 40, bd);
                    buf_rect(s_strip_native, SCREEN_W, 48, bx + 144, 0, 2, 40, bd);
                    buf_draw_text_centered(s_strip_native, SCREEN_W, 48, bx, 8, 146, 18, subs[idx], COL_TEXT_MUTED, 1);
                }
            }
            push_strip(0, base_y + half * 48, SCREEN_W, 48);
        }
    }
}

/* ───────── Phase 2 Wi-Fi Captive Portal & NTP Status Board ───────── */
static void draw_live_preview_body(const station_state_t *st)
{
    wifi_status_t ws;
    wifi_portal_get_status(&ws);

    uint32_t psram_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    uint32_t int_kb   = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024);
    char line1[44] = "", line2[44] = "", line3[44] = "";

    for (int band = 0; band < 3; band++) {
        int y0 = 42 + band * 48;
        buf_fill(s_strip_native, SCREEN_W, 48, COL_BG);

        if (ws.state == WIFI_ST_PORTAL_SCANNING) {
            if (band == 0) {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40, 6, COL_BTN_ACTIVE_BG, COL_BRASS);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40, "SCANNING WIFI...", COL_BRASS, 2);
            } else if (band == 1) {
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 10, 14, 300, 18, "PLEASE WAIT 2 SECONDS", COL_TEXT_LIGHT, 1);
            }
        } else if (ws.state == WIFI_ST_PORTAL_ACTIVE) {
            int rem = ws.portal_rem_sec;
            if (rem < 0) rem = 0;
            if (band == 0) {
                snprintf(line1, sizeof(line1), "SOLARI-SETUP  %02d:%02d", rem / 60, rem % 60);
                buf_round_rect(s_strip_native, SCREEN_W, 48, 12, 4, 296, 40, 6, COL_TOMATO_DARK, COL_BRASS);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 12, 4, 296, 40, line1, COL_DIGIT_MS, 2);
            } else if (band == 1) {
                char p1[5] = "0000", p2[5] = "0000";
                if (strlen(ws.ap_pass) >= 8) {
                    memcpy(p1, ws.ap_pass, 4); p1[4] = '\0';
                    memcpy(p2, ws.ap_pass + 4, 4); p2[4] = '\0';
                }
                snprintf(line2, sizeof(line2), "PASS: %s %s", p1, p2);
                buf_round_rect(s_strip_native, SCREEN_W, 48, 12, 4, 296, 40, 6, COL_BTN_ACTIVE_BG, COL_GREEN);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 12, 4, 296, 40, line2, COL_DIGIT, 2);
            } else {
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 8, 4, 304, 16,
                                       "1. CONNECT WPA2 WITH PASS ABOVE", COL_TEXT_LIGHT, 1);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 8, 24, 304, 16,
                                       "2. OPEN 192.168.4.1 (AUTO CLOSE 5M)", COL_BRASS, 1);
            }
        } else if (ws.state == WIFI_ST_CONNECTING) {
            if (band == 0) {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40, 6, COL_BAR_BG, COL_BRASS);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40, "CONNECTING...", COL_BRASS, 2);
            } else if (band == 1) {
                snprintf(line1, sizeof(line1), "SSID: %.24s", ws.ssid);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 10, 14, 300, 18, line1, COL_TEXT_LIGHT, 1);
            }
        } else if (ws.state == WIFI_ST_CONNECTED || ws.state == WIFI_ST_NTP_SYNCED) {
            bool synced = (ws.state == WIFI_ST_NTP_SYNCED);
            muse_status_t ms;
            muse_ai_get_status(&ms);
            int left = ms.quota_max - ms.quota_used;
            if (left < 0) left = 0;

            if (band == 0) {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40, 6, COL_GREEN_DARK, COL_GREEN);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40,
                                       synced ? "NTP TIME SYNCED" : "WIFI CONNECTED", COL_GREEN, 2);
            } else if (band == 1) {
                snprintf(line1, sizeof(line1), "WIFI: %.18s  %.8s", ws.ssid, ws.city);
                snprintf(line2, sizeof(line2), "IP: %.15s   RAM:%luK", ws.ip_str, (unsigned long)(int_kb % 10000));
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 10, 4, 300, 16, line1, COL_TEXT_LIGHT, 1);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 10, 26, 300, 16, line2, COL_BRASS, 1);
            } else {
                if (ws.has_muse_key) {
                    snprintf(line3, sizeof(line3), "AI:%.6s SET LEFT:%02d/%02d",
                             ws.ai_provider, left % 100, ms.quota_max % 100);
                } else {
                    snprintf(line3, sizeof(line3), "AI KEY: NOT SET (TAP SETUP)");
                }
                buf_round_rect(s_strip_native, SCREEN_W, 48, 14, 6, 292, 32, 5, COL_BTN_BG,
                               ws.has_muse_key ? COL_GREEN : COL_BRASS_DIM);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 14, 6, 292, 32, line3,
                                       ws.has_muse_key ? COL_GREEN : COL_BRASS, 1);
            }
        } else {
            /* WIFI_ST_OFFLINE */
            if (band == 0) {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40, 6, COL_BAR_BG, COL_BLUE);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 14, 4, 292, 40, "NO WIFI SIGNAL", COL_BLUE, 2);
            } else if (band == 1) {
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 10, 4, 300, 16, "TAP WIFI SETUP TO CONNECT", COL_BRASS, 1);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 10, 26, 300, 16, "AUTO SYNC TAIWAN TIME CST+8", COL_TEXT_LIGHT, 1);
            } else {
                snprintf(line3, sizeof(line3), "PSRAM:%luKB  SRAM:%luKB", (unsigned long)psram_kb, (unsigned long)int_kb);
                buf_round_rect(s_strip_native, SCREEN_W, 48, 18, 6, 284, 32, 5, COL_BTN_BG, COL_GREEN);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 18, 6, 284, 32, line3, COL_GREEN, 1);
            }
        }
        push_strip(0, y0, SCREEN_W, 48);
    }
}

/* ───────── Vintage Edmondson Cardboard Ticket Sub-View ───────── */
static void draw_ticket_view(const station_state_t *st)
{
    uint32_t next_stn = (st->station_idx + 1) % ROUTE_LEN;
    char line_route[32], line_stats[40];
    snprintf(line_route, sizeof(line_route), "%s -> %s",
             STATION_NAME[st->station_idx], STATION_NAME[next_stn]);
    snprintf(line_stats, sizeof(line_stats), "TRIPS:%03lu   FOCUS:%04luM",
             (unsigned long)st->trips_total, (unsigned long)st->focus_mins_total);

    for (int band = 0; band < 5; band++) {
        int y0 = band * 48;
        buf_fill(s_strip_native, SCREEN_W, 48, COL_BG);
        for (int ly = 0; ly < 48; ly++) {
            int gy = y0 + ly;
            if (gy < 12 || gy > 182) continue;
            for (int gx = 14; gx <= 306; gx++) {
                int dy_n = gy - 97, dx_l = gx - 14, dx_r = gx - 306;
                if (dx_l * dx_l + dy_n * dy_n < 12 * 12) continue;
                if (dx_r * dx_r + dy_n * dy_n < 12 * 12) continue;
                bool outer = (gy == 12 || gy == 13 || gy == 181 || gy == 182 ||
                              gx == 14 || gx == 15 || gx == 305 || gx == 306);
                bool inner = (gy == 18 || gy == 176 || gx == 20 || gx == 300);
                uint16_t c = COL_TKT_PAPER;
                if (outer) c = COL_TKT_EDGE;
                else if (inner && gx >= 20 && gx <= 300 && gy >= 18 && gy <= 176) c = COL_TKT_PERF;
                s_strip_native[ly * SCREEN_W + gx] = c;
            }
        }
        if (band == 0) {
            buf_rect(s_strip_native, SCREEN_W, 48, 22, 22, 276, 20, COL_TKT_INK);
            buf_draw_text(s_strip_native, SCREEN_W, 48, 30, 29, "FOCUS EXPRESS", COL_BRASS, 1);
            buf_draw_text(s_strip_native, SCREEN_W, 48, 224, 29, "CLASS A", COL_TKT_PAPER, 1);
        } else if (band == 1) {
            buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 24, 4, 272, 12, "SCENIC RAILWAY ROUTE", COL_TKT_SUB, 1);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 24, 18, 272, 20, line_route, COL_TKT_INK, 2);
        } else if (band == 2) {
            for (int x = 32; x < 288; x += 10) buf_rect(s_strip_native, SCREEN_W, 48, x, 1, 5, 2, COL_TKT_PERF);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 24, 12, 272, 14, line_stats, COL_TKT_INK, 1);
            for (int i = 0; i < ROUTE_LEN; i++) {
                int dx = 46 + i * 32;
                uint16_t col = (i <= (int)st->station_idx) ? COL_TOMATO : COL_TKT_PERF;
                buf_rect(s_strip_native, SCREEN_W, 48, dx, 32, 8, 8, col);
                if (i < ROUTE_LEN - 1) buf_rect(s_strip_native, SCREEN_W, 48, dx + 10, 35, 20, 2,
                                                (i < (int)st->station_idx) ? COL_TOMATO : COL_TKT_PERF);
            }
        } else if (band == 3) {
            if (st->ticket_stamped) {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 86, 4, 148, 24, 4, COL_TKT_PAPER, COL_TKT_STAMP);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 86, 4, 148, 24, "STAMPED OK!", COL_TKT_STAMP, 1);
            } else {
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 24, 10, 272, 14, "TAP STAMP TO VALIDATE", COL_TKT_SUB, 1);
            }
        } else {
            buf_round_rect(s_strip_native, SCREEN_W, 48, 16, 4, 136, 38, 6, COL_BTN_BG, COL_BRASS);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 16, 4, 136, 38, "BACK", COL_BRASS, 2);
            buf_round_rect(s_strip_native, SCREEN_W, 48, 168, 4, 136, 38, 6,
                           st->ticket_stamped ? COL_GREEN_DARK : COL_TOMATO_DARK,
                           st->ticket_stamped ? COL_GREEN : COL_TOMATO);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 168, 4, 136, 38,
                                   st->ticket_stamped ? "DONE" : "STAMP",
                                   st->ticket_stamped ? COL_GREEN : COL_DIGIT_MS, 2);
        }
        push_strip(0, y0, SCREEN_W, 48);
    }
}

/* ───────── Phase 4A Vintage Railway AI Telegram Slip (16x16 Traditional Chinese) ───────── */
static void build_ai_ctx(const station_state_t *st, muse_station_ctx_t *ctx)
{
    uint32_t next_stn = (st->station_idx + 1) % ROUTE_LEN;
    memset(ctx, 0, sizeof(*ctx));
    ctx->trips_total = st->trips_total;
    ctx->focus_mins_total = st->focus_mins_total;
    ctx->habit_today = st->habit_today;
    ctx->habit_goal = st->habit_goal;
    strncpy(ctx->station_from, STATION_NAME[st->station_idx], sizeof(ctx->station_from) - 1);
    strncpy(ctx->station_to, STATION_NAME[next_stn], sizeof(ctx->station_to) - 1);
    strncpy(ctx->date_str, st->date_str, sizeof(ctx->date_str) - 1);
    ctx->hour = (st->clk_sec_of_day / 3600) % 24;
    ctx->minute = (st->clk_sec_of_day % 3600) / 60;
}

static void trigger_ai_briefing(const station_state_t *st, bool manual)
{
    muse_station_ctx_t ctx;
    build_ai_ctx(st, &ctx);
    muse_ai_request_brief(&ctx, manual);
}

static void trigger_ai_voice(const station_state_t *st, uint8_t *wav_buf, size_t wav_len)
{
    muse_station_ctx_t ctx;
    build_ai_ctx(st, &ctx);
    muse_ai_request_voice(&ctx, wav_buf, wav_len);
}

static void draw_ai_telegram_view(const station_state_t *st)
{
    (void)st;
    wifi_status_t ws;
    muse_status_t ms;
    wifi_portal_get_status(&ws);
    muse_ai_get_status(&ms);

    int left = ms.quota_max - ms.quota_used;
    if (left < 0) left = 0;

    bool rec_now = s_rec_active;
    bool busy_now = muse_ai_is_busy() || (ms.state == MUSE_ST_SENDING) || (ms.state == MUSE_ST_THINKING);
    bool is_muse = (strcmp(ws.ai_provider, "MUSE") == 0);
    const char *prov_tag = is_muse ? "MUSE EMBER 1.1" : "GEMINI FLASH-LITE";
    bool need_setup = (!ws.has_muse_key || ws.state != WIFI_ST_NTP_SYNCED ||
                       ms.state == MUSE_ST_NO_KEY || ms.state == MUSE_ST_KEY_ERROR ||
                       ms.state == MUSE_ST_NEED_WIFI_NTP);
    bool can_call = (!rec_now && !busy_now && !need_setup && left > 0 &&
                     !(ms.state == MUSE_ST_WAIT_5M && ms.backoff_rem_sec > 0));

    /* ── Dedicated High-Visibility Pure-RED Recording Privacy Screen ── */
    if (rec_now) {
        int elapsed_s = (int)(s_rec_samples / REC_SAMPLE_RATE);
        if (elapsed_s > REC_MAX_SECONDS) elapsed_s = REC_MAX_SECONDS;
        int rem_s = REC_MAX_SECONDS - elapsed_s;
        int vu = s_rec_vu_level;

        char hdr_rec[24], rem_txt[24], stop_lbl[20];
        snprintf(hdr_rec, sizeof(hdr_rec), "REC %02d/%02dS", elapsed_s, REC_MAX_SECONDS);
        snprintf(rem_txt, sizeof(rem_txt), "剩 %d 秒", rem_s);
        snprintf(stop_lbl, sizeof(stop_lbl), "STOP (%02dS)", rem_s);

        int bar_fill = (int)((s_rec_samples * 212UL) / REC_MAX_SAMPLES);
        if (bar_fill > 212) bar_fill = 212;

        for (int band = 0; band < 5; band++) {
            int y0 = band * 48;
            buf_fill(s_strip_native, SCREEN_W, 48, COL_BG);

            /* Warm paper slip inside 4px solid pure-RED warning border */
            for (int ly = 0; ly < 48; ly++) {
                int gy = y0 + ly;
                if (gy >= 10 && gy <= 182) {
                    for (int gx = 10; gx <= 310; gx++) {
                        bool outer = (gy == 10 || gy == 11 || gy == 181 || gy == 182 ||
                                      gx == 10 || gx == 11 || gx == 309 || gx == 310);
                        s_strip_native[ly * SCREEN_W + gx] = outer ? COL_REC_RED : COL_TKT_PAPER;
                    }
                }
            }

            if (band == 0) {
                buf_rect(s_strip_native, SCREEN_W, 48, 14, 14, 292, 24, COL_REC_RED);
                buf_draw_text(s_strip_native, SCREEN_W, 48, 22, 22, hdr_rec, COL_DIGIT, 1);
                buf_draw_text(s_strip_native, SCREEN_W, 48, 212, 22, "MIC ACTIVE!", COL_DIGIT, 1);
            } else if (band == 1) {
                /* 8-second visual countdown bar (y=54..70 -> ly=6..22) */
                buf_round_rect(s_strip_native, SCREEN_W, 48, 20, 6, 216, 16, 4, COL_TKT_INK, COL_REC_RED);
                if (bar_fill > 2) {
                    buf_rect(s_strip_native, SCREEN_W, 48, 22, 8, bar_fill, 12, COL_REC_RED);
                }
                cjk_draw_wrapped_band(s_strip_native, SCREEN_W, y0, 48,
                                      242, 54, 62, 18, 1, rem_txt, COL_REC_RED);
                cjk_draw_centered_band(s_strip_native, SCREEN_W, y0, 48,
                                       16, 78, 288, "正在聆聽... 請直接對著螢幕說話", COL_TKT_INK);
            } else if (band == 2) {
                /* Live 9-bar animated VU Meter (y=104..136 -> ly=8..40) */
                const int bar_h[9] = { 8, 14, 20, 26, 32, 26, 20, 14, 8 };
                for (int i = 0; i < 9; i++) {
                    int bx = 76 + i * 20;
                    bool lit = (i < vu) || (vu > 0 && i == 4);
                    int h = lit ? bar_h[i] : 6;
                    uint16_t bc = lit ? ((i >= 6) ? COL_REC_RED : COL_TOMATO) : COL_TKT_PERF;
                    buf_rect(s_strip_native, SCREEN_W, 48, bx, 38 - h, 12, h, bc);
                }
            } else if (band == 3) {
                cjk_draw_centered_band(s_strip_native, SCREEN_W, y0, 48,
                                       16, 154, 288, "雙敲暫停 · 說完點右下 STOP", COL_TKT_SUB);
            } else {
                /* Bottom 3 buttons during REC: CANCEL | MIC ON | STOP (solid RED) */
                buf_rect(s_strip_native, SCREEN_W, 48, 0, 0, SCREEN_W, 48, COL_BAR_BG);
                buf_rect(s_strip_native, SCREEN_W, 48, 0, 0, SCREEN_W, 1, COL_REC_RED);
                buf_round_rect(s_strip_native, SCREEN_W, 48, 8, 5, 78, 38, 6, COL_BTN_BG, COL_BRASS);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 8, 5, 78, 38, "CANCEL", COL_BRASS, 1);

                buf_round_rect(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, 6, COL_BTN_BG, COL_BAR_LINE);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, "MIC ON", COL_TEXT_MUTED, 1);

                buf_round_rect(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, 6, COL_REC_RED, COL_DIGIT);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, stop_lbl, COL_DIGIT, 1);
            }

            /* 4px solid pure-RED warning border around entire 320x240 display */
            for (int ly = 0; ly < 48; ly++) {
                int gy = y0 + ly;
                if (gy < 4 || gy >= SCREEN_H - 4) {
                    for (int gx = 0; gx < SCREEN_W; gx++) s_strip_native[ly * SCREEN_W + gx] = COL_REC_RED;
                } else {
                    for (int gx = 0; gx < 4; gx++) {
                        s_strip_native[ly * SCREEN_W + gx] = COL_REC_RED;
                        s_strip_native[ly * SCREEN_W + (SCREEN_W - 1 - gx)] = COL_REC_RED;
                    }
                }
            }
            push_strip(0, y0, SCREEN_W, 48);
        }
        return;
    }

    /* ── Standard Telegram / Sending / Thinking / Result View ── */
    const char *body_utf8 = "";
    char dyn_msg[180] = "";

    if (ms.state == MUSE_ST_SENDING) {
        body_utf8 = "錄音已完成（麥克風已關閉），正在安全上傳語音並交由 AI 分析，請稍候約 3 至 6 秒...";
    } else if (ms.state == MUSE_ST_THINKING) {
        body_utf8 = is_muse
            ? "正在連線 Meta MuseAI 整理電報內容，請稍候約 3 至 5 秒，勿重複點擊..."
            : "正在連線 Google Gemini 整理電報內容，請稍候約 3 至 5 秒，勿重複點擊...";
    } else if (ms.state == MUSE_ST_TOO_SHORT) {
        body_utf8 = "錄音時間太短（未滿 0.5 秒），已在本機直接丟棄、不送出也不扣額度。請點右下「REC 8S」再試！";
    } else if (!ws.has_muse_key || ms.state == MUSE_ST_NO_KEY) {
        body_utf8 = "尚未設定 AI 金鑰。請點右下「WIFI SETUP」，用手機連線後選擇 Google Gemini（免費申請）或 Meta Muse 並貼上金鑰！";
    } else if (ws.state != WIFI_ST_NTP_SYNCED || ms.state == MUSE_ST_NEED_WIFI_NTP) {
        body_utf8 = "請先連上家中 2.4GHz Wi-Fi 並等待完成台灣時間對時，再使用 AI 電報與語音問答。";
    } else if (ms.state == MUSE_ST_KEY_ERROR) {
        body_utf8 = "API 金鑰驗證失敗（401/403），已自動停止重試。請點「WIFI SETUP」確認服務商與金鑰是否相符。";
    } else if (ms.state == MUSE_ST_DAILY_CAP || left == 0) {
        body_utf8 = "今日 AI 額度已達安全上限（20/20 次），明日 00:00 自動重置，保護帳單安全。";
    } else if (ms.state == MUSE_ST_WAIT_5M && ms.backoff_rem_sec > 0) {
        snprintf(dyn_msg, sizeof(dyn_msg),
                 "請求過於頻繁（429 限流），系統已自動冷卻保護，請約 %d 秒後再試。",
                 ms.backoff_rem_sec);
        body_utf8 = dyn_msg;
    } else if (ms.state == MUSE_ST_NET_ERROR) {
        snprintf(dyn_msg, sizeof(dyn_msg),
                 "無法連線至 AI 伺服器（%s）。請點「BRIEF」或「REC 8S」重試。",
                 ms.last_err_hint[0] ? ms.last_err_hint : "逾時");
        body_utf8 = dyn_msg;
    } else if (ms.has_reply && ms.reply_utf8[0] != '\0') {
        body_utf8 = ms.reply_utf8;
    } else {
        body_utf8 = "點「BRIEF」產生今日簡報，或點右下「REC 8S」直接說中文提問（最長 8 秒，說完再點停止）。";
    }

    char hdr_right[24];
    if (busy_now) {
        snprintf(hdr_right, sizeof(hdr_right), "MIC OFF");
    } else {
        snprintf(hdr_right, sizeof(hdr_right), "LEFT %02d/%02d", left % 100, ms.quota_max % 100);
    }
    const char *hdr_title = busy_now ? "AI PROCESSING" : (ms.last_was_voice ? "SOLARI VOICE REPLY" : "SOLARI AI DISPATCH");
    char footer_line[52];
    snprintf(footer_line, sizeof(footer_line), "%.18s  %s",
             ms.footer_info[0] ? ms.footer_info : "READY", prov_tag);

    for (int band = 0; band < 5; band++) {
        int y0 = band * 48;
        buf_fill(s_strip_native, SCREEN_W, 48, COL_BG);

        for (int ly = 0; ly < 48; ly++) {
            int gy = y0 + ly;
            if (gy < 10 || gy > 182) continue;
            for (int gx = 10; gx <= 310; gx++) {
                bool outer = (gy == 10 || gy == 11 || gy == 181 || gy == 182 ||
                              gx == 10 || gx == 11 || gx == 309 || gx == 310);
                s_strip_native[ly * SCREEN_W + gx] = outer ? COL_TKT_EDGE : COL_TKT_PAPER;
            }
        }

        if (band == 0) {
            buf_rect(s_strip_native, SCREEN_W, 48, 16, 14, 288, 22, COL_TKT_INK);
            buf_draw_text(s_strip_native, SCREEN_W, 48, 22, 22, hdr_title, COL_BRASS, 1);
            buf_draw_text(s_strip_native, SCREEN_W, 48, busy_now ? 254 : 238, 22, hdr_right,
                          busy_now ? COL_GREEN : ((left > 0) ? COL_GREEN : COL_TOMATO), 1);
            for (int x = 18; x < 302; x += 10) {
                buf_rect(s_strip_native, SCREEN_W, 48, x, 40, 5, 1, COL_TKT_PERF);
            }
        }

        if (band < 4) {
            cjk_draw_wrapped_band(s_strip_native, SCREEN_W, y0, 48,
                                  20, 46, 280, 21, 5, body_utf8, COL_TKT_INK);
        }

        if (band == 3) {
            for (int x = 18; x < 302; x += 10) {
                buf_rect(s_strip_native, SCREEN_W, 48, x, 16, 5, 1, COL_TKT_PERF);
            }
            buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 16, 21, 288, 14,
                                   footer_line, COL_TKT_SUB, 1);
        }

        if (band == 4) {
            /* Phase 4B 3-button bottom bar: BACK (78) | BRIEF (96) | REC 8S (118) */
            buf_rect(s_strip_native, SCREEN_W, 48, 0, 0, SCREEN_W, 48, COL_BAR_BG);
            buf_rect(s_strip_native, SCREEN_W, 48, 0, 0, SCREEN_W, 1, COL_BAR_LINE);

            buf_round_rect(s_strip_native, SCREEN_W, 48, 8, 5, 78, 38, 6, COL_BTN_BG,
                           busy_now ? COL_BAR_LINE : COL_BRASS);
            buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 8, 5, 78, 38,
                                   busy_now ? "WAIT" : "BACK",
                                   busy_now ? COL_TEXT_MUTED : COL_BRASS, 1);

            if (busy_now) {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, 6, COL_BTN_BG, COL_BLUE);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, "BUSY", COL_BLUE, 1);
                buf_round_rect(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, 6, COL_BTN_BG, COL_BLUE);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, "BUSY...", COL_BLUE, 1);
            } else if (need_setup) {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, 6, COL_BTN_BG, COL_BAR_LINE);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, "BRIEF", COL_TEXT_MUTED, 1);
                buf_round_rect(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, 6, COL_TOMATO_DARK, COL_TOMATO);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, "WIFI SETUP", COL_DIGIT_MS, 1);
            } else {
                buf_round_rect(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, 6,
                               can_call ? COL_GREEN_DARK : COL_BTN_BG,
                               can_call ? COL_GREEN : COL_CARD_BORDER);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 92, 5, 96, 38, "BRIEF",
                                       can_call ? COL_GREEN : COL_TEXT_MUTED, 1);

                const char *rlbl = (left == 0) ? "DAILY CAP" : (can_call ? "REC 8S" : "WAIT 5M");
                buf_round_rect(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, 6,
                               can_call ? COL_TOMATO_DARK : COL_BTN_BG,
                               can_call ? COL_TOMATO : COL_CARD_BORDER);
                buf_draw_text_centered(s_strip_native, SCREEN_W, 48, 194, 5, 118, 38, rlbl,
                                       can_call ? COL_DIGIT_MS : COL_TEXT_MUTED, 1);
            }
        }

        push_strip(0, y0, SCREEN_W, 48);
    }
}

/* ───────── Hardware Init (LCD + Axis-Locked Touch) ───────── */
static void init_lcd_es3c28p(void)
{
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));
    ledc_channel_config_t pwm = {
        .gpio_num = PIN_LCD_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&pwm));

    spi_bus_config_t buscfg = {
        .sclk_io_num = PIN_LCD_SCLK, .mosi_io_num = PIN_LCD_MOSI, .miso_io_num = PIN_LCD_MISO,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = SCREEN_W * 48 * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = PIN_LCD_DC, .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = 20 * 1000 * 1000, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
        .spi_mode = 0, .trans_queue_depth = 2, .on_color_trans_done = on_lcd_tx_done,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &io_handle));

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = -1, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR, .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(io_handle, &panel_config, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, false, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
}

static void touch_task(void *arg)
{
    bool tracking = false;
    int16_t sx = 0, sy = 0, lx = 0, ly = 0;
    int64_t last_evt_us = 0;

    while (1) {
        esp_lcd_touch_point_data_t p = { 0 };
        uint8_t n = 0;
        bool pressed = false;
        int16_t cx = 0, cy = 0;

        if (esp_lcd_touch_read_data(s_touch) == ESP_OK &&
            esp_lcd_touch_get_data(s_touch, &p, &n, 1) == ESP_OK &&
            n > 0 && p.x < 240 && p.y < 320) {
            pressed = true;
            cx = (int16_t)p.y;
            cy = (int16_t)(239 - p.x);
        }

        if (pressed && !tracking) {
            tracking = true;
            sx = lx = cx;
            sy = ly = cy;
        } else if (pressed && tracking) {
            lx = cx;
            ly = cy;
        } else if (!pressed && tracking) {
            tracking = false;
            int64_t now_us = esp_timer_get_time();
            if (now_us - last_evt_us > 160000LL) {
                last_evt_us = now_us;
                int dx = lx - sx;
                int dy = ly - sy;
                int adx = abs(dx), ady = abs(dy);
                input_evt_t evt = { .x = sx, .y = sy, .type = EVT_TAP };

                /* Axis-locked swipe recognition (UI Reviewer Must-Fix) */
                if (sy >= TOP_BAR_H && sy < BTN_BAR_Y) {
                    if (adx >= 36 && adx * 2 > ady * 3) {
                        evt.type = (dx < 0) ? EVT_SWIPE_LEFT : EVT_SWIPE_RIGHT;
                    } else if (ady >= 32 && ady * 2 > adx * 3) {
                        evt.type = (dy < 0) ? EVT_SWIPE_UP : EVT_SWIPE_DOWN;
                    }
                }
                xQueueSend(s_input_q, &evt, 0);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(18));
    }
}

static void init_touch_es3c28p(void)
{
    esp_lcd_panel_io_handle_t tio = NULL;
    esp_lcd_panel_io_i2c_config_t tcfg = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    if (esp_lcd_new_panel_io_i2c(s_i2c_bus, &tcfg, &tio) != ESP_OK) return;
    esp_lcd_touch_config_t tc = {
        .x_max = 240, .y_max = 320, .rst_gpio_num = PIN_TOUCH_RST, .int_gpio_num = PIN_TOUCH_INT,
    };
    if (esp_lcd_touch_new_i2c_ft5x06(tio, &tc, &s_touch) != ESP_OK) return;
    s_input_q = xQueueCreate(8, sizeof(input_evt_t));
    xTaskCreatePinnedToCore(touch_task, "touch_task", 3072, NULL, 4, NULL, 1);
}

/* ───────── Value Calculation & Flip Animations ───────── */
static void compute_mode_cards(const station_state_t *st, int *c1, int *c2, int *c3)
{
    if (st->mode == MODE_CLOCK) {
        int s = st->clk_sec_of_day % 86400;
        *c1 = s / 3600;
        *c2 = (s % 3600) / 60;
        *c3 = s % 60;
    } else if (st->mode == MODE_FOCUS) {
        int64_t rem_ms = st->pomo_rem_us / 1000LL;
        if (rem_ms < 0) rem_ms = 0;
        if (st->ms_mode) {
            int ts = (int)(rem_ms / 1000LL);
            int cs = (int)((rem_ms % 1000LL) / 10LL);
            if (st->pomo_running && rem_ms > 0) cs = (cs / 10) * 10;
            *c1 = (ts / 60) % 100;
            *c2 = ts % 60;
            *c3 = cs;
        } else {
            int ts = st->pomo_running ? (int)((rem_ms + 999LL) / 1000LL) : (int)(rem_ms / 1000LL);
            if (st->pomo_rem_us == st->pomo_total_us) ts = (int)(st->pomo_total_us / 1000000LL);
            *c1 = (ts / 3600) % 100;
            *c2 = (ts % 3600) / 60;
            *c3 = ts % 60;
        }
    } else if (st->mode == MODE_COUNT) {
        *c1 = (int)(st->habit_today % 100);
        *c2 = (int)(st->habit_goal % 100);
        *c3 = (int)(st->habit_total % 100);
    } else {
        *c1 = 0; *c2 = 0; *c3 = 0;
    }
}

static uint16_t card_digit_color(const station_state_t *st, int card_idx)
{
    if (st->mode == MODE_FOCUS && st->ms_mode && card_idx == 3) return COL_DIGIT_MS;
    if (st->mode == MODE_COUNT && card_idx == 1 && st->habit_today >= st->habit_goal) return COL_DIGIT_GREEN;
    return COL_DIGIT;
}

static void redraw_current_screen(station_state_t *st)
{
    if (st->subview == SUBVIEW_MENU) {
        draw_mode_menu(st);
        return;
    }
    if (st->subview == SUBVIEW_TICKET) {
        draw_ticket_view(st);
        return;
    }
    if (st->subview == SUBVIEW_AI) {
        draw_ai_telegram_view(st);
        return;
    }

    clear_screen_bg();
    draw_top_bar(st);
    draw_bottom_buttons(st);

    if (st->mode == MODE_LIVE) {
        wifi_status_t ws;
        live_data_t ld;
        wifi_portal_get_status(&ws);
        live_data_get(&ld);

        if (!live_board_active(st, &ws, &ld)) {
            draw_live_preview_body(st);
            return;
        }

        draw_separators(st, true);
        draw_captions(st);
        compute_live_cards(st, &ld, st->disp_s1, st->disp_s2, st->disp_s3,
                           &st->disp_col1, &st->disp_col2, &st->disp_col3);
        st->last_live_seq = ld.update_seq;
        st->last_live_fetching = ld.fetching;
        st->live_next_cycle_us = esp_timer_get_time() + LIVE_CYCLE_US;

        render_card_text(s_card_new_a, st->disp_s1, st->disp_col1);
        push_card_static(CARD_1_X, s_card_new_a);
        render_card_text(s_card_new_a, st->disp_s2, st->disp_col2);
        push_card_static(CARD_2_X, s_card_new_a);
        render_card_text(s_card_new_a, st->disp_s3, st->disp_col3);
        push_card_static(CARD_3_X, s_card_new_a);
        lcd_wait_dma();
        return;
    }

    draw_separators(st, true);
    draw_captions(st);
    compute_mode_cards(st, &st->disp_c1, &st->disp_c2, &st->disp_c3);

    render_card(s_card_new_a, st->disp_c1, card_digit_color(st, 1));
    push_card_static(CARD_1_X, s_card_new_a);
    render_card(s_card_new_a, st->disp_c2, card_digit_color(st, 2));
    push_card_static(CARD_2_X, s_card_new_a);
    render_card(s_card_new_a, st->disp_c3, card_digit_color(st, 3));
    push_card_static(CARD_3_X, s_card_new_a);
    lcd_wait_dma();
}

static void animate_cards(station_state_t *st, int new_c1, int new_c2, int new_c3)
{
    bool ch1 = (new_c1 != st->disp_c1);
    bool ch2 = (new_c2 != st->disp_c2);
    bool ch3 = (new_c3 != st->disp_c3);
    if (!ch1 && !ch2 && !ch3) return;

    uint16_t col1 = card_digit_color(st, 1);
    uint16_t col2 = card_digit_color(st, 2);
    uint16_t col3 = card_digit_color(st, 3);
    bool fast_ms = (st->mode == MODE_FOCUS && st->ms_mode);

    if (fast_ms) {
        audio_play((ch2 || ch1) ? SND_CLACK : SND_TICK);
        const int frames = 5;
        if (ch3 && ch2) {
            render_card(s_card_old_a, st->disp_c3, col3);
            render_card(s_card_new_a, new_c3, col3);
            render_card(s_card_old_b, st->disp_c2, col2);
            render_card(s_card_new_b, new_c2, col2);
            for (int f = 1; f <= frames; f++) {
                float p = (float)f / (float)frames;
                push_card_flip_frame(CARD_3_X, s_card_old_a, s_card_new_a, p);
                push_card_flip_frame(CARD_2_X, s_card_old_b, s_card_new_b, p);
            }
            if (ch1) {
                render_card(s_card_old_a, st->disp_c1, col1);
                render_card(s_card_new_a, new_c1, col1);
                for (int f = 1; f <= frames; f++) {
                    push_card_flip_frame(CARD_1_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
                }
            }
        } else if (ch3) {
            render_card(s_card_old_a, st->disp_c3, col3);
            render_card(s_card_new_a, new_c3, col3);
            for (int f = 1; f <= frames; f++) {
                push_card_flip_frame(CARD_3_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
            }
        } else {
            if (ch2) {
                render_card(s_card_old_a, st->disp_c2, col2);
                render_card(s_card_new_a, new_c2, col2);
                for (int f = 1; f <= frames; f++) push_card_flip_frame(CARD_2_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
            }
            if (ch1) {
                render_card(s_card_old_a, st->disp_c1, col1);
                render_card(s_card_new_a, new_c1, col1);
                for (int f = 1; f <= frames; f++) push_card_flip_frame(CARD_1_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
            }
        }
    } else {
        const int frames = 10;
        if (ch3) {
            audio_play(SND_CLACK);
            render_card(s_card_old_a, st->disp_c3, col3);
            render_card(s_card_new_a, new_c3, col3);
            for (int f = 1; f <= frames; f++) {
                push_card_flip_frame(CARD_3_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
                vTaskDelay(pdMS_TO_TICKS(7));
            }
        }
        if (ch2) {
            audio_play(SND_CLACK);
            render_card(s_card_old_a, st->disp_c2, col2);
            render_card(s_card_new_a, new_c2, col2);
            for (int f = 1; f <= frames; f++) {
                push_card_flip_frame(CARD_2_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
                vTaskDelay(pdMS_TO_TICKS(7));
            }
        }
        if (ch1) {
            audio_play(SND_CLACK);
            render_card(s_card_old_a, st->disp_c1, col1);
            render_card(s_card_new_a, new_c1, col1);
            for (int f = 1; f <= frames; f++) {
                push_card_flip_frame(CARD_1_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
                vTaskDelay(pdMS_TO_TICKS(7));
            }
        }
    }

    lcd_wait_dma();
    st->disp_c1 = new_c1;
    st->disp_c2 = new_c2;
    st->disp_c3 = new_c3;
}

/* Cascading 3-card Solari flip animation for Phase 3 Live Weather & Market boards */
static void animate_live_cards(station_state_t *st,
                               const char *n1, uint16_t col1,
                               const char *n2, uint16_t col2,
                               const char *n3, uint16_t col3)
{
    bool ch1 = (strcmp(n1, st->disp_s1) != 0 || col1 != st->disp_col1);
    bool ch2 = (strcmp(n2, st->disp_s2) != 0 || col2 != st->disp_col2);
    bool ch3 = (strcmp(n3, st->disp_s3) != 0 || col3 != st->disp_col3);
    if (!ch1 && !ch2 && !ch3) return;

    const int frames = 9;
    if (ch1) {
        if (!st->dimmed) audio_play(SND_CLACK);
        render_card_text(s_card_old_a, st->disp_s1, st->disp_col1);
        render_card_text(s_card_new_a, n1, col1);
        for (int f = 1; f <= frames; f++) {
            push_card_flip_frame(CARD_1_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
            vTaskDelay(pdMS_TO_TICKS(7));
        }
    }
    if (ch2) {
        if (!st->dimmed) audio_play(SND_CLACK);
        render_card_text(s_card_old_a, st->disp_s2, st->disp_col2);
        render_card_text(s_card_new_a, n2, col2);
        for (int f = 1; f <= frames; f++) {
            push_card_flip_frame(CARD_2_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
            vTaskDelay(pdMS_TO_TICKS(7));
        }
    }
    if (ch3) {
        if (!st->dimmed) audio_play(SND_CLACK);
        render_card_text(s_card_old_a, st->disp_s3, st->disp_col3);
        render_card_text(s_card_new_a, n3, col3);
        for (int f = 1; f <= frames; f++) {
            push_card_flip_frame(CARD_3_X, s_card_old_a, s_card_new_a, (float)f / (float)frames);
            vTaskDelay(pdMS_TO_TICKS(7));
        }
    }

    lcd_wait_dma();
    strncpy(st->disp_s1, n1, sizeof(st->disp_s1) - 1); st->disp_s1[sizeof(st->disp_s1) - 1] = '\0';
    strncpy(st->disp_s2, n2, sizeof(st->disp_s2) - 1); st->disp_s2[sizeof(st->disp_s2) - 1] = '\0';
    strncpy(st->disp_s3, n3, sizeof(st->disp_s3) - 1); st->disp_s3[sizeof(st->disp_s3) - 1] = '\0';
    st->disp_col1 = col1;
    st->disp_col2 = col2;
    st->disp_col3 = col3;
}

static void step_live_board(station_state_t *st, int delta)
{
    wifi_status_t ws;
    live_data_t ld;
    wifi_portal_get_status(&ws);
    live_data_get(&ld);
    if (!live_board_active(st, &ws, &ld)) return;

    st->live_board = (live_board_t)((st->live_board + delta + LIVE_BOARD_COUNT) % LIVE_BOARD_COUNT);
    st->live_next_cycle_us = esp_timer_get_time() + LIVE_CYCLE_US;
    draw_separators(st, true);
    draw_captions(st);
    draw_bottom_buttons(st);

    char n1[8], n2[8], n3[8];
    uint16_t c1, c2, c3;
    compute_live_cards(st, &ld, n1, n2, n3, &c1, &c2, &c3);
    animate_live_cards(st, n1, c1, n2, c2, n3, c3);
}

static void parse_build_time(station_state_t *st)
{
    int h = 12, m = 0, s = 0;
    sscanf(__TIME__, "%d:%d:%d", &h, &m, &s);
    st->clk_sec_of_day = (h * 3600 + m * 60 + s + 20) % 86400;
    st->clk_next_sec_us = esp_timer_get_time() + 1000000LL;

    char mon_str[4] = "DEC";
    int day = 19, year = 2026;
    sscanf(__DATE__, "%3s %d %d", mon_str, &day, &year);
    const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *pos = strstr(months, mon_str);
    int mon = pos ? (int)((pos - months) / 3 + 1) : 1;
    snprintf(st->date_str, sizeof(st->date_str), "%04u-%02u-%02u",
             (unsigned)(year % 10000), (unsigned)(mon % 100), (unsigned)(day % 100));
}

static void enter_dim_mode(station_state_t *st)
{
    if (st->dimmed) return;
    st->dimmed = true;
    set_backlight_percent(BL_DIM);
    ESP_LOGI(TAG, "Display dimmed (double-knock or tap to wake)");
}

static void wake_from_dim(station_state_t *st)
{
    st->dimmed = false;
    st->last_activity_us = esp_timer_get_time();
    set_backlight_percent(BL_BRIGHT);
    audio_play(SND_CLACK);
    led_set_rgb(240, 190, 40);
    ESP_LOGI(TAG, "Display WOKEN cleanly (no action misfire)");
}

/* ───────── Unified Input Handler (Touch + Swipes + Double-Knock) ───────── */
static void handle_input(station_state_t *st, const input_evt_t *evt)
{
    st->last_activity_us = esp_timer_get_time();

    /* STRICT CONFLICT-FREE RULE: If dimmed, ANY input ONLY wakes the screen! */
    if (st->dimmed) {
        wake_from_dim(st);
        return;
    }

    /* Double-knock when awake: context-aware per mode (STRICTLY NO-OP in SUBVIEW_AI!) */
    if (evt->type == EVT_DOUBLE_KNOCK) {
        if (st->subview == SUBVIEW_AI) {
            return; /* Never accidentally trigger AI or dismiss telegram on desk knock */
        }
        if (st->subview == SUBVIEW_MENU) {
            st->subview = SUBVIEW_MAIN;
            audio_play(SND_CLACK);
            redraw_current_screen(st);
            return;
        }
        if (st->subview == SUBVIEW_TICKET) {
            st->subview = SUBVIEW_MAIN;
            redraw_current_screen(st);
        }
        if (st->mode == MODE_FOCUS) {
            if (st->pomo_finished) {
                st->pomo_finished = false;
                st->pomo_rem_us = st->pomo_total_us;
                st->pomo_running = true;
                st->pomo_last_us = esp_timer_get_time();
                audio_play(SND_DEPART);
                redraw_current_screen(st);
            } else {
                st->pomo_running = !st->pomo_running;
                st->pomo_last_us = esp_timer_get_time();
                audio_play(st->pomo_running ? SND_DEPART : SND_CLACK);
                redraw_current_screen(st);
            }
            led_set_rgb(240, 190, 40);
        } else if (st->mode == MODE_COUNT) {
            st->habit_today = (st->habit_today + 1) % 100;
            st->habit_total = (st->habit_total + 1) % 100;
            nvs_save(st);
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
            if (st->habit_today == st->habit_goal) audio_play(SND_ARRIVE);
            led_set_rgb(80, 220, 120);
        } else if (st->mode == MODE_LIVE) {
            step_live_board(st, 1);
        } else {
            audio_play(SND_CLACK);
            led_set_rgb(240, 190, 40);
        }
        return;
    }

    /* 2x2 Mode Menu taps */
    if (st->subview == SUBVIEW_MENU) {
        if (evt->y < 48) {
            st->subview = SUBVIEW_MAIN;
        } else {
            int col = (evt->x < 160) ? 0 : 1;
            int row = (evt->y < 144) ? 0 : 1;
            st->mode = (app_mode_t)(row * 2 + col);
            st->subview = SUBVIEW_MAIN;
        }
        audio_play(SND_CLACK);
        redraw_current_screen(st);
        return;
    }

    /* Vintage Cardboard Ticket taps */
    if (st->subview == SUBVIEW_TICKET) {
        if (evt->y >= 188 && evt->x >= 160) {
            st->ticket_stamped = true;
            audio_play(SND_STAMP);
            draw_ticket_view(st);
            led_set_rgb(80, 230, 120);
        } else {
            st->subview = SUBVIEW_MAIN;
            audio_play(SND_CLACK);
            redraw_current_screen(st);
        }
        return;
    }

    /* Phase 4A/4B Vintage Railway AI Telegram & Voice Q&A taps (Swipes & Double-Knock ignored) */
    if (st->subview == SUBVIEW_AI) {
        if (evt->type != EVT_TAP || evt->y < 184) return;

        /* Active Recording controls: CANCEL (left) | STOP (right) */
        if (s_rec_active) {
            if (evt->x < 90) {
                s_rec_cancel_req = true;
                for (int i = 0; i < 10 && s_rec_active; i++) vTaskDelay(pdMS_TO_TICKS(10));
                audio_play(SND_CLACK);
                draw_ai_telegram_view(st);
            } else if (evt->x >= 190) {
                s_rec_stop_req = true;
            }
            return;
        }

        if (muse_ai_is_busy()) return; /* Lock all buttons while uploading/thinking */

        wifi_status_t ws;
        muse_status_t ms;
        wifi_portal_get_status(&ws);
        muse_ai_get_status(&ms);
        int left = ms.quota_max - ms.quota_used;
        bool need_setup = (!ws.has_muse_key || ws.state != WIFI_ST_NTP_SYNCED ||
                           ms.state == MUSE_ST_NO_KEY || ms.state == MUSE_ST_KEY_ERROR ||
                           ms.state == MUSE_ST_NEED_WIFI_NTP);
        bool can_call = (!need_setup && left > 0 &&
                         !(ms.state == MUSE_ST_WAIT_5M && ms.backoff_rem_sec > 0));

        if (evt->x < 90) {
            /* BACK */
            st->subview = SUBVIEW_MAIN;
            audio_play(SND_CLACK);
            redraw_current_screen(st);
        } else if (evt->x < 192) {
            /* BRIEF (text summary) */
            if (can_call) {
                audio_play(SND_DEPART);
                trigger_ai_briefing(st, true);
                draw_ai_telegram_view(st);
            }
        } else {
            /* Right Golden Thumb Zone: WIFI SETUP (if needed) OR REC 8S (Push-to-Talk!) */
            if (need_setup) {
                st->subview = SUBVIEW_MAIN;
                st->mode = MODE_LIVE;
                st->live_show_wifi = true;
                audio_play(SND_DEPART);
                wifi_portal_start_setup();
                redraw_current_screen(st);
            } else if (can_call) {
                if (voice_rec_start()) {
                    led_set_rgb(255, 0, 0); /* Immediate hardware-level RED LED */
                    draw_ai_telegram_view(st);
                }
            }
        }
        return;
    }

    /* Horizontal Swipes cycle smoothly across the 4 modes */
    if (evt->type == EVT_SWIPE_LEFT || evt->type == EVT_SWIPE_RIGHT) {
        int delta = (evt->type == EVT_SWIPE_LEFT) ? 1 : (MODE_TOTAL - 1);
        st->mode = (app_mode_t)((st->mode + delta) % MODE_TOTAL);
        audio_play(SND_CLACK);
        redraw_current_screen(st);
        return;
    }

    /* Vertical Swipes: ONLY in FOCUS while PAUSED (UI Reviewer Must-Fix!) */
    if (evt->type == EVT_SWIPE_UP || evt->type == EVT_SWIPE_DOWN) {
        if (st->mode == MODE_FOCUS && !st->pomo_running) {
            int64_t cur_min = (st->pomo_rem_us + 59999999LL) / 60000000LL;
            int64_t new_min = cur_min + ((evt->type == EVT_SWIPE_UP) ? 5 : -5);
            if (new_min < 1) new_min = 1;
            if (new_min > 90) new_min = 90;
            st->pomo_total_us = new_min * 60000000LL;
            st->pomo_rem_us = st->pomo_total_us;
            st->pomo_finished = false;
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
        } else if (st->mode == MODE_COUNT && evt->type == EVT_SWIPE_UP) {
            st->habit_today = (st->habit_today + 1) % 100;
            st->habit_total = (st->habit_total + 1) % 100;
            nvs_save(st);
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
            if (st->habit_today == st->habit_goal) audio_play(SND_ARRIVE);
        } else if (st->mode == MODE_LIVE) {
            step_live_board(st, (evt->type == EVT_SWIPE_UP) ? 1 : -1);
        }
        return;
    }

    /* Top Bar Taps (y < 40) */
    if (evt->y < 40) {
        if (evt->x <= 135) {
            st->subview = SUBVIEW_MENU;
            audio_play(SND_CLACK);
            draw_mode_menu(st);
        } else if (evt->x >= 254) {
            s_sound_muted = !s_sound_muted;
            nvs_save(st);
            draw_top_bar(st);
            if (!s_sound_muted) audio_play(SND_CLACK);
        } else if (evt->x >= 194) {
            if (st->mode == MODE_FOCUS) {
                st->subview = SUBVIEW_TICKET;
                audio_play(SND_CLACK);
                draw_ticket_view(st);
            } else if (st->mode == MODE_LIVE) {
                st->subview = SUBVIEW_AI;
                muse_ai_mark_read();
                audio_play(SND_CLACK);
                draw_ai_telegram_view(st);
            } else {
                enter_dim_mode(st);
            }
        }
        return;
    }

    /* Tapping center split-flap cards on LIVE_BOARD_AI opens AI Telegram directly */
    if (evt->y >= 40 && evt->y < 186) {
        if (st->mode == MODE_LIVE && st->live_board == LIVE_BOARD_AI) {
            wifi_status_t ws;
            live_data_t ld;
            wifi_portal_get_status(&ws);
            live_data_get(&ld);
            if (live_board_active(st, &ws, &ld)) {
                st->subview = SUBVIEW_AI;
                muse_ai_mark_read();
                audio_play(SND_CLACK);
                draw_ai_telegram_view(st);
            }
        }
        return;
    }

    /* Bottom Button Bar Taps (y >= 186) */
    if (evt->y < 186) return;

    if (st->mode == MODE_CLOCK) {
        if (evt->x < BTN_1_X) {
            st->clk_sec_of_day = (st->clk_sec_of_day + 3600) % 86400;
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
        } else if (evt->x < BTN_2_X) {
            st->clk_sec_of_day = (st->clk_sec_of_day + 60) % 86400;
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
        } else if (evt->x < BTN_3_X) {
            audio_play(SND_ARRIVE);
        } else {
            st->subview = SUBVIEW_MENU;
            audio_play(SND_CLACK);
            draw_mode_menu(st);
        }
    } else if (st->mode == MODE_FOCUS) {
        if (evt->x < BTN_1_X) {
            if (st->pomo_finished) {
                st->pomo_finished = false;
                st->pomo_rem_us = st->pomo_total_us;
                st->pomo_running = true;
                st->pomo_last_us = esp_timer_get_time();
                audio_play(SND_DEPART);
            } else {
                st->pomo_running = !st->pomo_running;
                st->pomo_last_us = esp_timer_get_time();
                audio_play(st->pomo_running ? SND_DEPART : SND_CLACK);
            }
            redraw_current_screen(st);
        } else if (evt->x < BTN_2_X) {
            st->pomo_running = false;
            st->pomo_finished = false;
            st->pomo_total_us = (int64_t)PRESET_SECONDS[st->preset] * 1000000LL;
            st->pomo_rem_us = st->pomo_total_us;
            audio_play(SND_CLACK);
            redraw_current_screen(st);
        } else if (evt->x < BTN_3_X) {
            st->ms_mode = !st->ms_mode;
            audio_play(SND_CLACK);
            redraw_current_screen(st);
        } else {
            st->preset = (preset_t)((st->preset + 1) % PRESET_COUNT);
            st->pomo_running = false;
            st->pomo_finished = false;
            st->pomo_total_us = (int64_t)PRESET_SECONDS[st->preset] * 1000000LL;
            st->pomo_rem_us = st->pomo_total_us;
            audio_play(SND_CLACK);
            redraw_current_screen(st);
        }
    } else if (st->mode == MODE_COUNT) {
        if (evt->x < BTN_1_X) {
            st->habit_today = (st->habit_today + 1) % 100;
            st->habit_total = (st->habit_total + 1) % 100;
            nvs_save(st);
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
            if (st->habit_today == st->habit_goal) audio_play(SND_ARRIVE);
        } else if (evt->x < BTN_2_X) {
            if (st->habit_today > 0) st->habit_today--;
            if (st->habit_total > 0) st->habit_total--;
            nvs_save(st);
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
        } else if (evt->x < BTN_3_X) {
            st->habit_goal = (st->habit_goal >= 20) ? 4 : (st->habit_goal + 2);
            nvs_save(st);
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
        } else {
            st->habit_today = 0;
            nvs_save(st);
            int nc1, nc2, nc3;
            compute_mode_cards(st, &nc1, &nc2, &nc3);
            animate_cards(st, nc1, nc2, nc3);
        }
    } else {
        /* MODE_LIVE: 3-card Live Board controls OR Wi-Fi Captive Portal controls */
        wifi_status_t ws;
        live_data_t ld;
        wifi_portal_get_status(&ws);
        live_data_get(&ld);

        if (live_board_active(st, &ws, &ld)) {
            if (evt->x < BTN_1_X) {
                step_live_board(st, 1);
            } else if (evt->x < BTN_2_X) {
                st->live_auto_cycle = !st->live_auto_cycle;
                st->live_next_cycle_us = esp_timer_get_time() + LIVE_CYCLE_US;
                audio_play(SND_CLACK);
                draw_bottom_buttons(st);
            } else if (evt->x < BTN_3_X) {
                if (st->live_board == LIVE_BOARD_AI) {
                    st->subview = SUBVIEW_AI;
                    muse_ai_mark_read();
                    audio_play(SND_CLACK);
                    draw_ai_telegram_view(st);
                } else {
                    audio_play(SND_DEPART);
                    live_data_request_sync();
                    draw_bottom_buttons(st);
                }
            } else {
                st->live_show_wifi = true;
                st->reset_confirm_until_us = 0;
                audio_play(SND_CLACK);
                redraw_current_screen(st);
            }
        } else if (ws.state == WIFI_ST_PORTAL_ACTIVE || ws.state == WIFI_ST_PORTAL_SCANNING) {
            if (evt->x < 160) {
                wifi_portal_stop_setup();
                audio_play(SND_CLACK);
                redraw_current_screen(st);
            } else {
                st->subview = SUBVIEW_MENU;
                audio_play(SND_CLACK);
                draw_mode_menu(st);
            }
        } else {
            bool can_back = (ws.state == WIFI_ST_CONNECTED || ws.state == WIFI_ST_NTP_SYNCED ||
                             ld.weather_valid || ld.fx_valid || ld.btc_valid);
            bool has_any = ws.has_credentials || ws.has_muse_key;
            if (evt->x < BTN_1_X) {
                st->live_show_wifi = true;
                st->reset_confirm_until_us = 0;
                audio_play(SND_DEPART);
                wifi_portal_start_setup();
                redraw_current_screen(st);
            } else if (evt->x < BTN_2_X) {
                st->reset_confirm_until_us = 0;
                if (ws.has_credentials) {
                    audio_play(SND_CLACK);
                    wifi_portal_reconnect();
                    redraw_current_screen(st);
                }
            } else if (evt->x < BTN_3_X) {
                if (!has_any) return;
                int64_t now_us = esp_timer_get_time();
                if (now_us < st->reset_confirm_until_us) {
                    /* Confirmed: wipe Wi-Fi & MuseAI API Key safely */
                    st->reset_confirm_until_us = 0;
                    wifi_portal_clear_credentials();
                    muse_ai_on_credentials_changed();
                    audio_play(SND_STAMP);
                    redraw_current_screen(st);
                } else {
                    /* First tap: arm 4-second SURE? confirmation */
                    st->reset_confirm_until_us = now_us + 4000000LL;
                    audio_play(SND_CLACK);
                    draw_bottom_buttons(st);
                }
            } else {
                st->reset_confirm_until_us = 0;
                audio_play(SND_CLACK);
                if (can_back) {
                    st->live_show_wifi = false;
                    st->live_next_cycle_us = esp_timer_get_time() + LIVE_CYCLE_US;
                    redraw_current_screen(st);
                } else {
                    st->subview = SUBVIEW_MENU;
                    draw_mode_menu(st);
                }
            }
        }
    }
}

static void *alloc_prefer_psram(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!p) p = heap_caps_malloc(bytes, MALLOC_CAP_DEFAULT);
    return p;
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== Solari Station Phase 4B booting on Core %d ===", xPortGetCoreID());

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    s_tx_done      = xSemaphoreCreateBinary();
    /* Offscreen buffers -> 8MB OPI PSRAM (frees ~119KB of internal SRAM for Phase 2 Wi-Fi/TLS!) */
    s_card_old_a   = alloc_prefer_psram(CARD_W * CARD_H * sizeof(uint16_t));
    s_card_new_a   = alloc_prefer_psram(CARD_W * CARD_H * sizeof(uint16_t));
    s_card_old_b   = alloc_prefer_psram(CARD_W * CARD_H * sizeof(uint16_t));
    s_card_new_b   = alloc_prefer_psram(CARD_W * CARD_H * sizeof(uint16_t));
    s_strip_native = alloc_prefer_psram(SCREEN_W * 48 * sizeof(uint16_t));

    /* SPI DMA buffers -> Internal DMA SRAM (~75KB total) */
    s_card_dma[0]  = heap_caps_malloc(CARD_W * CARD_H * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    s_card_dma[1]  = heap_caps_malloc(CARD_W * CARD_H * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    s_strip_dma    = heap_caps_malloc(SCREEN_W * 48 * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    assert(s_tx_done && s_card_old_a && s_card_new_a && s_card_old_b && s_card_new_b &&
           s_card_dma[0] && s_card_dma[1] && s_strip_native && s_strip_dma);

    init_i2c_shared();
    init_lcd_es3c28p();
    led_init();
    s_audio_ready = init_es8311_audio();
    init_touch_es3c28p();

    if (s_audio_ready) {
        s_audio_q = xQueueCreate(8, sizeof(sound_id_t));
        xTaskCreatePinnedToCore(audio_task, "audio_task", 4096, NULL, 6, NULL, 1);
        xTaskCreatePinnedToCore(mic_knock_task, "mic_knock_task", 4096, NULL, 5, NULL, 1);
    }

    /* Phase 2, 3 & 4A: Wi-Fi, SNTP, Live Data, and Meta Muse AI run on Core 0 */
    wifi_portal_init();
    live_data_init();
    muse_ai_init();

    ESP_LOGI(TAG, "MEMORY AUDIT (after Wi-Fi init): internal_dma_free=%u KB, psram_free=%u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    station_state_t st = {
        .mode = MODE_FOCUS,
        .subview = SUBVIEW_MAIN,
        .dimmed = false,
        .last_activity_us = esp_timer_get_time(),
        .preset = PRESET_FOCUS_25M,
        .pomo_running = true,
        .pomo_finished = false,
        .ms_mode = false,
        .ticket_stamped = false,
        .pomo_total_us = (int64_t)PRESET_SECONDS[PRESET_FOCUS_25M] * 1000000LL,
        .pomo_rem_us = (int64_t)PRESET_SECONDS[PRESET_FOCUS_25M] * 1000000LL,
        .pomo_last_us = esp_timer_get_time(),
        .habit_today = 0,
        .habit_goal = 8,
        .habit_total = 0,
        .live_board = LIVE_BOARD_WEATHER,
        .live_auto_cycle = true,
        .live_show_wifi = false,
        .live_next_cycle_us = esp_timer_get_time() + LIVE_CYCLE_US,
        .last_live_seq = 0,
        .last_live_fetching = false,
        .last_muse_seq = 0,
        .last_portal_sec = -1,
        .reset_confirm_until_us = 0,
        .auto_brief_date = "",
        .last_wifi_state = WIFI_ST_OFFLINE,
    };
    parse_build_time(&st);
    nvs_load(&st);

    redraw_current_screen(&st);
    vTaskDelay(pdMS_TO_TICKS(60));
    set_backlight_percent(BL_BRIGHT);
    audio_play(SND_DEPART);

    bool last_colon_bright = true;
    int64_t last_led_us = esp_timer_get_time();
    int64_t last_rec_ui_us = esp_timer_get_time();
    int64_t last_log_us = esp_timer_get_time();

    while (1) {
        input_evt_t evt;
        while (s_input_q && xQueueReceive(s_input_q, &evt, 0) == pdTRUE) {
            handle_input(&st, &evt);
        }

        int64_t now_us = esp_timer_get_time();

        /* 1. Check for fresh Taiwan SNTP time sync & Wi-Fi UI state changes */
        struct tm synced_tm;
        if (wifi_portal_consume_time_sync(&synced_tm)) {
            st.clk_sec_of_day = synced_tm.tm_hour * 3600 + synced_tm.tm_min * 60 + synced_tm.tm_sec;
            st.clk_next_sec_us = now_us + 1000000LL;
            snprintf(st.date_str, sizeof(st.date_str), "%04u-%02u-%02u",
                     (unsigned)((synced_tm.tm_year + 1900) % 10000),
                     (unsigned)((synced_tm.tm_mon + 1) % 100),
                     (unsigned)(synced_tm.tm_mday % 100));
            ESP_LOGI(TAG, "Clock synced to Taiwan time: %s %02d:%02d:%02d",
                     st.date_str, synced_tm.tm_hour, synced_tm.tm_min, synced_tm.tm_sec);
            audio_play(SND_DEPART);
            if (st.subview == SUBVIEW_MAIN && st.mode == MODE_LIVE) {
                redraw_current_screen(&st);
            }
        }
        wifi_status_t ws_now;
        wifi_portal_get_status(&ws_now);
        if (ws_now.state != st.last_wifi_state) {
            bool just_came_online = (ws_now.state == WIFI_ST_CONNECTED || ws_now.state == WIFI_ST_NTP_SYNCED) &&
                                    (st.last_wifi_state != WIFI_ST_CONNECTED && st.last_wifi_state != WIFI_ST_NTP_SYNCED);
            bool exited_portal = (st.last_wifi_state == WIFI_ST_PORTAL_ACTIVE && ws_now.state != WIFI_ST_PORTAL_ACTIVE);
            st.last_wifi_state = ws_now.state;
            if (exited_portal) {
                muse_ai_on_credentials_changed();
            }
            if (just_came_online) {
                st.live_show_wifi = false;
                st.live_next_cycle_us = now_us + LIVE_CYCLE_US;
            }
            if (st.subview == SUBVIEW_MAIN && st.mode == MODE_LIVE) {
                redraw_current_screen(&st);
            } else if (st.subview == SUBVIEW_AI) {
                draw_ai_telegram_view(&st);
            }
        }

        /* Live 1Hz countdown refresh while Secure WPA2 Captive Portal is visible */
        if (ws_now.state == WIFI_ST_PORTAL_ACTIVE && ws_now.portal_rem_sec != st.last_portal_sec) {
            st.last_portal_sec = ws_now.portal_rem_sec;
            if (st.subview == SUBVIEW_MAIN && st.mode == MODE_LIVE) {
                draw_live_preview_body(&st);
            }
        }

        /* Auto-expire 4-second two-step RESET -> SURE? button */
        if (st.reset_confirm_until_us > 0 && now_us >= st.reset_confirm_until_us) {
            st.reset_confirm_until_us = 0;
            if (st.subview == SUBVIEW_MAIN && st.mode == MODE_LIVE) {
                draw_bottom_buttons(&st);
            }
        }

        /* Protect Focus MS rapid-flip, Captive Portal, Voice REC & AI TLS from concurrent spikes */
        bool pause_net = (st.mode == MODE_FOCUS && st.pomo_running && st.ms_mode) ||
                         (ws_now.state == WIFI_ST_PORTAL_ACTIVE || ws_now.state == WIFI_ST_PORTAL_SCANNING) ||
                         s_rec_active || muse_ai_is_busy();
        live_data_set_paused(pause_net);

        /* Phase 4B Voice Recording live 8Hz VU/countdown refresh & completion handoff */
        if (s_rec_active && st.subview == SUBVIEW_AI && (now_us - last_rec_ui_us) >= 125000LL) {
            last_rec_ui_us = now_us;
            draw_ai_telegram_view(&st);
        }
        if (s_rec_ready_to_send) {
            s_rec_ready_to_send = false;
            uint8_t *wav = s_rec_wav_buf;
            uint32_t nsamp = s_rec_samples;
            s_rec_wav_buf = NULL;
            st.last_activity_us = now_us;

            if (!wav || nsamp < (REC_SAMPLE_RATE / 2)) {
                /* Anti-misfire guard: < 0.5s discarded locally (zero upload, zero quota!) */
                if (wav) { memset(wav, 0, REC_WAV_CAP); free(wav); }
                muse_ai_notify_too_short();
                audio_play(SND_CLACK);
            } else {
                size_t wav_len = 44 + (size_t)nsamp * 2;
                audio_play(SND_CLACK);
                trigger_ai_voice(&st, wav, wav_len);
            }
            if (st.subview == SUBVIEW_AI) {
                draw_ai_telegram_view(&st);
            }
        }

        /* Phase 4A Meta Muse AI completion updates & once-per-day morning auto-briefing */
        muse_status_t ms_now;
        muse_ai_get_status(&ms_now);
        if (ms_now.seq != st.last_muse_seq) {
            st.last_muse_seq = ms_now.seq;
            if (ms_now.state == MUSE_ST_OK) {
                st.last_activity_us = now_us; /* Give user full 90s to read new telegram */
                if (!st.dimmed) audio_play(SND_STAMP);
            }
            if (st.subview == SUBVIEW_AI) {
                draw_ai_telegram_view(&st);
            } else if (st.subview == SUBVIEW_MAIN && st.mode == MODE_LIVE) {
                draw_top_bar(&st);
                live_data_t ld_chk;
                live_data_get(&ld_chk);
                if (live_board_active(&st, &ws_now, &ld_chk) && st.live_board == LIVE_BOARD_AI) {
                    char n1[8], n2[8], n3[8];
                    uint16_t c1, c2, c3;
                    compute_live_cards(&st, &ld_chk, n1, n2, n3, &c1, &c2, &c3);
                    animate_live_cards(&st, n1, c1, n2, c2, n3, c3);
                }
            }
        }

        /* Once-per-day morning auto-briefing (>= 08:00 Taiwan time, only if key set & weather ready & not MS:ON) */
        if (ws_now.state == WIFI_ST_NTP_SYNCED && ws_now.has_muse_key &&
            !(st.mode == MODE_FOCUS && st.pomo_running && st.ms_mode) &&
            !muse_ai_is_busy() && ((st.clk_sec_of_day / 3600) >= 8) &&
            strcmp(st.auto_brief_date, st.date_str) != 0) {
            live_data_t ld_chk;
            live_data_get(&ld_chk);
            if (ld_chk.weather_valid) {
                strncpy(st.auto_brief_date, st.date_str, sizeof(st.auto_brief_date) - 1);
                st.auto_brief_date[sizeof(st.auto_brief_date) - 1] = '\0';
                trigger_ai_briefing(&st, false);
            }
        }

        /* Phase 3 Live Board auto-refresh & 8-second Solari carousel */
        if (st.subview == SUBVIEW_MAIN && st.mode == MODE_LIVE) {
            live_data_t ld;
            live_data_get(&ld);
            if (live_board_active(&st, &ws_now, &ld)) {
                if (ld.fetching != st.last_live_fetching) {
                    st.last_live_fetching = ld.fetching;
                    draw_bottom_buttons(&st);
                }
                if (ld.update_seq != st.last_live_seq) {
                    st.last_live_seq = ld.update_seq;
                    draw_captions(&st);
                    char n1[8], n2[8], n3[8];
                    uint16_t c1, c2, c3;
                    compute_live_cards(&st, &ld, n1, n2, n3, &c1, &c2, &c3);
                    animate_live_cards(&st, n1, c1, n2, c2, n3, c3);
                } else if (st.live_auto_cycle && now_us >= st.live_next_cycle_us) {
                    step_live_board(&st, 1);
                }
            }
        }

        /* 2. Always keep background station clock ticking accurately */
        if (now_us >= st.clk_next_sec_us) {
            st.clk_next_sec_us += 1000000LL;
            st.clk_sec_of_day = (st.clk_sec_of_day + 1) % 86400;
            if ((st.clk_sec_of_day % 3600) == 0 && !st.dimmed) {
                audio_play(SND_DEPART); /* Gentle hourly station chime */
            }
        }

        /* 2. Always keep Focus Express timer ticking in background even if viewing Clock/Count */
        if (st.pomo_running && !st.pomo_finished) {
            int64_t dt = now_us - st.pomo_last_us;
            st.pomo_last_us = now_us;
            st.pomo_rem_us -= dt;
            if (st.pomo_rem_us <= 0) {
                st.pomo_rem_us = 0;
                st.pomo_running = false;
                st.pomo_finished = true;
                if (st.preset != PRESET_BREAK_5M) {
                    st.trips_total++;
                    st.focus_mins_total += (uint32_t)(st.pomo_total_us / 60000000LL);
                    st.station_idx = (st.station_idx + 1) % ROUTE_LEN;
                    st.habit_today = (st.habit_today + 1) % 100;
                    st.habit_total = (st.habit_total + 1) % 100;
                    st.ticket_stamped = false;
                    nvs_save(&st);
                }
                if (st.dimmed) wake_from_dim(&st);
                audio_play(SND_ARRIVE);
                if (st.subview == SUBVIEW_MAIN && st.mode == MODE_FOCUS) {
                    animate_cards(&st, 0, 0, 0);
                    draw_top_bar(&st);
                    draw_bottom_buttons(&st);
                } else if (st.subview == SUBVIEW_TICKET) {
                    draw_ticket_view(&st);
                }
            }
        } else {
            st.pomo_last_us = now_us;
        }

        /* 3. Idle Auto-Dim (90s — paused during Focus running, Portal setup, Voice REC, or AI busy) */
        bool block_dim = (st.mode == MODE_FOCUS && st.pomo_running) ||
                         (ws_now.state == WIFI_ST_PORTAL_ACTIVE || ws_now.state == WIFI_ST_PORTAL_SCANNING) ||
                         s_rec_active || muse_ai_is_busy();
        if (!st.dimmed && !block_dim && (now_us - st.last_activity_us) >= IDLE_DIM_US) {
            enter_dim_mode(&st);
        }

        /* 4. Update active main view split-flap cards */
        if (st.subview == SUBVIEW_MAIN && (st.mode == MODE_CLOCK || st.mode == MODE_FOCUS)) {
            bool colon_bright = (st.mode == MODE_CLOCK)
                                    ? (((st.clk_next_sec_us - now_us) > 500000LL))
                                    : (((st.pomo_rem_us / 500000LL) % 2) == 1);
            if (colon_bright != last_colon_bright) {
                last_colon_bright = colon_bright;
                draw_separators(&st, colon_bright);
            }

            int nc1, nc2, nc3;
            compute_mode_cards(&st, &nc1, &nc2, &nc3);
            if (nc1 != st.disp_c1 || nc2 != st.disp_c2 || nc3 != st.disp_c3) {
                animate_cards(&st, nc1, nc2, nc3);
            }
        }

        /* 5. Smooth 20Hz ambient wall-glow LED */
        if (now_us - last_led_us >= 50000LL) {
            last_led_us = now_us;
            update_ambient_led(&st, now_us);
        }

        if (now_us - last_log_us >= 2000000LL) {
            last_log_us = now_us;
            ESP_LOGI(TAG, "[mode=%d dim=%d] cards=%02d:%02d:%02d | free_int=%uKB psram=%uKB",
                     (int)st.mode, (int)st.dimmed, st.disp_c1, st.disp_c2, st.disp_c3,
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
