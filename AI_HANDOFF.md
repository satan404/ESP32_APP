# AI_HANDOFF.md — Solari Station (ESP32-S3 ES3C28P) 快速接手與燒錄指南

> **用途**：供未來的 AI 助理在 10 秒內完整掌握本專案硬體、架構、環境與安全規則，並可單指令重新編譯／燒錄回開發板。  
> **使用者偏好**：繁體中文、非程式背景新手，需要互動操作時請「一次說明一步」。

---

## 1. 專案基本資訊
- **本地路徑**：`D:\My.AI.Project\ESP32-S3\solari_station`
- **GitHub 倉庫**：`https://github.com/satan404/ESP32_APP`（主分支 `main`）
- **目前完成狀態**：**Phase 1 ～ Phase 4B 全部完成並於實機驗證通過**
  - Phase 1：8MB OPI PSRAM + 4MB App 分區 + 雙核分工 + 2×2 模式選單 + 軸鎖定滑動 + 90 秒自動變暗防誤觸喚醒
  - Phase 2：手機零程式碼 Captive Portal 配網 + 台灣 SNTP (`CST-8`) 自動對時
  - Phase 3：Open-Meteo 台灣即時氣象（降雨 ≥ 50% 背面雨傘藍燈）+ USD/TWD、100 JPY/TWD、BTC/USD 翻頁看板
  - Phase 4A：安全配網升級（WPA2 隨機 8 碼 + 5 分鐘關閉 + Write-Only 金鑰表單）+ 13,804 字 16×16 繁中點陣字庫 + 復古車站 AI 電報簡報（支援 Google Gemini / Meta Muse 二選一）
  - Phase 4B：按鍵 8 秒中文語音問答（PSRAM 16kHz Mono PCM WAV + 螢幕純紅框與背面純紅燈雙重隱私提示）

---

## 2. 快速重新燒錄指令（ESP-IDF v5.4.2 / Windows）

### 本機工具路徑（純英文無空格）
- **EIM CLI**：`C:\Users\satan404\AppData\Local\Microsoft\WinGet\Packages\Espressif.EIM-CLI_Microsoft.Winget.Source_8wekyb3d8bbwe\eim.exe`
- **IDF_PATH**：`D:\Espressif\v5.4.2\esp-idf`
- **IDF_TOOLS_PATH**：`C:\Espressif\tools`
- **IDF_PYTHON_ENV_PATH**：`C:\Espressif\tools\python\v5.4.2\venv`
- **預設序列埠**：`COM3`（USB-Serial/JTAG，`VID_303A&PID_1001`）

### 方法 A：一鍵腳本（推薦）
```powershell
cd D:\My.AI.Project\ESP32-S3\solari_station
.\flash.ps1               # 編譯並燒錄到 COM3
.\flash.ps1 -Port COM4    # 指定其他 COM 埠
.\flash.ps1 -Monitor      # 燒錄完成後順便開啟序列埠監控
```

### 方法 B：單行指令（給 AI 直接呼叫）
```powershell
C:\Users\satan404\AppData\Local\Microsoft\WinGet\Packages\Espressif.EIM-CLI_Microsoft.Winget.Source_8wekyb3d8bbwe\eim.exe run 'idf.py -C D:\My.AI.Project\ESP32-S3\solari_station -p COM3 flash' v5.4.2
```

> **重要提醒**：僅燒錄 App 韌體（`idf.py flash`）**不會**清除 NVS（`0x9000`），開發板原本存的 Wi-Fi、城市、AI 金鑰、番茄鐘旅程與習慣紀錄都會完整保留。

---

## 3. 已實機驗證的硬體規格（ES3C28P — 切勿誤判成 Waveshare！）

- **開發板型號**：**ES3C28P**（ESP32-S3 QFN56 rev v0.2、16MB QSPI Flash、8MB OPI PSRAM `AP_3v3`、40MHz 晶振、無內建陀螺儀／IMU）
- **螢幕（2.8" ILI9341V SPI 20MHz，橫向 320×240）**：
  - `CS=10, DC=46, SCLK=12, MOSI=11, MISO=13, RST=-1`（共用 MCU Reset）
  - 背光 `BL=45`（LEDC PWM 5kHz 10-bit）
  - 色彩：`LCD_RGB_ELEMENT_ORDER_BGR`，`invert_color=true`
  - 橫向方向：`swap_xy(true), mirror(false, false)`
- **觸控（FT6336G / FT5x06 驅動，共用 I2C0）**：
  - `SDA=16, SCL=15, RST=18, INT=17`，I2C 位址 `0x38`
  - 橫向座標轉換：`x = p.y; y = 239 - p.x;`
- **音訊（ES8311 + FM8002E 功放，共用 I2C0 + 全雙工 I2S0 48kHz 16-bit Stereo Philips）**：
  - ES8311 I2C 位址：`0x18`
  - I2S 腳位：`MCLK=4, BCLK=5, LRCK=7, DOUT=8, DIN=6`
  - 喇叭功放致能：`GPIO 1`（**Active LOW**：`0`=開聲、`1`=靜音）
  - **關鍵暫存器**：`reg 0x14 = 0x1A`（`DMIC_ON=0`，類比麥克風 `+30dB PGA`）；寫入 `0x00=0x80` 前必先啟動 I2S MCLK。
- **背面氣氛燈**：1 顆 WS2812B 位於 `GPIO 42`（亮度限流至 1/4）。

---

## 4. 軟體架構與檔案地圖

### 雙核分工與實測記憶體基線
- **Core 0**：Wi-Fi、LwIP、WPA2 Captive Portal (`httpd` + UDP 53 DNS)、`live_data` (Weather/FX/BTC)、`muse_ai` (Gemini/Meta Muse HTTPS + 語音上傳)
- **Core 1**：`app_main` UI 渲染與翻牌動畫、`audio_task` (Prio 6, 40ms I2S DMA)、`mic_knock_task` (Prio 5, 敲桌偵測與 16kHz 錄音互斥)、`touch_task` (Prio 4)
- **實測資源餘裕**：
  - Flash：`~1.65 MB / 4 MB` App 分區（**60% 可用**；`16MB` 總容量仍有 ~11.8MB 未使用）
  - Internal DMA SRAM：請求結束後穩定剩餘 **`85 KB`**（SPI DMA 緩衝 75KB 放 Internal SRAM；離屏卡片、條狀緩衝、HTTP/WAV/Base64 全部放 PSRAM）
  - OPI PSRAM：穩定剩餘 **`8,007 KB`**

### 核心檔案清單
| 檔案 | 功能說明 |
| :--- | :--- |
| [CMakeLists.txt](CMakeLists.txt) / [main/CMakeLists.txt](main/CMakeLists.txt) | 專案建置與內嵌 `EMBED_FILES "cjk16.bin"`（零 RAM 佔用 XIP 讀取） |
| [partitions.csv](partitions.csv) | `nvs` 64KB (`0x9000`) + `factory` 4MB (`0x20000`) |
| [sdkconfig.defaults](sdkconfig.defaults) | 8MB OPI PSRAM、雙核親和性、USB-Serial/JTAG、mbedTLS PSRAM 外部配置 |
| [components/](components/) | 本地固定版驅動：`esp_lcd_ili9341`、`esp_lcd_touch`、`esp_lcd_touch_ft5x06` |
| [main/main.c](main/main.c) | UI 主迴圈、4 模式、2×2 選單、翻牌動畫、Edmondson 車票、AI 電報單、ES8311 音效、敲桌／16kHz 錄音機 |
| [main/wifi_portal.c](main/wifi_portal.c) / [.h](main/wifi_portal.h) | WPA2 隨機 8 碼 SoftAP (`SOLARI-SETUP`)、5 分鐘自動關、EDNS0 DNS 劫持、零 JS Write-Only 表單、SNTP `CST-8` |
| [main/live_data.c](main/live_data.c) / [.h](main/live_data.h) | Open-Meteo 氣象（15 分鐘）、`open.er-api.com` 匯率與 Coinbase/Binance BTC（3 分鐘）、失敗退避與離線 `STALE` |
| [main/muse_ai.c](main/muse_ai.c) / [.h](main/muse_ai.h) | Google Gemini (`gemini-3.5-flash-lite` 等 4 層備援) 與 Meta Muse (`muse-ember-1.1` + `muse-voice-transcribe-1.0`) 簡報與 8 秒語音問答 |
| [main/cjk_font.c](main/cjk_font.c) / [.h](main/cjk_font.h) | UTF-8 解碼與二分搜尋 16×16 繁中／8×16 ASCII 條狀換行渲染器 |
| [main/cjk16.bin](main/cjk16.bin) | 13,804 字 16×16 細明體繁中點陣字庫（458 KB，Big5 全集＋標點＋ASCII） |

### NVS 命名空間（持久化資料）
- `solari_st`：番茄鐘旅程數 (`trips`)、累計分鐘 (`mins`)、站點 (`stn`)、習慣 (`htoday`/`hgoal`/`htotal`)、靜音 (`muted`)
- `solari_wifi`：Wi-Fi (`ssid`/`pass`)、城市 (`city`)、AI 服務商 (`aiprov`: `GEMINI`/`MUSE`)、AI 金鑰 (`mkey`)
- `solari_ai`：當日配額日期 (`qdate`)、已用次數 (`qused`，每日硬上限 20 次)

---

## 5. 必守避坑與資安紅線（後續開發勿破壞）
1. **Windows 應用程式控制封鎖 `compote.exe`**：絕對不要在專案新增 `idf_component.yml` 依賴 IDF Component Manager；所有元件維持放在本地 `components/`。
2. **禁止並行 TLS 連線**：`muse_ai` 與 `live_data` 不可同時發起 HTTPS；番茄鐘開啟 `MS:ON` 或錄音／配網期間必須維持 `live_data_set_paused(true)`。
3. **API 金鑰與隱私紅線**：
   - 嚴禁任何 `ESP_LOG` 印出 Wi-Fi 密碼、WPA2 PIN、API Key 或 `Authorization` Header。
   - Captive Portal 必須維持 WPA2 隨機 8 碼 + `max_connection=1` + 5 分鐘自動關閉 + Write-Only 表單。
   - 錄音期間必維持「螢幕 4px 純紅框 + 背面 WS2812B 純紅恆亮」，嚴禁 Double-Knock 誤觸錄音，音檔上傳後立刻 `memset` 歸零釋放。
4. **Gemini 模型代號注意**：`gemini-2.5-flash-lite` 於 2026 已逐步下線，目前實測可用主模型為 **`gemini-3.5-flash-lite`**（含 4 層自動備援）。

---

## 6. 工作區其他參考資料夾說明（`D:\My.AI.Project\ESP32-S3\`）
- `solari_station/`：**唯一正式整合版（已推至 GitHub `ESP32_APP`）**
- `hello_esp32s3/`、`flip_clock/`、`flip_pomodoro/`、`focus_express/`：早期獨立原型（保留未動）
- `YEXU-Studio-1.3-Pets/`：唯讀硬體參考資料（內含 `裝置規格.txt` 與 ES3C28P 參考驅動，請勿修改）
