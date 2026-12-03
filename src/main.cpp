#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <time.h>
#include "driver/uart.h"
#include "driver/gpio.h"
#include "web_ui.h"

/* ==========================================================================
 * ESP32-C6-LCD-1.47 Onboard Pin Definitions
 * ========================================================================== */
#define LCD_PIN_MOSI    6
#define LCD_PIN_SCLK    7
#define LCD_PIN_CS      14
#define LCD_PIN_DC      15
#define LCD_PIN_RST     21
#define LCD_PIN_BL      22
#define SD_PIN_CS       4

#define RGB_LED_PIN     8
#define BOOT_BTN_PIN    9

/* UART1 Link to STM32F407 Console (P13 Header: PC6=TX -> GP19, PC7=RX <- GP18) */
#define STM32_UART_TX   18
#define STM32_UART_RX   19
#define STM32_UART_BAUD 921600

/* 1.47" ST7789 Panel Geometry in Landscape (320 x 172, Y-offset = 34) */
#define LCD_W           320
#define LCD_H           172
#define LCD_X_OFFSET    0
#define LCD_Y_OFFSET    34

/* ==========================================================================
 * Console Themes (matching STM32F407 UI Manager)
 * ========================================================================== */
struct CompanionTheme {
    const char *name;
    uint16_t    bg565;
    uint16_t    bar565;
    uint16_t    accent565;
    uint8_t     led_r;
    uint8_t     led_g;
    uint8_t     led_b;
};

static constexpr uint16_t RGB888_TO_565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

static const CompanionTheme kThemes[4] = {
    { "Cyber Blue",  RGB888_TO_565(0x12, 0x18, 0x26), RGB888_TO_565(0x0B, 0x0F, 0x18), RGB888_TO_565(0x00, 0xE5, 0xFF),  0, 36, 48 },
    { "Emerald",     RGB888_TO_565(0x0B, 0x1E, 0x16), RGB888_TO_565(0x06, 0x11, 0x0C), RGB888_TO_565(0x00, 0xFF, 0x66),  0, 44, 16 },
    { "Retro Amber", RGB888_TO_565(0x20, 0x16, 0x0B), RGB888_TO_565(0x12, 0x0C, 0x05), RGB888_TO_565(0xFF, 0xAE, 0x00), 48, 28,  0 },
    { "Synthwave",   RGB888_TO_565(0x1D, 0x10, 0x2A), RGB888_TO_565(0x10, 0x08, 0x18), RGB888_TO_565(0xFF, 0x40, 0xFF), 42,  6, 42 }
};

static constexpr uint16_t COL_WHITE  = 0xFFFFU;
static constexpr uint16_t COL_GRAY   = RGB888_TO_565(0x90, 0xA4, 0xAE);
static constexpr uint16_t COL_GREEN  = RGB888_TO_565(0x00, 0xFF, 0x66);
static constexpr uint16_t COL_YELLOW = RGB888_TO_565(0xFF, 0xD6, 0x00);
static constexpr uint16_t COL_CARD   = RGB888_TO_565(0x1A, 0x22, 0x34);

static SPIClass s_spi(FSPI);
static uint8_t  s_theme_idx    = 0;
static uint8_t  s_screen_idx   = 0; /* 0: Net & Link, 1: Console & Memory, 2: Clock & Weather */
static uint32_t s_boot_presses = 0;
static uint32_t s_uart_tx_cnt  = 0;
static uint32_t s_uart_rx_cnt  = 0;
static uint32_t s_uart_tx_bytes = 0;
static uint32_t s_uart_rx_bytes = 0;

static Preferences s_prefs;
static String   s_wifi_ssid        = "";
static String   s_wifi_pass        = "";
static bool     s_wifi_connecting  = false;
static uint32_t s_wifi_conn_start  = 0;
static bool     s_ntp_synced       = false;
static uint32_t s_last_ntp_sync    = 0;
static uint32_t s_last_ntp_poll    = 0;

static bool     s_stm32_online   = false;
static uint32_t s_last_stm32_rx  = 0;
static uint32_t s_stm32_heap     = 0;
static uint32_t s_stm32_min_heap = 0;
static int32_t  s_stm32_tmcu     = 0;
static int32_t  s_stm32_text     = -999;
static uint32_t s_stm32_sd_free  = 0;
static uint32_t s_stm32_sd_tot   = 0;
static char     s_stm32_app[32]  = "connecting...";

/* Weather state (Open-Meteo API) */
static bool     s_wth_valid      = false;
static bool     s_wth_req_now    = false;
static uint32_t s_last_wth_fetch = 0;
static uint32_t s_last_wth_send  = 0;
static int16_t  s_wth_t_deci     = 0;
static int16_t  s_wth_fl_deci    = 0;
static uint8_t  s_wth_hum        = 0;
static uint16_t s_wth_wind_deci  = 0;
static uint8_t  s_wth_wmo        = 0;
static int16_t  s_wth_hi[3]      = {0, 0, 0};
static int16_t  s_wth_lo[3]      = {0, 0, 0};
static uint8_t  s_wth_dwmo[3]    = {0, 0, 0};
static char     s_wth_city[24]   = "Auto";
static float    s_wth_lat        = 0.0f;
static float    s_wth_lon        = 0.0f;

static char     s_rx_line[1152];
static uint16_t s_rx_line_len    = 0;

static WebServer s_web(80);
static bool      s_mdns_started  = false;
static uint32_t  s_theme_lock_until = 0;

/* RPC synchronization state for SD File & App operations over USART6 */
static bool      s_rpc_ls_done   = false;
static bool      s_rpc_ls_ok     = false;
static String    s_rpc_ls_json   = "";

static bool      s_rpc_ack_done  = false;
static bool      s_rpc_ack_ok    = false;

static bool      s_rpc_strm_done  = false;
static bool      s_rpc_strm_ok    = false;
static uint32_t  s_rpc_strm_total = 0;

static bool      s_rpc_shot_done  = false;
static bool      s_rpc_shot_ok    = false;
static String    s_rpc_shot_path  = "";

/* SpeedTest & Dual-Screen Game HUD state */
static bool      s_spd_req_now    = false;
static uint16_t  s_spd_ping_ms    = 0;
static uint16_t  s_spd_dl_kbps    = 0;
static uint16_t  s_spd_link_x10   = 0;

static bool      s_game_hud_mode       = false;
static bool      s_game_hud_persistent = false;

/* Internet Radio HTTP -> USART6 streamer (stop-and-wait CRC-16 + ACK/NAK retransmit) */
static bool       s_radio_active       = false;
static bool       s_radio_flow_pause   = false;
static bool       s_radio_start_req    = false;
static bool       s_radio_in_flight    = false;
static bool       s_radio_nak          = false;
static uint8_t    s_radio_seq          = 0;
static char       s_radio_frame[600];
static String     s_radio_url          = "";
static WiFiClient s_radio_client;
static HTTPClient s_radio_http;
static uint32_t   s_radio_last_rx      = 0;
static uint32_t   s_radio_last_tx      = 0;
static uint32_t   s_radio_sent_ms      = 0;

/* Audio / Now-Playing telemetry from STM32 */
static uint8_t    s_aud_state          = 0; /* 0=idle, 1=playing, 2=paused */
static bool       s_aud_radio          = false;
static uint8_t    s_aud_vol            = 70;
static bool       s_aud_mute           = false;
static char       s_aud_title[44]      = "";

static bool      s_game_led_ovr        = false;
static char      s_game_lines[6][52]   = {{0}};
static bool      s_screensaver_mode = false;
static uint8_t   s_saved_screen_idx = 0U;

static bool      s_rpc_rd_done   = false;
static bool      s_rpc_rd_ok     = false;
static uint32_t  s_rpc_rd_total  = 0;
static uint16_t  s_rpc_rd_len    = 0;
static uint8_t   s_rpc_rd_buf[512];

/* ==========================================================================
 * Compact 5x7 ASCII Font (0x20..0x7E)
 * ========================================================================== */
static const uint8_t kFont5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14}, {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00}, {0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00}, {0x14,0x08,0x3E,0x08,0x14}, {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02}, {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31}, {0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00}, {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06}, {0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A}, {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41}, {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F}, {0x3F,0x40,0x38,0x40,0x3F}, {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40}, {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78},
    {0x7F,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20}, {0x38,0x44,0x44,0x48,0x7F},
    {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7E,0x09,0x01,0x02}, {0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x20,0x40,0x44,0x3D,0x00},
    {0x7F,0x10,0x28,0x44,0x00}, {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x18,0x04,0x78},
    {0x7C,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38}, {0x7C,0x14,0x14,0x14,0x08},
    {0x08,0x14,0x14,0x18,0x7C}, {0x7C,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20}, {0x3C,0x40,0x40,0x20,0x7C}, {0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C}, {0x44,0x28,0x10,0x28,0x44}, {0x0C,0x50,0x50,0x50,0x3C},
    {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00}, {0x00,0x00,0x7F,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00}, {0x10,0x08,0x08,0x10,0x08}
};

/* ==========================================================================
 * Minimal ST7789 172x320 Driver (Landscape)
 * ========================================================================== */
static void lcd_cmd(uint8_t cmd)
{
    digitalWrite(LCD_PIN_DC, LOW);
    digitalWrite(LCD_PIN_CS, LOW);
    s_spi.transfer(cmd);
    digitalWrite(LCD_PIN_CS, HIGH);
}

static void lcd_data(uint8_t data)
{
    digitalWrite(LCD_PIN_DC, HIGH);
    digitalWrite(LCD_PIN_CS, LOW);
    s_spi.transfer(data);
    digitalWrite(LCD_PIN_CS, HIGH);
}

static void lcd_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    x0 += LCD_X_OFFSET;
    x1 += LCD_X_OFFSET;
    y0 += LCD_Y_OFFSET;
    y1 += LCD_Y_OFFSET;

    lcd_cmd(0x2A); /* CASET */
    digitalWrite(LCD_PIN_DC, HIGH);
    digitalWrite(LCD_PIN_CS, LOW);
    uint8_t caset[4] = { (uint8_t)(x0 >> 8), (uint8_t)(x0 & 0xFF), (uint8_t)(x1 >> 8), (uint8_t)(x1 & 0xFF) };
    s_spi.writeBytes(caset, 4);
    digitalWrite(LCD_PIN_CS, HIGH);

    lcd_cmd(0x2B); /* RASET */
    digitalWrite(LCD_PIN_DC, HIGH);
    digitalWrite(LCD_PIN_CS, LOW);
    uint8_t raset[4] = { (uint8_t)(y0 >> 8), (uint8_t)(y0 & 0xFF), (uint8_t)(y1 >> 8), (uint8_t)(y1 & 0xFF) };
    s_spi.writeBytes(raset, 4);
    digitalWrite(LCD_PIN_CS, HIGH);

    lcd_cmd(0x2C); /* RAMWR */
}

static void lcd_fill_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_W) w = LCD_W - x;
    if (y + h > LCD_H) h = LCD_H - y;
    if (w <= 0 || h <= 0) return;

    lcd_set_window((uint16_t)x, (uint16_t)y, (uint16_t)(x + w - 1), (uint16_t)(y + h - 1));

    uint8_t line_buf[LCD_W * 2];
    uint8_t hi = (uint8_t)(color >> 8);
    uint8_t lo = (uint8_t)(color & 0xFF);
    for (int16_t i = 0; i < w; i++)
    {
        line_buf[i * 2]     = hi;
        line_buf[i * 2 + 1] = lo;
    }

    digitalWrite(LCD_PIN_DC, HIGH);
    digitalWrite(LCD_PIN_CS, LOW);
    for (int16_t row = 0; row < h; row++)
    {
        s_spi.writeBytes(line_buf, (uint32_t)(w * 2));
    }
    digitalWrite(LCD_PIN_CS, HIGH);
}

static void lcd_draw_char(int16_t x, int16_t y, char c, uint16_t fg, uint16_t bg, uint8_t scale)
{
    if (c < 0x20 || c > 0x7E) c = '?';
    const uint8_t *glyph = kFont5x7[c - 0x20];
    uint16_t w = 6U * scale;
    uint16_t h = 8U * scale;
    if (x < 0 || y < 0 || (x + w) > LCD_W || (y + h) > LCD_H) return;

    uint8_t buf[6 * 3 * 8 * 3 * 2];
    if (scale > 3U) scale = 3U;

    uint8_t fg_hi = (uint8_t)(fg >> 8), fg_lo = (uint8_t)(fg & 0xFF);
    uint8_t bg_hi = (uint8_t)(bg >> 8), bg_lo = (uint8_t)(bg & 0xFF);

    uint32_t idx = 0;
    for (uint8_t row = 0; row < 8U; row++)
    {
        for (uint8_t sr = 0; sr < scale; sr++)
        {
            for (uint8_t col = 0; col < 6U; col++)
            {
                bool on = (col < 5U && row < 7U) && ((glyph[col] >> row) & 0x01U);
                for (uint8_t sc = 0; sc < scale; sc++)
                {
                    buf[idx++] = on ? fg_hi : bg_hi;
                    buf[idx++] = on ? fg_lo : bg_lo;
                }
            }
        }
    }

    lcd_set_window((uint16_t)x, (uint16_t)y, (uint16_t)(x + w - 1U), (uint16_t)(y + h - 1U));
    digitalWrite(LCD_PIN_DC, HIGH);
    digitalWrite(LCD_PIN_CS, LOW);
    s_spi.writeBytes(buf, idx);
    digitalWrite(LCD_PIN_CS, HIGH);
}

static void lcd_draw_text(int16_t x, int16_t y, const char *str, uint16_t fg, uint16_t bg, uint8_t scale)
{
    while (*str)
    {
        lcd_draw_char(x, y, *str++, fg, bg, scale);
        x += (int16_t)(6 * scale);
    }
}

static void lcd_init(void)
{
    pinMode(SD_PIN_CS, OUTPUT);
    digitalWrite(SD_PIN_CS, HIGH);

    pinMode(LCD_PIN_CS, OUTPUT);
    pinMode(LCD_PIN_DC, OUTPUT);
    pinMode(LCD_PIN_RST, OUTPUT);
    pinMode(LCD_PIN_BL, OUTPUT);
    digitalWrite(LCD_PIN_CS, HIGH);
    digitalWrite(LCD_PIN_BL, LOW);

    s_spi.begin(LCD_PIN_SCLK, -1, LCD_PIN_MOSI, LCD_PIN_CS);
    s_spi.setFrequency(40000000);

    digitalWrite(LCD_PIN_RST, LOW);
    delay(20);
    digitalWrite(LCD_PIN_RST, HIGH);
    delay(120);

    lcd_cmd(0x11); /* SLPOUT */
    delay(120);

    lcd_cmd(0x36); /* MADCTL: Landscape (MV | MX) */
    lcd_data(0x60);

    lcd_cmd(0x3A); /* COLMOD: 16-bit RGB565 */
    lcd_data(0x05);

    lcd_cmd(0x21); /* INVON (IPS ST7789 requires inversion on) */
    lcd_cmd(0x29); /* DISPON */
    delay(20);

    analogWrite(LCD_PIN_BL, 255);
}

/* ==========================================================================
 * Dashboard Rendering (3 Screens switched via BOOT button)
 *   Screen 0 [1/3]: Wi-Fi Network, UART4 Link Activity & ESP32-C6 Memory
 *   Screen 1 [2/3]: STM32F407 Console Telemetry & Memory Layout
 *   Screen 2 [3/3]: Live Clock, Calendar Date & Open-Meteo Weather
 * ========================================================================== */
static const char *wmo_short_desc(uint8_t wmo)
{
    if (wmo == 0U) return "Clear Sky";
    if (wmo == 1U) return "Mainly Clear";
    if (wmo == 2U) return "Partly Cloudy";
    if (wmo == 3U) return "Overcast";
    if (wmo == 45U || wmo == 48U) return "Foggy";
    if (wmo >= 51U && wmo <= 57U) return "Drizzle";
    if (wmo >= 61U && wmo <= 67U) return "Rain";
    if (wmo >= 71U && wmo <= 77U) return "Snow";
    if (wmo >= 80U && wmo <= 82U) return "Rain Showers";
    if (wmo >= 85U && wmo <= 86U) return "Snow Showers";
    if (wmo >= 95U) return "Thunderstorm";
    return "Cloudy";
}

static void render_game_hud_screen(void)
{
    const CompanionTheme &thm = kThemes[s_theme_idx];
    char hdr[48];
    snprintf(hdr, sizeof(hdr), "GAME HUD: %-20s", s_stm32_app);
    lcd_draw_text(8, 5, hdr, thm.accent565, thm.bar565, 2);

    static const uint16_t kLineColors[6] = {
        RGB888_TO_565(0x00, 0xE5, 0xFF),
        COL_YELLOW,
        COL_GREEN,
        COL_WHITE,
        COL_WHITE,
        COL_GRAY
    };

    for (uint8_t i = 0; i < 6U; i++)
    {
        char padded[52];
        snprintf(padded, sizeof(padded), "%-48.48s", s_game_lines[i]);
        lcd_draw_text(16, (int16_t)(34 + i * 21), padded, kLineColors[i], COL_CARD, 1);
    }
}

static void draw_static_ui(void)
{
    const CompanionTheme &thm = kThemes[s_theme_idx];

    lcd_fill_rect(0, 0, LCD_W, LCD_H, thm.bg565);

    /* Top Header Bar */
    lcd_fill_rect(0, 0, LCD_W, 24, thm.bar565);
    lcd_fill_rect(0, 24, LCD_W, 2, thm.accent565);

    if (s_game_hud_mode)
    {
        lcd_fill_rect(8, 30, 304, 136, COL_CARD);
        lcd_fill_rect(8, 30, 3, 136, thm.accent565);
        render_game_hud_screen();
        if (!s_game_led_ovr)
        {
            rgbLedWrite(RGB_LED_PIN, thm.led_g, thm.led_r, thm.led_b);
        }
        return;
    }

    static const char * const kScreenTitles[3] = {
        "1/3 ESP32 NET & LINK",
        "2/3 STM32 CONSOLE",
        "3/3 WEATHER & CLOCK"
    };
    lcd_draw_text(8, 5, s_screensaver_mode ? "STANDBY WEATHER" : kScreenTitles[s_screen_idx % 3U],
                  thm.accent565, thm.bar565, 2);

    /* Info Cards */
    lcd_fill_rect(8, 30, 304, 58, COL_CARD);
    lcd_fill_rect(8, 30, 3, 58, thm.accent565);

    lcd_fill_rect(8, 92, 304, 74, COL_CARD);
    lcd_fill_rect(8, 92, 3, 74, s_stm32_online ? COL_GREEN : RGB888_TO_565(0xC6, 0x28, 0x28));

    /* Onboard addressable LED on ESP32-C6-LCD-1.47 uses GRB byte order */
    if (!s_game_led_ovr)
    {
        rgbLedWrite(RGB_LED_PIN, thm.led_g, thm.led_r, thm.led_b);
    }
}

static void render_screen_esp32_net(void)
{
    char line[64];
    if (WiFi.status() == WL_CONNECTED)
    {
        snprintf(line, sizeof(line), "WiFi:  [OK] %-15s (%ddBm)  ", s_wifi_ssid.c_str(), (int)WiFi.RSSI());
        lcd_draw_text(18, 36, line, COL_GREEN, COL_CARD, 1);

        snprintf(line, sizeof(line), "IPv4:  %-15s Ch:%-2d        ",
                 WiFi.localIP().toString().c_str(), (int)WiFi.channel());
        lcd_draw_text(18, 52, line, COL_YELLOW, COL_CARD, 1);

        lcd_draw_text(18, 68, "Web:   http://stm32-console.local   ", RGB888_TO_565(0x00, 0xE5, 0xFF), COL_CARD, 1);
    }
    else if (s_wifi_connecting)
    {
        snprintf(line, sizeof(line), "WiFi:  [CONNECTING...] %-14s", s_wifi_ssid.c_str());
        lcd_draw_text(18, 36, line, RGB888_TO_565(0x00, 0xE5, 0xFF), COL_CARD, 1);
        lcd_draw_text(18, 52, "IPv4:  Waiting DHCP...              ", COL_GRAY, COL_CARD, 1);
        snprintf(line, sizeof(line), "MAC:   %-17s [BOOT:Page]", WiFi.macAddress().c_str());
        lcd_draw_text(18, 68, line, COL_WHITE, COL_CARD, 1);
    }
    else
    {
        snprintf(line, sizeof(line), "WiFi:  [OFFLINE] %-20s",
                 s_wifi_ssid.length() > 0 ? s_wifi_ssid.c_str() : "Not configured");
        lcd_draw_text(18, 36, line, RGB888_TO_565(0xFF, 0x8A, 0x80), COL_CARD, 1);
        lcd_draw_text(18, 52, "IPv4:  0.0.0.0                      ", COL_GRAY, COL_CARD, 1);
        snprintf(line, sizeof(line), "MAC:   %-17s [BOOT:Page]", WiFi.macAddress().c_str());
        lcd_draw_text(18, 68, line, COL_WHITE, COL_CARD, 1);
    }

    /* Bottom Card: USART6 Link Activity & ESP32-C6 Memory Breakdown */
    snprintf(line, sizeof(line), "Link:  %-8s | 921600 8N1 PC6/PC7",
             s_stm32_online ? "ONLINE" : "WAITING");
    lcd_draw_text(18, 98, line, s_stm32_online ? COL_GREEN : RGB888_TO_565(0xFF, 0x8A, 0x80), COL_CARD, 1);

    snprintf(line, sizeof(line), "UART:  TX:%lu (%luKB) RX:%lu (%luKB)   ",
             (unsigned long)s_uart_tx_cnt, (unsigned long)(s_uart_tx_bytes / 1024UL),
             (unsigned long)s_uart_rx_cnt, (unsigned long)(s_uart_rx_bytes / 1024UL));
    lcd_draw_text(18, 114, line, COL_YELLOW, COL_CARD, 1);

    uint32_t esp_free_kb  = ESP.getFreeHeap() / 1024UL;
    uint32_t esp_total_kb = ESP.getHeapSize() / 1024UL;
    uint32_t esp_min_kb   = ESP.getMinFreeHeap() / 1024UL;
    snprintf(line, sizeof(line), "C6 RAM:%lu/%lu KB Free (Min:%lu KB)   ",
             (unsigned long)esp_free_kb, (unsigned long)esp_total_kb, (unsigned long)esp_min_kb);
    lcd_draw_text(18, 130, line, COL_WHITE, COL_CARD, 1);

    uint32_t up_s = millis() / 1000UL;
    snprintf(line, sizeof(line), "C6 CPU:%lu MHz | Up: %02lu:%02lu:%02lu       ",
             (unsigned long)ESP.getCpuFreqMHz(),
             (unsigned long)(up_s / 3600UL), (unsigned long)((up_s / 60UL) % 60UL), (unsigned long)(up_s % 60UL));
    lcd_draw_text(18, 146, line, COL_GRAY, COL_CARD, 1);
}

static void render_screen_stm32_console(void)
{
    char line[64];
    const CompanionTheme &thm = kThemes[s_theme_idx];

    if (s_stm32_online)
    {
        snprintf(line, sizeof(line), "State: [ONLINE]  App: %-14s", s_stm32_app);
        lcd_draw_text(18, 36, line, COL_GREEN, COL_CARD, 1);

        char ext_buf[16];
        if (s_stm32_text > -900)
        {
            snprintf(ext_buf, sizeof(ext_buf), "%s%ld.%ld C",
                     (s_stm32_text < 0) ? "-" : "+",
                     (long)(abs(s_stm32_text) / 10), (long)(abs(s_stm32_text) % 10));
        }
        else
        {
            snprintf(ext_buf, sizeof(ext_buf), "N/A");
        }

        snprintf(line, sizeof(line), "MCU:   %ld.%ld C   | Room DS18B20: %-8s",
                 (long)(s_stm32_tmcu / 10), (long)(abs(s_stm32_tmcu) % 10), ext_buf);
        lcd_draw_text(18, 52, line, COL_YELLOW, COL_CARD, 1);

        if (s_aud_state != 0 && s_aud_title[0] != '\0')
        {
            const char *tag = (s_aud_state == 2) ? "[PAU]" : (s_aud_radio ? "[RAD]" : "[MUS]");
            if (s_aud_mute)
            {
                snprintf(line, sizeof(line), "%s %-22.22s [MUTE]", tag, s_aud_title);
            }
            else
            {
                snprintf(line, sizeof(line), "%s %-22.22s %3u%%  ", tag, s_aud_title, (unsigned int)s_aud_vol);
            }
            lcd_draw_text(18, 68, line, s_aud_radio ? COL_GREEN : RGB888_TO_565(0xFF, 0x40, 0xFF), COL_CARD, 1);
        }
        else
        {
            snprintf(line, sizeof(line), "Theme: %-12s | 168 MHz F407  ", thm.name);
            lcd_draw_text(18, 68, line, COL_WHITE, COL_CARD, 1);
        }
    }
    else
    {
        lcd_draw_text(18, 36, "State: [WAITING STM32 LINK...]      ", RGB888_TO_565(0xFF, 0x8A, 0x80), COL_CARD, 1);
        lcd_draw_text(18, 52, "Check UART6: PC6->GP19, PC7<-GP18   ", COL_WHITE, COL_CARD, 1);
        lcd_draw_text(18, 68, "Press BOOT button for next screen   ", COL_GRAY, COL_CARD, 1);
    }

    /* Bottom Card: STM32 Memory Architecture */
    snprintf(line, sizeof(line), "RTOS Heap: %3lu /  95 KB (Min:%3lu KB)",
             (unsigned long)s_stm32_heap,
             (unsigned long)((s_stm32_min_heap > 0) ? s_stm32_min_heap : s_stm32_heap));
    lcd_draw_text(18, 98, line, COL_GREEN, COL_CARD, 1);

    lcd_draw_text(18, 114, "Int SRAM:  128 KB (OS:64K App:64K)  ", COL_WHITE, COL_CARD, 1);
    lcd_draw_text(18, 130, "CCM RAM:   64 KB  (Zero-Wait D-Bus) ", COL_WHITE, COL_CARD, 1);
    lcd_draw_text(18, 146, "Ext SRAM:  1024 KB (LVGL:128K+512K) ", COL_YELLOW, COL_CARD, 1);
}

static void render_screen_weather_clock(void)
{
    char line[64];
    time_t now = time(nullptr);
    struct tm ti;
    localtime_r(&now, &ti);

    if (ti.tm_year >= (2024 - 1900))
    {
        static const char * const kWd[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char * const kMo[12] = {
            "Jan", "Feb", "Mar", "Apr", "May", "Jun",
            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
        };
        char clk[16];
        snprintf(clk, sizeof(clk), "%02d:%02d:%02d", ti.tm_hour, ti.tm_min, ti.tm_sec);
        lcd_draw_text(18, 36, clk, COL_GREEN, COL_CARD, 2);

        snprintf(line, sizeof(line), "%s, %02d %s %04d",
                 kWd[ti.tm_wday % 7], ti.tm_mday, kMo[ti.tm_mon % 12], ti.tm_year + 1900);
        lcd_draw_text(132, 36, line, COL_WHITE, COL_CARD, 1);
        lcd_draw_text(132, 52, "NTP: Synchronized   ", COL_YELLOW, COL_CARD, 1);
    }
    else
    {
        lcd_draw_text(18, 36, "--:--:--", COL_GRAY, COL_CARD, 2);
        lcd_draw_text(132, 36, "Waiting NTP Sync... ", COL_GRAY, COL_CARD, 1);
        lcd_draw_text(132, 52, "Connect Wi-Fi AP    ", COL_WHITE, COL_CARD, 1);
    }

    char room_buf[36];
    if (s_stm32_online && s_stm32_text > -900)
    {
        snprintf(room_buf, sizeof(room_buf), "In-Room (DS18B20): %s%ld.%ld C      ",
                 (s_stm32_text < 0) ? "-" : "+",
                 (long)(abs(s_stm32_text) / 10), (long)(abs(s_stm32_text) % 10));
    }
    else
    {
        snprintf(room_buf, sizeof(room_buf), "In-Room (DS18B20): N/A          ");
    }
    lcd_draw_text(18, 68, room_buf, COL_WHITE, COL_CARD, 1);

    /* Bottom Card: Outdoor Open-Meteo Weather & 3-Day Forecast */
    if (s_wth_valid)
    {
        snprintf(line, sizeof(line), "%-14s | %-18s", s_wth_city, wmo_short_desc(s_wth_wmo));
        lcd_draw_text(18, 98, line, RGB888_TO_565(0x00, 0xE5, 0xFF), COL_CARD, 1);

        snprintf(line, sizeof(line), "Outdoor: %s%d.%d C (Feels %s%d.%d C)    ",
                 (s_wth_t_deci < 0) ? "-" : "+", abs(s_wth_t_deci) / 10, abs(s_wth_t_deci) % 10,
                 (s_wth_fl_deci < 0) ? "-" : "+", abs(s_wth_fl_deci) / 10, abs(s_wth_fl_deci) % 10);
        lcd_draw_text(18, 114, line, COL_YELLOW, COL_CARD, 1);

        snprintf(line, sizeof(line), "Humidity: %u%%    | Wind: %u.%u km/h   ",
                 (unsigned int)s_wth_hum,
                 (unsigned int)(s_wth_wind_deci / 10U), (unsigned int)(s_wth_wind_deci % 10U));
        lcd_draw_text(18, 130, line, COL_WHITE, COL_CARD, 1);

        if (s_aud_state != 0 && s_aud_title[0] != '\0')
        {
            const char *tag = (s_aud_state == 2) ? "PAU:" : (s_aud_radio ? "RAD:" : "NOW:");
            snprintf(line, sizeof(line), "%s %-24.24s %3u%% ", tag, s_aud_title, (unsigned int)s_aud_vol);
            lcd_draw_text(18, 146, line, s_aud_radio ? COL_GREEN : RGB888_TO_565(0xFF, 0x40, 0xFF), COL_CARD, 1);
        }
        else
        {
            snprintf(line, sizeof(line), "3-Day: T:%s%d/%s%d  Tm:%s%d/%s%d  D3:%s%d/%s%d  ",
                     (s_wth_hi[0] < 0) ? "-" : "+", abs(s_wth_hi[0]) / 10,
                     (s_wth_lo[0] < 0) ? "-" : "+", abs(s_wth_lo[0]) / 10,
                     (s_wth_hi[1] < 0) ? "-" : "+", abs(s_wth_hi[1]) / 10,
                     (s_wth_lo[1] < 0) ? "-" : "+", abs(s_wth_lo[1]) / 10,
                     (s_wth_hi[2] < 0) ? "-" : "+", abs(s_wth_hi[2]) / 10,
                     (s_wth_lo[2] < 0) ? "-" : "+", abs(s_wth_lo[2]) / 10);
            lcd_draw_text(18, 146, line, COL_GRAY, COL_CARD, 1);
        }
    }
    else
    {
        lcd_draw_text(18, 98,  "Open-Meteo Weather:                 ", RGB888_TO_565(0x00, 0xE5, 0xFF), COL_CARD, 1);
        lcd_draw_text(18, 114, (WiFi.status() == WL_CONNECTED)
                               ? "Fetching outdoor forecast...        "
                               : "Wi-Fi offline (no internet data)    ", COL_YELLOW, COL_CARD, 1);
        lcd_draw_text(18, 130, "Connect Wi-Fi in Console Settings   ", COL_GRAY, COL_CARD, 1);
        lcd_draw_text(18, 146, "Press BOOT button to switch page    ", COL_WHITE, COL_CARD, 1);
    }
}

static void update_dynamic_ui(void)
{
    bool was_online = s_stm32_online;
    s_stm32_online = (millis() - s_last_stm32_rx) < 5000U;

    if (s_game_hud_mode)
    {
        render_game_hud_screen();
        return;
    }

    if (was_online != s_stm32_online)
    {
        draw_static_ui();
    }

    switch (s_screen_idx % 3U)
    {
        case 0:
            render_screen_esp32_net();
            break;
        case 1:
            render_screen_stm32_console();
            break;
        case 2:
        default:
            render_screen_weather_clock();
            break;
    }
}

static void stm32_uart_send(const char *str);

static bool parse_json_float_after(const char *src, const char *key, float *out)
{
    if (src == NULL || key == NULL || out == NULL) return false;
    const char *p = strstr(src, key);
    if (p == NULL) return false;
    p += strlen(key);
    while (*p == ' ' || *p == ':' || *p == '"') p++;
    *out = strtof(p, NULL);
    return true;
}

static bool parse_json_float_array3(const char *src, const char *key, float out[3])
{
    if (src == NULL || key == NULL) return false;
    const char *p = strstr(src, key);
    if (p == NULL) return false;
    p = strchr(p, '[');
    if (p == NULL) return false;
    p++;
    for (int i = 0; i < 3; i++)
    {
        while (*p == ' ' || *p == ',') p++;
        char *endp = NULL;
        out[i] = strtof(p, &endp);
        if (endp == p) return false;
        p = endp;
    }
    return true;
}

static void send_weather_to_stm32(void)
{
    if (!s_wth_valid) return;
    char wbuf[128];
    snprintf(wbuf, sizeof(wbuf),
             "ESP32:WTH,OK=1,T=%d,FL=%d,HUM=%u,WND=%u,WMO=%u,HI=%d/%d/%d,LO=%d/%d/%d,DW=%u/%u/%u,CITY=%.20s\n",
             (int)s_wth_t_deci, (int)s_wth_fl_deci,
             (unsigned int)s_wth_hum, (unsigned int)s_wth_wind_deci, (unsigned int)s_wth_wmo,
             (int)s_wth_hi[0], (int)s_wth_hi[1], (int)s_wth_hi[2],
             (int)s_wth_lo[0], (int)s_wth_lo[1], (int)s_wth_lo[2],
             (unsigned int)s_wth_dwmo[0], (unsigned int)s_wth_dwmo[1], (unsigned int)s_wth_dwmo[2],
             s_wth_city);
    stm32_uart_send(wbuf);
    s_uart_tx_cnt++;
    s_last_wth_send = millis();
}

static uint16_t radio_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;
    for (size_t i = 0; i < len; i++)
    {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (uint8_t b = 0; b < 8U; b++)
        {
            crc = ((crc & 0x8000U) != 0U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void radio_stop_stream(bool notify_err, const char *err_msg)
{
    s_radio_http.end();
    s_radio_client.stop();
    s_radio_active     = false;
    s_radio_flow_pause = false;
    s_radio_in_flight  = false;
    s_radio_nak        = false;
    if (notify_err)
    {
        char msg[80];
        snprintf(msg, sizeof(msg), "ESP32:RAD_ST,3,%s\n", (err_msg != NULL) ? err_msg : "Error");
        stm32_uart_send(msg);
        s_uart_tx_cnt++;
    }
}

static void radio_connect_now(void)
{
    radio_stop_stream(false, NULL);
    if (WiFi.status() != WL_CONNECTED)
    {
        radio_stop_stream(true, "Wi-Fi offline");
        return;
    }
    stm32_uart_send("ESP32:RAD_ST,1,Connecting...\n");
    s_uart_tx_cnt++;

    s_radio_http.setReuse(false);
    s_radio_http.setTimeout(5000);
    s_radio_http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    s_radio_http.setUserAgent("WinampMPEG/5.0");

    if (!s_radio_http.begin(s_radio_client, s_radio_url))
    {
        radio_stop_stream(true, "Bad URL");
        return;
    }
    int code = s_radio_http.GET();
    if (code != HTTP_CODE_OK)
    {
        char err[32];
        snprintf(err, sizeof(err), "HTTP %d", code);
        radio_stop_stream(true, err);
        return;
    }

    s_radio_active     = true;
    s_radio_flow_pause = false;
    s_radio_in_flight  = false;
    s_radio_nak        = false;
    s_radio_seq        = 0;
    s_radio_last_rx    = millis();
    s_radio_last_tx    = 0;
    stm32_uart_send("ESP32:RAD_ST,2,Live stream\n");
    s_uart_tx_cnt++;
    Serial.printf("[RADIO] Connected: %s\r\n", s_radio_url.c_str());
}

static void radio_poll_stream(void)
{
    if (!s_radio_active)
    {
        return;
    }
    WiFiClient *stream = s_radio_http.getStreamPtr();
    if (stream == NULL)
    {
        radio_stop_stream(true, "No stream");
        return;
    }
    if (s_radio_in_flight)
    {
        if (s_radio_nak || (millis() - s_radio_sent_ms) >= 35U)
        {
            s_radio_nak     = false;
            s_radio_sent_ms = millis();
            stm32_uart_send(s_radio_frame);
            s_uart_tx_cnt++;
        }
        return;
    }
    if (s_radio_flow_pause)
    {
        if (!stream->connected() && stream->available() == 0)
        {
            radio_stop_stream(true, "Disconnected");
        }
        return;
    }
    uint32_t since_tx = millis() - s_radio_last_tx;
    int avail = stream->available();
    if (avail > 0 && (avail >= 384 || since_tx >= 20U))
    {
        uint8_t raw[384];
        size_t to_read = (avail > (int)sizeof(raw)) ? sizeof(raw) : (size_t)avail;
        int got = stream->readBytes(raw, to_read);
        if (got > 0)
        {
            s_radio_last_rx = millis();
            s_radio_last_tx = millis();
            uint16_t crc = radio_crc16(raw, (size_t)got);
            static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            int hdr = snprintf(s_radio_frame, sizeof(s_radio_frame), "ESP32:RAD_B64,%02X,%04X,",
                               (unsigned int)s_radio_seq, (unsigned int)crc);
            size_t out = (size_t)hdr;
            int i = 0;
            while (i < got)
            {
                int rem = got - i;
                uint32_t a = raw[i++];
                uint32_t b = (rem > 1) ? raw[i++] : 0U;
                uint32_t c = (rem > 2) ? raw[i++] : 0U;
                uint32_t tri = (a << 16) | (b << 8) | c;
                s_radio_frame[out++] = b64[(tri >> 18) & 0x3FU];
                s_radio_frame[out++] = b64[(tri >> 12) & 0x3FU];
                s_radio_frame[out++] = (rem > 1) ? b64[(tri >> 6) & 0x3FU] : '=';
                s_radio_frame[out++] = (rem > 2) ? b64[tri & 0x3FU] : '=';
            }
            s_radio_frame[out++] = '\n';
            s_radio_frame[out]   = '\0';
            s_radio_in_flight    = true;
            s_radio_nak          = false;
            s_radio_sent_ms      = millis();
            stm32_uart_send(s_radio_frame);
            s_uart_tx_cnt++;
        }
    }
    else if (!stream->connected())
    {
        radio_stop_stream(true, "Stream closed");
    }
    else if ((millis() - s_radio_last_rx) > 8000U)
    {
        radio_stop_stream(true, "Stream timeout");
    }
}

static void fetch_weather_now(void)
{
    if (WiFi.status() != WL_CONNECTED) return;

    HTTPClient http;
    http.setTimeout(3500);

    /* 1. Auto-detect city & coordinates via ip-api.com if not resolved yet */
    if (s_wth_lat == 0.0f && s_wth_lon == 0.0f)
    {
        if (http.begin("http://ip-api.com/json/?fields=status,city,lat,lon"))
        {
            int code = http.GET();
            if (code == 200)
            {
                String geo = http.getString();
                const char *g = geo.c_str();
                float lat = 0.0f, lon = 0.0f;
                if (parse_json_float_after(g, "\"lat\"", &lat) &&
                    parse_json_float_after(g, "\"lon\"", &lon))
                {
                    s_wth_lat = lat;
                    s_wth_lon = lon;
                }
                const char *cp = strstr(g, "\"city\":\"");
                if (cp != NULL)
                {
                    cp += 8;
                    size_t out_i = 0;
                    while (*cp != '\0' && *cp != '"' && out_i + 1 < sizeof(s_wth_city))
                    {
                        uint8_t c0 = (uint8_t)cp[0];
                        uint8_t c1 = (uint8_t)cp[1];
                        if (c0 == 0xC8 && (c1 == 0x9A || c1 == 0x9B)) { s_wth_city[out_i++] = 't'; cp += 2; }
                        else if (c0 == 0xC8 && (c1 == 0x98 || c1 == 0x99)) { s_wth_city[out_i++] = 's'; cp += 2; }
                        else if (c0 == 0xC4 && (c1 == 0x82 || c1 == 0x83)) { s_wth_city[out_i++] = 'a'; cp += 2; }
                        else if (c0 == 0xC3 && (c1 == 0xA2 || c1 == 0x82)) { s_wth_city[out_i++] = 'a'; cp += 2; }
                        else if (c0 == 0xC3 && (c1 == 0xAE || c1 == 0x8E)) { s_wth_city[out_i++] = 'i'; cp += 2; }
                        else if (c0 == 0xC5 && (c1 == 0xA2 || c1 == 0xA3)) { s_wth_city[out_i++] = 't'; cp += 2; }
                        else if (c0 == 0xC5 && (c1 == 0x9E || c1 == 0x9F)) { s_wth_city[out_i++] = 's'; cp += 2; }
                        else if (c0 >= 0x20 && c0 <= 0x7E) { s_wth_city[out_i++] = (char)c0; cp++; }
                        else { cp++; }
                    }
                    if (out_i > 0)
                    {
                        s_wth_city[out_i] = '\0';
                    }
                }
            }
            http.end();
        }
        /* Fallback to Kyiv if geolocation service is unreachable */
        if (s_wth_lat == 0.0f && s_wth_lon == 0.0f)
        {
            s_wth_lat = 50.45f;
            s_wth_lon = 30.52f;
            strncpy(s_wth_city, "Kyiv", sizeof(s_wth_city) - 1);
        }
    }

    /* 2. Query Open-Meteo current weather + 3-day forecast */
    char url[256];
    snprintf(url, sizeof(url),
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=3",
             s_wth_lat, s_wth_lon);

    if (http.begin(url))
    {
        int code = http.GET();
        if (code == 200)
        {
            String body = http.getString();
            const char *b = body.c_str();
            const char *cur_sec = strstr(b, "\"current\":{");
            const char *day_sec = strstr(b, "\"daily\":{");

            if (cur_sec != NULL)
            {
                float t = 0.0f, fl = 0.0f, hum = 0.0f, wmo = 0.0f, wnd = 0.0f;
                (void)parse_json_float_after(cur_sec, "\"temperature_2m\"", &t);
                (void)parse_json_float_after(cur_sec, "\"apparent_temperature\"", &fl);
                (void)parse_json_float_after(cur_sec, "\"relative_humidity_2m\"", &hum);
                (void)parse_json_float_after(cur_sec, "\"weather_code\"", &wmo);
                (void)parse_json_float_after(cur_sec, "\"wind_speed_10m\"", &wnd);

                s_wth_t_deci    = (int16_t)lroundf(t * 10.0f);
                s_wth_fl_deci   = (int16_t)lroundf(fl * 10.0f);
                s_wth_hum       = (uint8_t)constrain((int)lroundf(hum), 0, 100);
                s_wth_wmo       = (uint8_t)constrain((int)lroundf(wmo), 0, 99);
                s_wth_wind_deci = (uint16_t)constrain((int)lroundf(wnd * 10.0f), 0, 9999);
                s_wth_valid     = true;
            }

            if (day_sec != NULL)
            {
                float d_wmo[3] = {0}, d_hi[3] = {0}, d_lo[3] = {0};
                if (parse_json_float_array3(day_sec, "\"weather_code\"", d_wmo))
                {
                    for (int i = 0; i < 3; i++) s_wth_dwmo[i] = (uint8_t)constrain((int)lroundf(d_wmo[i]), 0, 99);
                }
                if (parse_json_float_array3(day_sec, "\"temperature_2m_max\"", d_hi))
                {
                    for (int i = 0; i < 3; i++) s_wth_hi[i] = (int16_t)lroundf(d_hi[i] * 10.0f);
                }
                if (parse_json_float_array3(day_sec, "\"temperature_2m_min\"", d_lo))
                {
                    for (int i = 0; i < 3; i++) s_wth_lo[i] = (int16_t)lroundf(d_lo[i] * 10.0f);
                }
            }

            if (s_wth_valid)
            {
                s_last_wth_fetch = millis();
                Serial.printf("[WTH] %s: %d.%d C (WMO=%u, HUM=%u%%, WND=%u.%u km/h)\r\n",
                              s_wth_city, s_wth_t_deci / 10, abs(s_wth_t_deci) % 10,
                              (unsigned)s_wth_wmo, (unsigned)s_wth_hum,
                              (unsigned)(s_wth_wind_deci / 10U), (unsigned)(s_wth_wind_deci % 10U));
                send_weather_to_stm32();
                update_dynamic_ui();
            }
        }
        http.end();
    }
}

static uint8_t hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
    if (c >= 'A' && c <= 'F') return (uint8_t)(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return (uint8_t)(c - 'a' + 10);
    return 0U;
}

static void handle_stm32_packet(const char *pkt)
{
    const char *p_cmd = NULL;

    /* 0. File & App RPC replies from STM32 */
    if ((p_cmd = strstr(pkt, "FLS_I,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        const char *p = p_cmd + 6;
        char type_ch = p[0];
        const char *c1 = strchr(p, ',');
        if (c1 != NULL)
        {
            uint32_t fsz = (uint32_t)strtoul(c1 + 1, NULL, 10);
            const char *c2 = strchr(c1 + 1, ',');
            if (c2 != NULL)
            {
                const char *fname = c2 + 1;
                if (s_rpc_ls_json.length() > 1) s_rpc_ls_json += ",";
                s_rpc_ls_json += "{\"name\":\"";
                for (const char *s = fname; *s != '\0'; s++)
                {
                    if (*s == '"' || *s == '\\') s_rpc_ls_json += '\\';
                    s_rpc_ls_json += *s;
                }
                s_rpc_ls_json += "\",\"dir\":";
                s_rpc_ls_json += (type_ch == 'D') ? "true" : "false";
                s_rpc_ls_json += ",\"size\":";
                s_rpc_ls_json += String(fsz);
                s_rpc_ls_json += "}";
            }
        }
        return;
    }
    if ((p_cmd = strstr(pkt, "FLS_END,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        s_rpc_ls_ok   = (strncmp(p_cmd + 8, "OK", 2) == 0);
        s_rpc_ls_done = true;
        return;
    }
    if ((p_cmd = strstr(pkt, "FRD,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        const char *c1 = strchr(p_cmd + 4, ',');
        if (c1 != NULL)
        {
            uint16_t rlen = (uint16_t)strtoul(c1 + 1, NULL, 10);
            const char *c2 = strchr(c1 + 1, ',');
            if (c2 != NULL)
            {
                s_rpc_rd_total = (uint32_t)strtoul(c2 + 1, NULL, 10);
                const char *c3 = strchr(c2 + 1, ',');
                if (c3 != NULL)
                {
                    const char *hex = c3 + 1;
                    if (rlen > sizeof(s_rpc_rd_buf)) rlen = sizeof(s_rpc_rd_buf);
                    for (uint16_t i = 0; i < rlen; i++)
                    {
                        s_rpc_rd_buf[i] = (uint8_t)((hex_nibble(hex[i * 2]) << 4) | hex_nibble(hex[i * 2 + 1]));
                    }
                    s_rpc_rd_len  = rlen;
                    s_rpc_rd_ok   = true;
                    s_rpc_rd_done = true;
                    return;
                }
            }
        }
        s_rpc_rd_ok   = false;
        s_rpc_rd_done = true;
        return;
    }
    if (strstr(pkt, "FRD_ERR") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        s_rpc_rd_ok   = false;
        s_rpc_rd_done = true;
        return;
    }
    if (strstr(pkt, "FOK") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        s_rpc_ack_ok   = true;
        s_rpc_ack_done = true;
        return;
    }
    if (strstr(pkt, "FERR") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        s_rpc_ack_ok   = false;
        s_rpc_ack_done = true;
        return;
    }
    if ((p_cmd = strstr(pkt, "STRM_START,")) != NULL)
    {
        s_last_stm32_rx  = millis();
        s_uart_rx_cnt++;
        s_rpc_strm_total = (uint32_t)strtoul(p_cmd + 11, NULL, 10);
        s_rpc_strm_ok    = true;
        s_rpc_strm_done  = true;
        return;
    }
    if (strstr(pkt, "STRM_ERR") != NULL)
    {
        s_last_stm32_rx  = millis();
        s_uart_rx_cnt++;
        s_rpc_strm_ok    = false;
        s_rpc_strm_done  = true;
        return;
    }
    if ((p_cmd = strstr(pkt, "SHOT_OK,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        s_rpc_shot_path = String(p_cmd + 8);
        s_rpc_shot_path.trim();
        s_rpc_shot_ok   = true;
        s_rpc_shot_done = true;
        return;
    }
    if (strstr(pkt, "SHOT_ERR") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        s_rpc_shot_ok   = false;
        s_rpc_shot_done = true;
        return;
    }

    /* Dual-Screen Game HUD & RGB LED commands from STM32 Sandbox Apps */
    if (strstr(pkt, "GHUD_CLR") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        if (s_screensaver_mode)
        {
            s_screensaver_mode = false;
            analogWrite(LCD_PIN_BL, 255);
        }
        memset(s_game_lines, 0, sizeof(s_game_lines));
        s_game_hud_mode = true;
        draw_static_ui();
        return;
    }
    if ((p_cmd = strstr(pkt, "GHUD_KEEP,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        s_game_hud_persistent = (atoi(p_cmd + 10) != 0);
        if (s_game_hud_persistent)
        {
            s_game_hud_mode = true;
            draw_static_ui();
        }
        return;
    }
    if ((p_cmd = strstr(pkt, "GHUD_LN,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        const char *p = p_cmd + 8;
        int ln = atoi(p);
        const char *comma = strchr(p, ',');
        if (ln >= 0 && ln < 6 && comma != NULL)
        {
            strncpy(s_game_lines[ln], comma + 1, sizeof(s_game_lines[ln]) - 1);
            s_game_lines[ln][sizeof(s_game_lines[ln]) - 1] = '\0';
            if (!s_game_hud_mode)
            {
                s_game_hud_mode = true;
                draw_static_ui();
            }
            else
            {
                render_game_hud_screen();
            }
        }
        return;
    }
    if ((p_cmd = strstr(pkt, "GLED,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        int r = 0, g = 0, b = 0;
        if (sscanf(p_cmd + 5, "%d,%d,%d", &r, &g, &b) == 3)
        {
            s_game_led_ovr = true;
            rgbLedWrite(RGB_LED_PIN,
                        (uint8_t)constrain(g, 0, 255),
                        (uint8_t)constrain(r, 0, 255),
                        (uint8_t)constrain(b, 0, 255));
        }
        return;
    }
    if (strstr(pkt, "GHUD_EXIT") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        if (s_game_hud_mode || s_game_led_ovr)
        {
            s_game_hud_mode       = false;
            s_game_hud_persistent = false;
            s_game_led_ovr        = false;
            draw_static_ui();
            update_dynamic_ui();
        }
        return;
    }

    if ((p_cmd = strstr(pkt, "IDLE,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        bool enter_idle = (atoi(p_cmd + 5) != 0);
        if (enter_idle && !s_screensaver_mode)
        {
            s_saved_screen_idx = s_screen_idx;
            s_screensaver_mode = true;
            s_screen_idx       = 2U; /* Weather & Clock screen */
            analogWrite(LCD_PIN_BL, 48);
            draw_static_ui();
        }
        else if (!enter_idle && s_screensaver_mode)
        {
            s_screensaver_mode = false;
            s_screen_idx       = s_saved_screen_idx;
            analogWrite(LCD_PIN_BL, 255);
            draw_static_ui();
        }
        return;
    }

    if ((p_cmd = strstr(pkt, "RAD_START,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        String url = String(p_cmd + 10);
        url.trim();
        if (url.length() > 0)
        {
            s_radio_url       = url;
            s_radio_start_req = true;
        }
        return;
    }
    if (strstr(pkt, "RAD_STOP") != NULL)
    {
        s_last_stm32_rx   = millis();
        s_uart_rx_cnt++;
        s_radio_start_req = false;
        radio_stop_stream(false, NULL);
        return;
    }
    if ((p_cmd = strstr(pkt, "RAD_ACK,")) != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        uint8_t ack_seq = (uint8_t)strtoul(p_cmd + 8, NULL, 16);
        if (s_radio_in_flight && ack_seq == s_radio_seq)
        {
            s_radio_in_flight = false;
            s_radio_nak       = false;
            s_radio_seq++;
        }
        return;
    }
    if (strstr(pkt, "RAD_NAK") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        if (s_radio_in_flight)
        {
            s_radio_nak = true;
        }
        return;
    }
    if ((p_cmd = strstr(pkt, "RAD_FLOW,")) != NULL)
    {
        s_last_stm32_rx    = millis();
        s_uart_rx_cnt++;
        s_radio_flow_pause = (atoi(p_cmd + 9) != 0);
        return;
    }

    if (strstr(pkt, "REQ_WTH") != NULL)
    {
        s_wth_req_now = true;
        return;
    }
    if (strstr(pkt, "REQ_SPD") != NULL)
    {
        s_spd_req_now = true;
        return;
    }
    if (strstr(pkt, "STM32:AUD,") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;
        const char *p = strstr(pkt, "ST=");
        if (p) s_aud_state = (uint8_t)atoi(p + 3);
        p = strstr(pkt, "RAD=");
        if (p) s_aud_radio = (atoi(p + 4) != 0);
        p = strstr(pkt, "VOL=");
        if (p) s_aud_vol = (uint8_t)atoi(p + 4);
        p = strstr(pkt, "MUTE=");
        if (p) s_aud_mute = (atoi(p + 5) != 0);
        p = strstr(pkt, "TITLE=");
        if (p)
        {
            strncpy(s_aud_title, p + 6, sizeof(s_aud_title) - 1);
            s_aud_title[sizeof(s_aud_title) - 1] = '\0';
            char *eol = strchr(s_aud_title, '\r');
            if (eol) *eol = '\0';
            eol = strchr(s_aud_title, '\n');
            if (eol) *eol = '\0';
        }
        return;
    }

    if (strstr(pkt, "STM32:HB") != NULL || strstr(pkt, ":HB,") != NULL)
    {
        s_last_stm32_rx = millis();
        s_uart_rx_cnt++;

        const char *p = strstr(pkt, "HEAP=");
        if (p) s_stm32_heap = (uint32_t)strtoul(p + 5, NULL, 10);

        p = strstr(pkt, "MINH=");
        if (p) s_stm32_min_heap = (uint32_t)strtoul(p + 5, NULL, 10);

        p = strstr(pkt, "SD=");
        if (p)
        {
            s_stm32_sd_free = (uint32_t)strtoul(p + 3, NULL, 10);
            const char *sl = strchr(p + 3, '/');
            if (sl) s_stm32_sd_tot = (uint32_t)strtoul(sl + 1, NULL, 10);
        }

        p = strstr(pkt, "TMCU=");
        if (p) s_stm32_tmcu = (int32_t)strtol(p + 5, NULL, 10);

        p = strstr(pkt, "TEXT=");
        if (p) s_stm32_text = (int32_t)strtol(p + 5, NULL, 10);

        p = strstr(pkt, "THM=");
        if (p && (int32_t)(millis() - s_theme_lock_until) >= 0)
        {
            uint8_t thm = (uint8_t)atoi(p + 4);
            if (thm < 4 && thm != s_theme_idx)
            {
                s_theme_idx = thm;
                draw_static_ui();
            }
        }

        p = strstr(pkt, "APP=");
        if (p)
        {
            strncpy(s_stm32_app, p + 4, sizeof(s_stm32_app) - 1);
            s_stm32_app[sizeof(s_stm32_app) - 1] = '\0';
            char *eol = strchr(s_stm32_app, '\r');
            if (eol) *eol = '\0';
            eol = strchr(s_stm32_app, '\n');
            if (eol) *eol = '\0';

            if (strcmp(s_stm32_app, "menu") == 0 && !s_game_hud_persistent &&
                (s_game_hud_mode || s_game_led_ovr))
            {
                s_game_hud_mode = false;
                s_game_led_ovr  = false;
                draw_static_ui();
            }
        }

        update_dynamic_ui();
    }
    else if (strncmp(pkt, "STM32:SET_WIFI", 14) == 0)
    {
        const char *p_s = strstr(pkt, "SSID=");
        const char *p_p = strstr(pkt, "PASS=");
        if (p_s)
        {
            p_s += 5;
            size_t l = strcspn(p_s, ",\r\n");
            s_wifi_ssid = String(p_s).substring(0, l);
        }
        if (p_p)
        {
            p_p += 5;
            size_t l = strcspn(p_p, ",\r\n");
            s_wifi_pass = String(p_p).substring(0, l);
        }
        else
        {
            s_wifi_pass = "";
        }

        s_prefs.putString("ssid", s_wifi_ssid);
        s_prefs.putString("pass", s_wifi_pass);

        WiFi.disconnect();
        if (s_wifi_ssid.length() > 0)
        {
            WiFi.begin(s_wifi_ssid.c_str(), s_wifi_pass.c_str());
            s_wifi_connecting = true;
            s_wifi_conn_start = millis();
            s_ntp_synced      = false;
        }
        draw_static_ui();
        update_dynamic_ui();
    }
}

static void stm32_uart_init(void)
{
    uart_config_t cfg = {};
    cfg.baud_rate  = STM32_UART_BAUD;
    cfg.data_bits  = UART_DATA_8_BITS;
    cfg.parity     = UART_PARITY_DISABLE;
    cfg.stop_bits  = UART_STOP_BITS_1;
    cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;

    (void)uart_driver_install(UART_NUM_1, 4096, 2048, 0, NULL, 0);
    (void)uart_param_config(UART_NUM_1, &cfg);
    (void)uart_set_pin(UART_NUM_1, STM32_UART_TX, STM32_UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    (void)gpio_set_drive_capability((gpio_num_t)STM32_UART_TX, GPIO_DRIVE_CAP_3);
    (void)gpio_set_pull_mode((gpio_num_t)STM32_UART_RX, GPIO_PULLUP_ONLY);
}

static const char *guess_mime_type(const String &path, bool is_dl)
{
    if (is_dl) return "application/octet-stream";
    String low = path;
    low.toLowerCase();
    if (low.endsWith(".bmp"))  return "image/bmp";
    if (low.endsWith(".png"))  return "image/png";
    if (low.endsWith(".jpg") || low.endsWith(".jpeg") || low.endsWith(".sjpg")) return "image/jpeg";
    if (low.endsWith(".gif"))  return "image/gif";
    if (low.endsWith(".json")) return "application/json; charset=utf-8";
    return "text/plain; charset=utf-8";
}

static void stm32_uart_send(const char *str)
{
    if (str != NULL)
    {
        size_t len = strlen(str);
        /* Prepend newline to flush any line noise on STM32 RX before our command */
        (void)uart_write_bytes(UART_NUM_1, "\n", 1);
        (void)uart_write_bytes(UART_NUM_1, str, len);
        s_uart_tx_bytes += (uint32_t)(len + 1U);
    }
}

static void poll_stm32_uart(void)
{
    uint8_t rx_buf[256];
    int rx_len = 0;
    while ((rx_len = uart_read_bytes(UART_NUM_1, rx_buf, sizeof(rx_buf), 0)) > 0)
    {
        for (int i = 0; i < rx_len; i++)
        {
            char c = (char)rx_buf[i];
            s_uart_rx_bytes++;

            if (c == '\n' || c == '\r')
            {
                if (s_rx_line_len > 0)
                {
                    s_rx_line[s_rx_line_len] = '\0';
                    handle_stm32_packet(s_rx_line);
                    s_rx_line_len = 0;
                }
            }
            else if (s_rx_line_len < (sizeof(s_rx_line) - 1))
            {
                s_rx_line[s_rx_line_len++] = c;
            }
        }
        if (s_rpc_strm_done)
        {
            break;
        }
    }
}

static bool rpc_wait_ack(uint32_t timeout_ms)
{
    uint32_t t0 = millis();
    while (!s_rpc_ack_done && (millis() - t0) < timeout_ms)
    {
        poll_stm32_uart();
        delay(1);
    }
    return s_rpc_ack_done && s_rpc_ack_ok;
}

static void run_speedtest_now(void)
{
    char msg[96];
    s_spd_ping_ms  = 0;
    s_spd_dl_kbps  = 0;
    s_spd_link_x10 = 0;

    stm32_uart_send("ESP32:SPD,ST=1,PING=0,DL=0,LINK=0\n");
    s_uart_tx_cnt++;

    /* Stage 1 & 2: Internet HTTP Latency + Download Speed (only if Wi-Fi AP connected) */
    if (WiFi.status() == WL_CONNECTED)
    {
        /* Stage 1: Dedicated non-reused client for HTTP RTT ping */
        {
            WiFiClient ping_cli;
            HTTPClient http_ping;
            http_ping.setReuse(false);
            http_ping.setConnectTimeout(2000);
            http_ping.setTimeout(2500);

            uint32_t p0 = millis();
            if (http_ping.begin(ping_cli, "http://speed.cloudflare.com/__down?bytes=0"))
            {
                int code = http_ping.GET();
                if (code > 0)
                {
                    uint32_t dt = millis() - p0;
                    s_spd_ping_ms = (uint16_t)((dt > 0U) ? dt : 1U);
                }
                http_ping.end();
            }
        }
        if (s_spd_ping_ms == 0U)
        {
            WiFiClient ping_cli2;
            HTTPClient http_ping2;
            http_ping2.setReuse(false);
            http_ping2.setConnectTimeout(2000);
            http_ping2.setTimeout(2500);

            uint32_t p0 = millis();
            if (http_ping2.begin(ping_cli2, "http://connectivitycheck.gstatic.com/generate_204"))
            {
                if (http_ping2.GET() > 0)
                {
                    uint32_t dt = millis() - p0;
                    s_spd_ping_ms = (uint16_t)((dt > 0U) ? dt : 1U);
                }
                http_ping2.end();
            }
        }

        snprintf(msg, sizeof(msg), "ESP32:SPD,ST=1,PING=%u,DL=0,LINK=0\n", (unsigned int)s_spd_ping_ms);
        stm32_uart_send(msg);
        s_uart_tx_cnt++;

        /* Stage 2: Dedicated non-reused client for 512 KB HTTP stream download */
        const char * const dl_urls[2] = {
            "http://speed.cloudflare.com/__down?bytes=524288",
            "http://ipv4.download.thinkbroadband.com/5MB.zip"
        };
        for (int u = 0; u < 2 && s_spd_dl_kbps == 0U; u++)
        {
            WiFiClient dl_cli;
            HTTPClient http_dl;
            http_dl.setReuse(false);
            http_dl.setConnectTimeout(2500);
            http_dl.setTimeout(3000);

            if (http_dl.begin(dl_cli, dl_urls[u]))
            {
                int code = http_dl.GET();
                if (code == 200)
                {
                    WiFiClient *stream = http_dl.getStreamPtr();
                    static uint8_t dl_buf[4096];
                    uint32_t got_bytes = 0U;
                    uint32_t target_bytes = 524288UL;
                    uint32_t t_dl0 = millis();
                    while ((http_dl.connected() || stream->available() > 0) &&
                           got_bytes < target_bytes &&
                           (millis() - t_dl0) < 3000U)
                    {
                        size_t avail = stream->available();
                        if (avail > 0)
                        {
                            int r = stream->read(dl_buf, (avail > sizeof(dl_buf)) ? sizeof(dl_buf) : avail);
                            if (r > 0) got_bytes += (uint32_t)r;
                        }
                        else
                        {
                            delay(1);
                        }
                    }
                    uint32_t elapsed_ms = millis() - t_dl0;
                    if (got_bytes >= 16384UL && elapsed_ms > 0U)
                    {
                        uint64_t kbps = ((uint64_t)got_bytes * 8ULL) / (uint64_t)elapsed_ms;
                        if (kbps > 65000ULL) kbps = 65000ULL;
                        s_spd_dl_kbps = (uint16_t)kbps;
                    }
                }
                http_dl.end();
            }
        }

        snprintf(msg, sizeof(msg), "ESP32:SPD,ST=1,PING=%u,DL=%u,LINK=0\n",
                 (unsigned int)s_spd_ping_ms, (unsigned int)s_spd_dl_kbps);
        stm32_uart_send(msg);
        s_uart_tx_cnt++;
    }

    /* Stage 3: Drain stale HB lines, then run 32 KB USART6 Binary Link Benchmark */
    poll_stm32_uart();
    uart_flush_input(UART_NUM_1);
    s_rx_line_len    = 0;
    s_rpc_strm_done  = false;
    s_rpc_strm_ok    = false;
    s_rpc_strm_total = 0;

    stm32_uart_send("ESP32:SPD_BURST,32\n");
    s_uart_tx_cnt++;

    uint32_t t_wait = millis();
    while (!s_rpc_strm_done && (millis() - t_wait) < 2000U)
    {
        poll_stm32_uart();
        delay(1);
    }

    if (s_rpc_strm_done && s_rpc_strm_ok && s_rpc_strm_total > 0U)
    {
        uint32_t remaining = s_rpc_strm_total;
        uint32_t rx_total  = 0U;
        uint8_t  raw[1024];
        uint32_t t_lnk0 = micros();

        while (remaining > 0U)
        {
            uart_write_bytes(UART_NUM_1, "K", 1);
            s_uart_tx_bytes++;

            size_t to_read = (remaining > sizeof(raw)) ? sizeof(raw) : (size_t)remaining;
            size_t got = 0U;
            uint32_t chunk_t0 = millis();
            while (got < to_read && (millis() - chunk_t0) < 800U)
            {
                int r = uart_read_bytes(UART_NUM_1, raw + got, to_read - got, pdMS_TO_TICKS(15));
                if (r > 0)
                {
                    got += (size_t)r;
                    s_uart_rx_bytes += (uint32_t)r;
                    s_last_stm32_rx = millis();
                }
            }
            if (got == 0U)
            {
                uart_write_bytes(UART_NUM_1, "X", 1);
                delay(15);
                break;
            }
            remaining -= (uint32_t)got;
            rx_total  += (uint32_t)got;
        }

        uint32_t dt_us = micros() - t_lnk0;
        if (rx_total > 0U && dt_us > 0U)
        {
            uint64_t kbs_x10 = ((uint64_t)rx_total * 10000000ULL) / (1024ULL * (uint64_t)dt_us);
            if (kbs_x10 > 9999ULL) kbs_x10 = 9999ULL;
            s_spd_link_x10 = (uint16_t)kbs_x10;
        }
    }
    else
    {
        /* Ensure STM32 exits WaitForStreamAck before sending ASCII ST=2 frame */
        uart_write_bytes(UART_NUM_1, "X", 1);
        delay(20);
    }

    snprintf(msg, sizeof(msg), "ESP32:SPD,ST=2,PING=%u,DL=%u,LINK=%u\n",
             (unsigned int)s_spd_ping_ms,
             (unsigned int)s_spd_dl_kbps,
             (unsigned int)s_spd_link_x10);
    stm32_uart_send(msg);
    delay(15);
    stm32_uart_send(msg);
    s_uart_tx_cnt += 2;
    Serial.printf("[SPD] Done: Ping=%u ms, WiFi=%u kbps, UART6=%u.%u KB/s\r\n",
                  (unsigned)s_spd_ping_ms, (unsigned)s_spd_dl_kbps,
                  (unsigned)(s_spd_link_x10 / 10U), (unsigned)(s_spd_link_x10 % 10U));
}

static void web_setup_routes(void)
{
    s_web.on("/", HTTP_GET, []() {
        s_web.send_P(200, "text/html; charset=utf-8", kWebUiHtml);
    });

    s_web.on("/api/status", HTTP_GET, []() {
        poll_stm32_uart();
        s_stm32_online = (millis() - s_last_stm32_rx) < 5000U;
        char json[640];
        snprintf(json, sizeof(json),
                 "{\"stm32_online\":%s,\"app\":\"%s\",\"tmcu_deci\":%ld,\"text_deci\":%ld,"
                 "\"game_hud\":%s,\"game_hud_persistent\":%s,"
                 "\"stm32_heap_kb\":%lu,\"stm32_min_heap_kb\":%lu,\"theme\":%u,"
                 "\"wifi_ssid\":\"%s\",\"wifi_ip\":\"%s\",\"wifi_rssi\":%d,"
                 "\"esp_heap_kb\":%lu,\"tx_cnt\":%lu,\"rx_cnt\":%lu,"
                 "\"wth_valid\":%s,\"wth_city\":\"%s\",\"wth_t_deci\":%d,\"wth_fl_deci\":%d,\"wth_hum\":%u,\"wth_wind_deci\":%u,"
                 "\"aud_state\":%u,\"aud_radio\":%s,\"aud_vol\":%u,\"aud_mute\":%s,\"aud_title\":\"%s\"}",
                 s_stm32_online ? "true" : "false",
                 s_stm32_app,
                 (long)s_stm32_tmcu, (long)s_stm32_text,
                 s_game_hud_mode ? "true" : "false",
                 s_game_hud_persistent ? "true" : "false",
                 (unsigned long)s_stm32_heap, (unsigned long)s_stm32_min_heap,
                 (unsigned int)s_theme_idx,
                 s_wifi_ssid.c_str(),
                 (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString().c_str() : "0.0.0.0",
                 (WiFi.status() == WL_CONNECTED) ? (int)WiFi.RSSI() : 0,
                 (unsigned long)(ESP.getFreeHeap() / 1024UL),
                 (unsigned long)s_uart_tx_cnt, (unsigned long)s_uart_rx_cnt,
                 s_wth_valid ? "true" : "false",
                 s_wth_city, (int)s_wth_t_deci, (int)s_wth_fl_deci,
                 (unsigned int)s_wth_hum, (unsigned int)s_wth_wind_deci,
                 (unsigned int)s_aud_state,
                 s_aud_radio ? "true" : "false",
                 (unsigned int)s_aud_vol,
                 s_aud_mute ? "true" : "false",
                 s_aud_title);
        s_web.send(200, "application/json", json);
    });

    s_web.on("/api/fs/list", HTTP_GET, []() {
        String path = s_web.arg("path");
        if (path.length() == 0) path = "/";

        String cmd = "ESP32:FS_LS," + path + "\n";
        for (int attempt = 0; attempt < 2; attempt++)
        {
            s_rpc_ls_done = false;
            s_rpc_ls_ok   = false;
            s_rpc_ls_json = "[";

            stm32_uart_send(cmd.c_str());
            s_uart_tx_cnt++;

            uint32_t t0 = millis();
            while (!s_rpc_ls_done && (millis() - t0) < 1500U)
            {
                poll_stm32_uart();
                delay(1);
            }
            if (s_rpc_ls_done && s_rpc_ls_ok)
            {
                s_rpc_ls_json += "]";
                String out = "{\"ok\":true,\"path\":\"" + path + "\",\"items\":" + s_rpc_ls_json + "}";
                s_web.send(200, "application/json", out);
                return;
            }
        }
        s_web.send(200, "application/json", "{\"ok\":false,\"items\":[]}");
    });

    s_web.on("/api/fs/read", HTTP_GET, []() {
        String path = s_web.arg("path");
        bool is_dl  = (s_web.arg("dl") == "1");
        if (path.length() == 0)
        {
            s_web.send(400, "text/plain", "Missing path");
            return;
        }

        s_rpc_strm_done  = false;
        s_rpc_strm_ok    = false;
        s_rpc_strm_total = 0;

        String cmd = "ESP32:FS_STREAM," + path + "\n";
        stm32_uart_send(cmd.c_str());
        s_uart_tx_cnt++;

        uint32_t t0 = millis();
        while (!s_rpc_strm_done && (millis() - t0) < 2500U)
        {
            poll_stm32_uart();
            delay(1);
        }

        if (!s_rpc_strm_done || !s_rpc_strm_ok)
        {
            s_web.send(404, "text/plain", "File not found on SD");
            return;
        }

        uint32_t total = s_rpc_strm_total;

        if (is_dl)
        {
            int sl = path.lastIndexOf('/');
            String fname = (sl >= 0) ? path.substring(sl + 1) : path;
            s_web.sendHeader("Content-Disposition", "attachment; filename=\"" + fname + "\"");
        }
        else
        {
            String low = path;
            low.toLowerCase();
            if (low.endsWith(".bmp") || low.endsWith(".png") || low.endsWith(".jpg") || low.endsWith(".jpeg") || low.endsWith(".gif"))
            {
                s_web.sendHeader("Cache-Control", "public, max-age=86400");
            }
            else
            {
                s_web.sendHeader("Cache-Control", "no-cache");
            }
        }

        s_web.setContentLength(total);
        s_web.send(200, guess_mime_type(path, is_dl), "");

        uint32_t remaining = total;
        bool client_aborted = false;
        uint8_t raw[1024];
        while (remaining > 0)
        {
            if (client_aborted || !s_web.client().connected())
            {
                /* Tell STM32 to abort stream immediately (< 1 ms) and close SD file */
                uart_write_bytes(UART_NUM_1, "X", 1);
                s_uart_tx_bytes++;
                break;
            }

            /* Request the next chunk from STM32 BEFORE STM32 transmits any binary bytes */
            uart_write_bytes(UART_NUM_1, "K", 1);
            s_uart_tx_bytes++;

            size_t to_read = (remaining > sizeof(raw)) ? sizeof(raw) : (size_t)remaining;
            size_t got = 0;
            uint32_t chunk_t0 = millis();
            while (got < to_read && (millis() - chunk_t0) < 1500U)
            {
                int r = uart_read_bytes(UART_NUM_1, raw + got, to_read - got, pdMS_TO_TICKS(25));
                if (r > 0)
                {
                    got += (size_t)r;
                    s_uart_rx_bytes += (uint32_t)r;
                    s_last_stm32_rx = millis();
                }
            }
            if (got == 0)
            {
                break;
            }
            remaining -= (uint32_t)got;

            size_t written = s_web.client().write(raw, got);
            if (written != got)
            {
                client_aborted = true;
            }
        }
    });

    s_web.on("/api/fs/write", HTTP_POST, []() {
        String path = s_web.arg("path");
        String mode = s_web.arg("mode");
        if (path.length() == 0)
        {
            s_web.send(400, "application/json", "{\"ok\":false}");
            return;
        }
        if (mode.length() == 0) mode = "W";

        String hex_body = s_web.arg("plain");
        const char *hex_ptr = hex_body.c_str();
        size_t total_hex = hex_body.length() & ~1U;

        char frame[1120];

        if (total_hex == 0)
        {
            s_rpc_ack_done = false;
            s_rpc_ack_ok   = false;
            snprintf(frame, sizeof(frame), "ESP32:FS_WR,%s,%c,\n", path.c_str(), mode[0]);
            stm32_uart_send(frame);
            s_uart_tx_cnt++;
            if (!rpc_wait_ack(1500U))
            {
                s_web.send(500, "application/json", "{\"ok\":false}");
                return;
            }
            s_web.send(200, "application/json", "{\"ok\":true}");
            return;
        }

        size_t off = 0;
        while (off < total_hex)
        {
            size_t chunk_hex = total_hex - off;
            if (chunk_hex > 960U) chunk_hex = 960U; /* 480 raw bytes = 960 hex chars */
            char m = (off == 0) ? mode[0] : 'A';

            int hdr = snprintf(frame, sizeof(frame), "ESP32:FS_WR,%s,%c,", path.c_str(), m);
            if (hdr <= 0 || (size_t)(hdr + chunk_hex + 2U) >= sizeof(frame))
            {
                s_web.send(500, "application/json", "{\"ok\":false}");
                return;
            }
            memcpy(frame + hdr, hex_ptr + off, chunk_hex);
            frame[hdr + chunk_hex]     = '\n';
            frame[hdr + chunk_hex + 1] = '\0';

            s_rpc_ack_done = false;
            s_rpc_ack_ok   = false;
            stm32_uart_send(frame);
            s_uart_tx_cnt++;

            if (!rpc_wait_ack(1500U))
            {
                s_web.send(500, "application/json", "{\"ok\":false}");
                return;
            }
            off += chunk_hex;
        }

        s_web.send(200, "application/json", "{\"ok\":true}");
    });

    s_web.on("/api/fs/mkdir", HTTP_POST, []() {
        String path = s_web.arg("path");
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        String cmd = "ESP32:FS_MKDIR," + path + "\n";
        stm32_uart_send(cmd.c_str());
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1500U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/fs/delete", HTTP_POST, []() {
        String path = s_web.arg("path");
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        String cmd = "ESP32:FS_DEL," + path + "\n";
        stm32_uart_send(cmd.c_str());
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1500U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/fs/rename", HTTP_POST, []() {
        String o = s_web.arg("old");
        String n = s_web.arg("new");
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        String cmd = "ESP32:FS_REN," + o + "," + n + "\n";
        stm32_uart_send(cmd.c_str());
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1500U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/app/run", HTTP_POST, []() {
        String path = s_web.arg("path");
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        String cmd = "ESP32:APP_RUN," + path + "\n";
        stm32_uart_send(cmd.c_str());
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1500U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/app/stop", HTTP_POST, []() {
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        stm32_uart_send("ESP32:APP_STOP\n");
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1500U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/audio", HTTP_POST, []() {
        String op  = s_web.arg("op");
        String arg = s_web.arg("arg");
        if (op.length() == 0)
        {
            s_web.send(400, "application/json", "{\"ok\":false}");
            return;
        }
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        String cmd = "ESP32:AUD_CTL," + op;
        if (arg.length() > 0)
        {
            cmd += "," + arg;
        }
        cmd += "\n";
        stm32_uart_send(cmd.c_str());
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1500U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/wallpaper", HTTP_POST, []() {
        String path = s_web.arg("path");
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        String cmd = "ESP32:SET_WALL," + path + "\n";
        stm32_uart_send(cmd.c_str());
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1500U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/theme", HTTP_POST, []() {
        int id = s_web.arg("id").toInt();
        if (id >= 0 && id < 4)
        {
            s_theme_idx = (uint8_t)id;
            s_theme_lock_until = millis() + 2500U;
            draw_static_ui();
            update_dynamic_ui();

            char cmd[32];
            snprintf(cmd, sizeof(cmd), "ESP32:SET_THM=%u\n", (unsigned int)s_theme_idx);
            for (int attempt = 0; attempt < 2; attempt++)
            {
                s_rpc_ack_done = false;
                s_rpc_ack_ok   = false;
                stm32_uart_send(cmd);
                s_uart_tx_cnt++;
                if (rpc_wait_ack(500U)) break;
            }
        }
        s_web.send(200, "application/json", "{\"ok\":true}");
    });

    s_web.on("/api/screenshot", HTTP_POST, []() {
        s_rpc_shot_done = false;
        s_rpc_shot_ok   = false;
        s_rpc_shot_path = "";
        stm32_uart_send("ESP32:SCREENSHOT\n");
        s_uart_tx_cnt++;

        uint32_t t0 = millis();
        while (!s_rpc_shot_done && (millis() - t0) < 3500U)
        {
            poll_stm32_uart();
            delay(1);
        }
        if (s_rpc_shot_done && s_rpc_shot_ok && s_rpc_shot_path.length() > 0)
        {
            String out = "{\"ok\":true,\"path\":\"" + s_rpc_shot_path + "\"}";
            s_web.send(200, "application/json", out);
        }
        else
        {
            s_web.send(500, "application/json", "{\"ok\":false}");
        }
    });

    s_web.on("/api/input", HTTP_POST, []() {
        uint16_t mask = (uint16_t)s_web.arg("mask").toInt();
        int lx        = constrain(s_web.arg("lx").toInt(), -127, 127);
        int ly        = constrain(s_web.arg("ly").toInt(), -127, 127);
        char cmd[48];
        snprintf(cmd, sizeof(cmd), "ESP32:VPAD,%u,%d,%d\n", (unsigned int)mask, lx, ly);
        stm32_uart_send(cmd);
        s_uart_tx_cnt++;
        s_web.send(200, "application/json", "{\"ok\":true}");
    });

    s_web.on("/api/speedtest", HTTP_POST, []() {
        run_speedtest_now();
        char out[128];
        snprintf(out, sizeof(out),
                 "{\"ok\":true,\"ping_ms\":%u,\"dl_kbps\":%u,\"link_kbs_x10\":%u}",
                 (unsigned int)s_spd_ping_ms,
                 (unsigned int)s_spd_dl_kbps,
                 (unsigned int)s_spd_link_x10);
        s_web.send(200, "application/json", out);
    });

    s_web.on("/api/sys/reboot", HTTP_POST, []() {
        s_rpc_ack_done = false;
        s_rpc_ack_ok   = false;
        stm32_uart_send("ESP32:SYS_REBOOT\n");
        s_uart_tx_cnt++;
        bool ok = rpc_wait_ack(1000U);
        s_web.send(ok ? 200 : 500, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_web.on("/api/ota/esp32", HTTP_POST,
        []() {
            bool ok = !Update.hasError();
            s_web.sendHeader("Connection", "close");
            if (ok)
            {
                s_web.send(200, "application/json", "{\"ok\":true}");
                lcd_draw_text(20, 128, "OTA OK! Rebooting...        ", COL_GREEN, COL_CARD, 1);
                rgbLedWrite(RGB_LED_PIN, 64, 0, 0);
                delay(400);
                ESP.restart();
            }
            else
            {
                String err = Update.errorString();
                err.replace("\"", "'");
                s_web.send(500, "application/json", "{\"ok\":false,\"err\":\"" + err + "\"}");
                draw_static_ui();
                update_dynamic_ui();
            }
        },
        []() {
            static uint32_t s_ota_written = 0;
            static uint32_t s_ota_expected = 0;
            HTTPUpload &up = s_web.upload();
            if (up.status == UPLOAD_FILE_START)
            {
                s_ota_written = 0;
                s_ota_expected = (uint32_t)s_web.arg("size").toInt();
                if (s_ota_expected == 0U) s_ota_expected = (uint32_t)up.totalSize;
                if (s_ota_expected == 0U) s_ota_expected = 1250000UL;

                Serial.printf("[OTA] Start: %s (expected=%lu)\r\n", up.filename.c_str(), (unsigned long)s_ota_expected);
                const CompanionTheme &thm = kThemes[s_theme_idx];
                lcd_fill_rect(0, 0, LCD_W, LCD_H, thm.bg565);
                lcd_fill_rect(0, 0, LCD_W, 24, thm.bar565);
                lcd_fill_rect(0, 24, LCD_W, 2, thm.accent565);
                lcd_draw_text(8, 5, "ESP32-C6 WIFI OTA", thm.accent565, thm.bar565, 2);
                lcd_fill_rect(12, 42, 296, 108, COL_CARD);
                lcd_fill_rect(12, 42, 3, 108, COL_YELLOW);
                lcd_draw_text(20, 52, "Flashing OTA partition...", COL_WHITE, COL_CARD, 1);
                lcd_fill_rect(20, 82, 280, 18, thm.bg565);
                rgbLedWrite(RGB_LED_PIN, 0, 0, 64);

                if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH))
                {
                    Update.printError(Serial);
                }
            }
            else if (up.status == UPLOAD_FILE_WRITE)
            {
                if (Update.write(up.buf, up.currentSize) != up.currentSize)
                {
                    Update.printError(Serial);
                }
                s_ota_written += up.currentSize;
                uint32_t pct = (s_ota_written * 100UL) / s_ota_expected;
                if (pct > 100UL) pct = 100UL;
                int16_t bar_w = (int16_t)((276UL * pct) / 100UL);
                if (bar_w > 0) lcd_fill_rect(22, 84, bar_w, 14, COL_GREEN);
                char pbuf[32];
                snprintf(pbuf, sizeof(pbuf), "Written: %lu KB (%lu%%)   ",
                         (unsigned long)(s_ota_written / 1024UL), (unsigned long)pct);
                lcd_draw_text(20, 110, pbuf, COL_YELLOW, COL_CARD, 1);
            }
            else if (up.status == UPLOAD_FILE_END)
            {
                if (Update.end(true))
                {
                    Serial.printf("[OTA] Success: %u bytes\r\n", (unsigned)up.totalSize);
                }
                else
                {
                    Update.printError(Serial);
                }
            }
            else if (up.status == UPLOAD_FILE_ABORTED)
            {
                Update.end(false);
                draw_static_ui();
                update_dynamic_ui();
            }
        }
    );

    s_web.begin();
}

void setup()
{
    Serial.begin(115200);
    pinMode(BOOT_BTN_PIN, INPUT_PULLUP);

    s_prefs.begin("wifi_cfg", false);
    s_wifi_ssid = s_prefs.getString("ssid", "");
    s_wifi_pass = s_prefs.getString("pass", "");

    WiFi.mode(WIFI_STA);
    WiFi.setHostname("stm32-console");
    if (s_wifi_ssid.length() > 0)
    {
        WiFi.begin(s_wifi_ssid.c_str(), s_wifi_pass.c_str());
        s_wifi_connecting = true;
        s_wifi_conn_start = millis();
    }

    lcd_init();
    stm32_uart_init();
    web_setup_routes();
    draw_static_ui();
    update_dynamic_ui();

    Serial.println("[ESP32-C6] Companion HUD & Web Studio initialized!");
}

void loop()
{
    static bool last_btn = true;
    static uint32_t last_tick = 0;

    bool btn = digitalRead(BOOT_BTN_PIN);
    if (!btn && last_btn)
    {
        delay(25);
        if (!digitalRead(BOOT_BTN_PIN))
        {
            s_boot_presses++;
            if (s_screensaver_mode)
            {
                s_screensaver_mode = false;
                s_screen_idx       = s_saved_screen_idx;
                analogWrite(LCD_PIN_BL, 255);
            }
            else if (s_game_hud_mode)
            {
                s_game_hud_mode       = false;
                s_game_hud_persistent = false;
            }
            else
            {
                s_screen_idx = (s_screen_idx + 1U) % 3U;
            }
            draw_static_ui();
            update_dynamic_ui();

            Serial.printf("[ESP32-C6] Switched HUD page to %u/3 (press #%lu)\r\n",
                          (unsigned int)(s_screen_idx + 1U), (unsigned long)s_boot_presses);
        }
    }
    last_btn = btn;

    poll_stm32_uart();
    s_web.handleClient();

    if (s_radio_start_req)
    {
        s_radio_start_req = false;
        radio_connect_now();
    }
    radio_poll_stream();

    if (s_spd_req_now)
    {
        s_spd_req_now = false;
        run_speedtest_now();
    }

    if (WiFi.status() == WL_CONNECTED && !s_mdns_started)
    {
        if (MDNS.begin("stm32-console"))
        {
            MDNS.addService("http", "tcp", 80);
            s_mdns_started = true;
            Serial.println("[mDNS] http://stm32-console.local ready");
        }
    }
    else if (WiFi.status() != WL_CONNECTED && s_mdns_started)
    {
        s_mdns_started = false;
    }

    /* Check Wi-Fi state transitions */
    if (s_wifi_connecting)
    {
        if (WiFi.status() == WL_CONNECTED)
        {
            s_wifi_connecting = false;
            s_ntp_synced      = false;
            configTzTime("EET-2EEST,M3.5.0/3,M10.5.0/4", "pool.ntp.org", "time.google.com", "time.cloudflare.com");
            draw_static_ui();
            update_dynamic_ui();
        }
        else if ((millis() - s_wifi_conn_start) > 20000U)
        {
            s_wifi_connecting = false;
            draw_static_ui();
            update_dynamic_ui();
        }
    }

    /* NTP Synchronization (poll every 2s until synced, then refresh every hour) */
    if (WiFi.status() == WL_CONNECTED && (!s_ntp_synced || (millis() - s_last_ntp_sync > 3600000U)))
    {
        if (millis() - s_last_ntp_poll >= 2000U)
        {
            s_last_ntp_poll = millis();
            struct tm ti;
            if (getLocalTime(&ti, 50))
            {
                if (ti.tm_year >= (2024 - 1900))
                {
                    s_ntp_synced    = true;
                    s_last_ntp_sync = millis();
                    int stm_wd      = (ti.tm_wday == 0) ? 7 : ti.tm_wday; // Monday=1..Sunday=7
                    char time_buf[64];
                    snprintf(time_buf, sizeof(time_buf),
                             "ESP32:TIME,Y=%d,M=%d,D=%d,WD=%d,H=%d,MIN=%d,S=%d\n",
                             ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday,
                             stm_wd, ti.tm_hour, ti.tm_min, ti.tm_sec);
                    stm32_uart_send(time_buf);
                    Serial.printf("[NTP] Synced time: %s", time_buf);
                    draw_static_ui();
                    update_dynamic_ui();
                }
            }
        }
    }

    /* Weather Synchronization (skip blocking HTTP fetch while live radio is streaming) */
    if (WiFi.status() == WL_CONNECTED && !s_radio_active)
    {
        if (s_wth_req_now || !s_wth_valid || (millis() - s_last_wth_fetch >= 900000UL))
        {
            static uint32_t last_wth_attempt = 0;
            if (s_wth_req_now || (millis() - last_wth_attempt >= 15000UL))
            {
                s_wth_req_now    = false;
                last_wth_attempt = millis();
                fetch_weather_now();
            }
        }
        else if (s_wth_valid && (millis() - s_last_wth_send >= 10000UL))
        {
            send_weather_to_stm32();
        }
    }

    if (millis() - last_tick >= 500U)
    {
        last_tick = millis();
        int wifi_code = 0;
        if (WiFi.status() == WL_CONNECTED)
        {
            wifi_code = 1;
        }
        else if (s_wifi_connecting)
        {
            wifi_code = 2;
        }
        else if (s_wifi_ssid.length() > 0)
        {
            wifi_code = -1;
        }

        char hb[128];
        snprintf(hb, sizeof(hb), "ESP32C6:HB,WIFI=%d,IP=%s,RSSI=%d,SSID=%.20s\n",
                 wifi_code,
                 (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString().c_str() : "0.0.0.0",
                 (WiFi.status() == WL_CONNECTED) ? (int)WiFi.RSSI() : 0,
                 s_wifi_ssid.c_str());
        stm32_uart_send(hb);
        s_uart_tx_cnt++;
        update_dynamic_ui();
    }
}
