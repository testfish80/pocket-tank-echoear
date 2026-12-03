/* display_port_st77916.c — ESP32-S3-BOX-3 (EchoEar v1.0) over QSPI via esp_lcd.
 *
 * The tank renders its ROUND 466x466 bowl (common/render.c); the panel is a
 * 360x360 ST77916, so the frame is presented scaled (FIT, nearest neighbour,
 * the default) or px for px, centred (FULL, the central 360 cropped).
 * Pins are the v1.0 board's (SCH V1_0 + the v1.0 guide + the xiaozhi v1.0
 * branch — esp-bsp master is v1.2, do NOT copy its pins):
 *   PCLK 18, DATA0 46, DATA1 13, DATA2 11, DATA3 12, DC 45, CS 14, RST 3,
 *   BLK 44, TE 8, EN 9 (low enables the LCD / SD). I2C SCL 1, SDA 2.
 * The init table is Espressif's esp_vocat BSP table (st77916_init_data.h,
 * Apache-2.0, kept verbatim with its SPDX header) — the panel model is the
 * same on v1.0 and v1.2.
 *
 * LCD_RST polarity: v1.0 hardware, verified 2026-12-02 on the real board.
 * reset_active_high = 1 (the v1.2 BSP's value, via its inverting FET) left the
 * panel held in reset: backlight on, panel up logged, frames flushed, but the
 * glass stayed black - and the CST816S touch, which shares the LCD's reset
 * line (GPIO3), never answered I2C either (Read ID failed), while the ES7210
 * (0x40) and ES8311 (0x18) on the same I2C bus did. Flipping to 0 fixed both.
 *
 * The flush is synchronous (no flush task): a stripe at a time, straight
 * from the PSRAM framebuffer. board_is_round() is true — the world IS the
 * bowl — and board_is_echoear() is true; there is no expander, no PMIC,
 * no RTC (battery / clock degrade as documented in the README).
 */
#include "display_port.h"
#include "board_pins.h"
#include "board_probe.h"
#include "blackbox.h"
#include "i2c_guard.h"
#include "tank.h"
#include "render.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77916.h"
#include "st77916_init_data.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>
#include <math.h>

static const char *TAG = "st77916";
#define LCD_HOST SPI2_HOST
/* EchoEar v1.0 pins (see the header comment; GPIO 47 / 48 are NC here) */
#define EE_PIN_LCD_PCLK   18
#define EE_PIN_LCD_DATA0  46
#define EE_PIN_LCD_DATA1  13
#define EE_PIN_LCD_DATA2  11
#define EE_PIN_LCD_DATA3  12
#define EE_PIN_LCD_DC     45
#define EE_PIN_LCD_CS     14
#define EE_PIN_LCD_RST    3
#define EE_PIN_LCD_BLK    44
#define EE_PIN_LCD_EN     9
#define EE_PIN_I2C_SCL    1
#define EE_PIN_I2C_SDA    2
#define EE_PANEL          360    /* the glass, square */
#define EE_PANEL_PCLK_HZ  (80 * 1000 * 1000)
#define STRIPE_ROWS       32
#define STRIPE_BYTES      (EE_PANEL * STRIPE_ROWS * 2)
#define FULL_OFF          ((TANK_W - EE_PANEL) / 2)   /* 53: FULL's central crop */

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_io;   /* kept for DCS writes after init (brightness) */
static i2c_master_bus_handle_t s_i2c;
static uint8_t s_brightness = 0xFF;
static bool s_dark = true;               /* lit at 0 by nothing yet: the level waits for the first whole frame */
static bool s_probed;
static bool s_probe;                     /* director `turn probe on`: the edges' colour bands */
static uint16_t *s_stripe[2];            /* ping-pong: draw_bitmap queues DMA and returns, so the stripe
                                            being filled is never the one still on the wire */
static SemaphoreHandle_t s_stripe_free;  /* counts stripe buffers not in DMA flight */
static int64_t s_prof_wait, s_prof_send;
static int s_view = DISPLAY_VIEW_FIT;
static bool s_inverted;
static uint8_t s_madctl = 0x00;
static uint8_t s_es7210;                 /* the ES7210 mic ADC's address (0x40..0x43), 0 = none */

void display_port_flush_prof(int64_t *wait_us, int64_t *send_us) { *wait_us = s_prof_wait; *send_us = s_prof_send; s_prof_wait = s_prof_send = 0; }
bool display_port_flush_async(const uint16_t *fb, void (*done)(const uint16_t *fb, void *arg), void *arg) {
    (void)fb; (void)done; (void)arg;
    return false;                        /* no flush task on this port: the plain flush does it */
}
void display_port_flush_wait(const uint16_t *fb) {
    (void)fb;
    if (!s_stripe_free) return;   /* drain both stripe buffers: a stripe still on the wire holds its count */
    xSemaphoreTake(s_stripe_free, portMAX_DELAY);
    xSemaphoreTake(s_stripe_free, portMAX_DELAY);
    xSemaphoreGive(s_stripe_free);
    xSemaphoreGive(s_stripe_free);
}
void display_port_flush_async_prof(int64_t *task_us, int *frames, int64_t *copy_us) { *task_us = 0; *frames = 0; *copy_us = 0; }

/* a DCS command over the QSPI link, framed as the sh8601 port frames its own:
 * <write opcode 0x02><cmd><00> in a 32-bit word (32 cmd bits, 8 param bits) */
static void dcs(uint8_t cmd, const uint8_t *param, size_t n) {
    if (s_io) esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (cmd << 8), param, n);
}

static bool on_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *ev, void *ctx) {
    (void)io; (void)ev; (void)ctx;
    BaseType_t hp = pdFALSE;
    xSemaphoreGiveFromISR(s_stripe_free, &hp);
    return hp == pdTRUE;
}
static inline void stripe_take(void) {
    int64_t t = esp_timer_get_time();
    xSemaphoreTake(s_stripe_free, portMAX_DELAY);
    s_prof_wait += esp_timer_get_time() - t;
}

bool board_is_round(void) { return true; }
bool board_is_echoear(void) { return true; }
bool board_is_175(void) { return false; }
bool board_is_watch(void) { return false; }
bool board_is_square(void) { return false; }
bool board_has_expander(void) { return false; }
uint8_t board_es7210_addr(void) { return s_es7210; }
bool board_port_probed(void) { return s_probed; }
const char *board_port_hw(void) { return "echoear"; }
int board_pwr_sense_pin(void) { return -1; }   /* no PWR-key sense line on this board */
i2c_master_bus_handle_t board_i2c_bus(void) { return s_i2c; }
bool board_is_v2(void) { return false; }
void board_sd_select(bool on) { (void)on; }   /* the SD slot is not the expander's here */

void display_port_set_inverted(bool inverted) { s_inverted = inverted; }
void display_port_set_quarter(int q) { s_inverted = (q & 2) != 0; }   /* a side (q & 1) has no turn on this square glass */
bool display_port_quarters(void) { return false; }
void display_port_side_tune(int madctl, int gx, int gy) { (void)madctl; (void)gx; (void)gy; }
void display_port_side_info(int *madctl, int *gx, int *gy, bool *on) { *madctl = s_madctl; *gx = *gy = 0; *on = false; }
void display_port_probe(bool on) { s_probe = on; }
void display_port_set_madctl(uint8_t v) { s_madctl = v; if (s_io) dcs(0x36, &v, 1); }
uint8_t display_port_madctl(void) { return s_madctl; }
void display_port_frame_origin(int *px, int *py) { *px = 0; *py = 0; }
int display_port_view(void) { return s_view; }
/* the view mode is remembered across reboots (NVS "tank", key "view"):
 * 0 = FIT (the whole bowl inside the circle, the default), 1 = FULL.
 * Changing it (serial `view full` / `view fit`, or the TankSerial buttons)
 * saves it at once; the next boot restores it before the first frame. */
static void view_save(void) {
    nvs_handle_t h;
    if (nvs_open("tank", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "view", (uint8_t)s_view); nvs_commit(h); nvs_close(h);
}
static void view_restore(void) {
    nvs_handle_t h; uint8_t v;
    if (nvs_open("tank", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_u8(h, "view", &v) == ESP_OK && (v == DISPLAY_VIEW_FIT || v == DISPLAY_VIEW_FULL)) s_view = v;
    nvs_close(h);
}
void display_port_set_view(int view) { s_view = view == DISPLAY_VIEW_FULL ? DISPLAY_VIEW_FULL : DISPLAY_VIEW_FIT; view_save(); }
void display_port_panel_to_tank(int px, int py, float *tx, float *ty) {
    if (s_view == DISPLAY_VIEW_FULL) { *tx = (float)(px + FULL_OFF); *ty = (float)(py + FULL_OFF); }
    else { *tx = px * ((float)TANK_W / EE_PANEL); *ty = py * ((float)TANK_H / EE_PANEL); }
}
/* the view's affine map, panel_to_tank written out: FIT scales the 360 px
 * glass up to the 466 px tank, FULL is px for px on the central crop. The
 * calibration (the land, the keeper's fit) is fitted in FIT. */
void display_port_view_xform(int view, float *sx, float *ox, float *sy, float *oy) {
    if (view == DISPLAY_VIEW_FULL) { *sx = 1; *ox = FULL_OFF; *sy = 1; *oy = FULL_OFF; }
    else { *sx = (float)TANK_W / EE_PANEL; *ox = 0; *sy = (float)TANK_H / EE_PANEL; *oy = 0; }
}
int display_port_cal_view(void) { return DISPLAY_VIEW_FIT; }
void display_port_set_brightness(uint8_t level) {
    s_brightness = level;
    if (!s_dark) dcs(0x51, &level, 1);   /* dark: it waits for the first frame (display_port_flush) */
}
uint8_t display_port_brightness(void) { return s_brightness; }
bool display_port_panel_power_check(void) { return false; }   /* no PMIC rail to heal here */
uint32_t display_port_panel_heals(void) { return 0; }
int display_port_boot_reg90(void) { return -1; }
bool display_port_panel_up(void) { return s_panel != NULL; }
bool display_port_board_back(void) { return false; }
void display_port_panel_rail_test_off(void) {}

static bool probe(uint8_t addr) {
    for (int i = 0; i < 3; i++) if (i2c_master_probe(s_i2c, addr, 50) == ESP_OK) return true;
    return false;
}
static uint8_t probe_es7210(void) {   /* 0x40..0x43 (AD0 / AD1 straps), the first that answers, 0 for none */
    for (uint8_t a = ES7210_ADDR_FIRST; a < ES7210_ADDR_FIRST + ES7210_ADDR_COUNT; a++)
        if (probe(a)) return a;
    return 0;
}

bool display_port_init(void) {
    view_restore();   /* the last view mode survives a reboot (NVS "tank" / "view") */
    i2c_guard_boot_clear(EE_PIN_I2C_SDA, EE_PIN_I2C_SCL);
    i2c_master_bus_config_t bus = { .i2c_port = I2C_NUM_0, .sda_io_num = EE_PIN_I2C_SDA, .scl_io_num = EE_PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7, .flags.enable_internal_pullup = true };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus, &s_i2c));
    s_probed = true;
    s_es7210 = probe_es7210();
    ESP_LOGI(TAG, "board: EchoEar v1.0 (ST77916 360x360 / CST816S) - ES7210 at 0x%02x%s", s_es7210,
             s_es7210 ? "" : " (none: no mic ADC answering)");
    blackbox_boot_board(1);

    /* EN low enables the LCD / SD power switch; BLK high lights the backlight
     * (brightness itself is DCS 0x51, sent once the first frame is in). */
    gpio_config_t en = { .pin_bit_mask = 1ULL << EE_PIN_LCD_EN, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&en); gpio_set_level(EE_PIN_LCD_EN, 0);
    gpio_config_t blk = { .pin_bit_mask = 1ULL << EE_PIN_LCD_BLK, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&blk); gpio_set_level(EE_PIN_LCD_BLK, 1);

    s_stripe[0] = heap_caps_malloc(STRIPE_BYTES, MALLOC_CAP_DMA);
    s_stripe[1] = heap_caps_malloc(STRIPE_BYTES, MALLOC_CAP_DMA);
    if (!s_stripe[0] || !s_stripe[1]) return false;
    s_stripe_free = xSemaphoreCreateCounting(2, 2);
    if (!s_stripe_free) return false;
    const spi_bus_config_t spi = { .sclk_io_num = EE_PIN_LCD_PCLK, .data0_io_num = EE_PIN_LCD_DATA0,
        .data1_io_num = EE_PIN_LCD_DATA1, .data2_io_num = EE_PIN_LCD_DATA2, .data3_io_num = EE_PIN_LCD_DATA3,
        .max_transfer_sz = STRIPE_BYTES };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &spi, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t io_cfg = { .dc_gpio_num = EE_PIN_LCD_DC, .cs_gpio_num = EE_PIN_LCD_CS,
        .pclk_hz = EE_PANEL_PCLK_HZ, .lcd_cmd_bits = 32, .lcd_param_bits = 8, .spi_mode = 0,
        .trans_queue_depth = 10, .on_color_trans_done = on_trans_done, .flags.quad_mode = true };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io));
    const st77916_vendor_config_t vendor = { .init_cmds = disp_init_data,
        .init_cmds_size = sizeof disp_init_data / sizeof disp_init_data[0],
        .flags = { .use_qspi_interface = 1 } };
    /* reset_active_high = 0 on v1.0 hardware (verified 2026-12-02): the v1.2 BSP's
     * 1 held the panel in reset - black glass, and the CST816S (shared reset
     * line) never answered I2C. v1.0 has no inverting FET on this line. */
    const esp_lcd_panel_dev_config_t pcfg = { .reset_gpio_num = EE_PIN_LCD_RST,
        .flags.reset_active_high = 0, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16, .vendor_config = (void *)&vendor };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st77916(s_io, &pcfg, &s_panel));
    gpio_sleep_sel_dis(EE_PIN_LCD_RST);   /* the reset line keeps its level through the sleep grace's light sleep */
    s_dark = true;
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));   /* as the BSP does after init */
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, false));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, false, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
    ESP_LOGI(TAG, "panel up: 360x360 ST77916, the 466x466 bowl %s", s_view == DISPLAY_VIEW_FULL ? "px for px, centre cropped" : "nearest-neighbour fit");
    return true;
}

void display_port_sleep(void) {
    if (s_panel) esp_lcd_panel_disp_on_off(s_panel, false);
    dcs(0x10, NULL, 0);   /* sleep in */
}
void display_port_wake(void) {
    if (!s_panel) return;
    s_dark = true;
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, true);
    esp_lcd_panel_disp_on_off(s_panel, true);
    display_port_set_brightness(s_brightness);
}
void display_port_deep_sleep_pins(bool tp_awake_high) {
    (void)tp_awake_high;   /* the touch chip shares the LCD's reset line: it is held with the panel */
    gpio_reset_pin(EE_PIN_LCD_RST); gpio_set_direction(EE_PIN_LCD_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(EE_PIN_LCD_RST, 0); gpio_hold_en(EE_PIN_LCD_RST);   /* reset active-low on v1.0: 0 holds it in reset */
    gpio_reset_pin(EE_PIN_LCD_CS); gpio_set_direction(EE_PIN_LCD_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(EE_PIN_LCD_CS, 1); gpio_hold_en(EE_PIN_LCD_CS);
}
void display_port_deep_sleep_bus(void) {
    static const gpio_num_t bus[] = { EE_PIN_LCD_PCLK, EE_PIN_LCD_DATA0, EE_PIN_LCD_DATA1, EE_PIN_LCD_DATA2, EE_PIN_LCD_DATA3 };
    for (size_t i = 0; i < sizeof bus / sizeof bus[0]; i++) {
        gpio_reset_pin(bus[i]); gpio_set_direction(bus[i], GPIO_MODE_OUTPUT);
        gpio_set_level(bus[i], 0); gpio_hold_en(bus[i]);
    }
}
void display_port_deep_standby(void) {}

/* one panel row out of the frame: FIT nearest-neighbour 466 -> 360, FULL the
 * central 360 columns. PT_FB_SWAP (set for every pocket board) means the
 * frame is already in the panel's byte order: copied as-is. */
static void echoear_row(const uint16_t *fb, int py, uint16_t *out) {
    int sy = s_view == DISPLAY_VIEW_FULL ? py + FULL_OFF : (py * TANK_H) / EE_PANEL;
    if (s_inverted) sy = TANK_H - 1 - sy;
    const uint16_t *s = fb + sy * TANK_W;
    if (s_view == DISPLAY_VIEW_FULL) {
        if (!s_inverted) { memcpy(out, s + FULL_OFF, (size_t)EE_PANEL * 2); }
        else for (int x = 0; x < EE_PANEL; x++) out[x] = s[FULL_OFF + EE_PANEL - 1 - x];
    } else {
        if (!s_inverted) { for (int x = 0; x < EE_PANEL; x++) out[x] = s[(x * TANK_W) / EE_PANEL]; }
        else for (int x = 0; x < EE_PANEL; x++) out[x] = s[TANK_W - 1 - (x * TANK_W) / EE_PANEL];
    }
}

static void echoear_send(int y0, int n, const uint16_t *stripe) {
    int64_t t = esp_timer_get_time();
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, y0, EE_PANEL, y0 + n, stripe);
    s_prof_send += esp_timer_get_time() - t;
    if (err != ESP_OK) {
        static int logged;
        if (logged++ < 3) ESP_LOGE(TAG, "draw_bitmap y0=%d: %s", y0, esp_err_to_name(err));
    }
}

void display_port_flush(const uint16_t *fb) {
    if (!s_panel) return;
    int cur = 0;
    if (s_probe) {   /* the edges' colour bands, as the sh8601 port's probe */
        static const uint16_t BANDS[8] = { 0xF800, 0xFFE0, 0x07E0, 0x07FF, 0x001F, 0xF81F, 0xFFFF, 0xFC00 };
        for (int y0 = 0; y0 < EE_PANEL; y0 += STRIPE_ROWS) {
            int n = EE_PANEL - y0 < STRIPE_ROWS ? EE_PANEL - y0 : STRIPE_ROWS;
            stripe_take();
            uint16_t *stripe = s_stripe[cur];
            for (int r = 0; r < n; r++) {
                uint16_t c = BANDS[((y0 + r) / 45) & 7];
                for (int x = 0; x < EE_PANEL; x++) stripe[r * EE_PANEL + x] = c;
            }
            echoear_send(y0, n, stripe);
            cur ^= 1;
        }
        return;
    }
    for (int y0 = 0; y0 < EE_PANEL; y0 += STRIPE_ROWS) {
        int n = EE_PANEL - y0 < STRIPE_ROWS ? EE_PANEL - y0 : STRIPE_ROWS;
        stripe_take();
        uint16_t *stripe = s_stripe[cur];
        for (int r = 0; r < n; r++) echoear_row(fb, y0 + r, stripe + r * EE_PANEL);
        echoear_send(y0, n, stripe);
        cur ^= 1;
    }
    if (s_dark) { s_dark = false; dcs(0x51, &s_brightness, 1); }   /* the first whole frame is in: lit */
}
