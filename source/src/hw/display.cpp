#include "display.h"

#include <Wire.h>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_rgb.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

int LCD_W = 1024, LCD_H = 600;

namespace {
#ifdef BOARD_VIEWE50
// VIEWE UEDX80480050E-WB-B (5in 800x480): no IO expander. Touch reset = GPIO38, backlight = PWM on GPIO2, I2C on 19/20.
constexpr int PIN_SDA = 19, PIN_SCL = 20, PIN_TP_INT = -1, PIN_TP_RST = 38, PIN_BL = 2;
constexpr uint8_t CH_MODE = 0, CH_OUT = 0;
constexpr uint8_t EX_TP_RST = 1 << 1, EX_DISP = 1 << 2, EX_LCD_RST = 1 << 3, EX_SD_CS = 1 << 4;
#else
constexpr int PIN_SDA = 8, PIN_SCL = 9, PIN_TP_INT = 4;
// CH422G: each "register" is its own I2C address. 0x24 = mode (0x01 = IO0..7 are outputs), 0x38 = IO0..7 levels.
constexpr uint8_t CH_MODE = 0x24, CH_OUT = 0x38;
constexpr uint8_t EX_TP_RST = 1 << 1, EX_DISP = 1 << 2, EX_LCD_RST = 1 << 3, EX_SD_CS = 1 << 4;
#endif

struct Timing { int w, h; uint32_t pclk; int hpw, hbp, hfp, vpw, vbp, vfp; };
// Waveshare's demo (examples/ESP-IDF/09_lvgl_v9_demo, waveshare_rgb_lcd_port)
constexpr Timing T1024 = {1024, 600, 21000000, 30, 145, 170, 2, 23, 12};
constexpr Timing T800  = {800, 480, 16000000, 4, 8, 8, 4, 8, 8};
// VIEWE's lvgl_v9_demo_5inch (lcd_init_rgb.c), proven in VIEWE50_LVGL_Test
constexpr Timing TVIEWE = {800, 480, 19000000, 1, 42, 20, 10, 12, 4};

esp_lcd_panel_handle_t panel = nullptr;
SemaphoreHandle_t lvMux;
lv_obj_t *veil = nullptr;
uint8_t exio = EX_TP_RST | EX_LCD_RST | EX_SD_CS;     // backlight stays off until the first frame is drawn
uint8_t gtAddr = 0;
int gtW = 0, gtH = 0;
volatile uint32_t injectUntil = 0;
volatile int16_t injX = 0, injY = 0;

#ifdef BOARD_VIEWE50
bool chWrite(uint8_t, uint8_t) { return true; }
void exSet(uint8_t mask, bool on) {                       // same names as the Waveshare expander bits, mapped to real pins
    if (on) exio |= mask; else exio &= ~mask;
    if (mask == EX_DISP) ledcWrite(PIN_BL, on ? 255 : 0);
    else if (mask == EX_TP_RST) digitalWrite(PIN_TP_RST, on ? HIGH : LOW);
}
#else
bool chWrite(uint8_t addr, uint8_t v) {
    Wire.beginTransmission(addr);
    Wire.write(v);
    return Wire.endTransmission() == 0;
}
void exSet(uint8_t mask, bool on) {
    if (on) exio |= mask; else exio &= ~mask;
    if (!chWrite(CH_OUT, exio)) Serial.println("[lcd] CH422G write failed");
}
#endif

bool gtRead(uint16_t reg, uint8_t *buf, uint8_t len) {
    Wire.beginTransmission(gtAddr);
    Wire.write(reg >> 8); Wire.write(reg & 0xFF);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom(gtAddr, len) != len) return false;
    for (uint8_t i = 0; i < len; i++) buf[i] = Wire.read();
    return true;
}
void gtWrite8(uint16_t reg, uint8_t v) {
    Wire.beginTransmission(gtAddr);
    Wire.write(reg >> 8); Wire.write(reg & 0xFF); Wire.write(v);
    Wire.endTransmission();
}
bool gtProbe() {
    for (uint8_t a : {(uint8_t)0x5D, (uint8_t)0x14}) {
        gtAddr = a;
        uint8_t id[4];
        if (gtRead(0x8140, id, 4)) return true;
    }
    gtAddr = 0;
    return false;
}
void touchBegin() {
    // Waveshare's sequence: reset low with INT held low, then release -> address 0x5D
    if (PIN_TP_INT >= 0) pinMode(PIN_TP_INT, OUTPUT);
    exSet(EX_TP_RST, false);
    delay(100);
    if (PIN_TP_INT >= 0) digitalWrite(PIN_TP_INT, LOW);
    delay(100);
    exSet(EX_TP_RST, true);
    delay(200);
    if (PIN_TP_INT >= 0) pinMode(PIN_TP_INT, INPUT);
    for (int t = 0; t < 5 && !gtProbe(); t++) delay(100);
    if (!gtAddr) { Serial.println("[lcd] GT911 not found: touch disabled"); return; }
    uint8_t area[4] = {0};
    if (gtRead(0x8048, area, 4)) { gtW = area[0] | (area[1] << 8); gtH = area[2] | (area[3] << 8); }
}

void touchRead(lv_indev_t *, lv_indev_data_t *d) {
    static bool down = false;
    static int16_t lx = 0, ly = 0;
    if ((int32_t)(injectUntil - millis()) > 0) {            // injected test tap (serial 'T x y')
        lx = injX; ly = injY; down = true;
        d->state = LV_INDEV_STATE_PRESSED; d->point.x = lx; d->point.y = ly;
        return;
    }
    if (down && injectUntil) {                              // the injected tap just ended: release it where it was pressed
        down = false; injectUntil = 0;
        d->state = LV_INDEV_STATE_RELEASED; d->point.x = lx; d->point.y = ly;
        return;
    }
    d->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    d->point.x = lx; d->point.y = ly;
    uint8_t st;
    if (!gtAddr || !gtRead(0x814E, &st, 1) || !(st & 0x80)) return;
    down = (st & 0x0F) > 0;
    if (down) {
        uint8_t p[4];
        if (gtRead(0x8150, p, 4)) {
            const int rx = p[0] | (p[1] << 8), ry = p[2] | (p[3] << 8);
            lx = constrain(gtW > 0 ? rx * LCD_W / gtW : rx, 0, LCD_W - 1);
            ly = constrain(gtH > 0 ? ry * LCD_H / gtH : ry, 0, LCD_H - 1);
#ifdef BOARD_VIEWE50
            lx = LCD_W - 1 - lx; ly = LCD_H - 1 - ly;                 // panel is mounted upside down (rotated 180 degrees)
#endif
            static uint32_t lastLog = 0;
            if (millis() - lastLog > 700) { lastLog = millis(); Serial.printf("[touch] raw %d,%d -> %d,%d\n", rx, ry, lx, ly); }
        }
    }
    gtWrite8(0x814E, 0);
    d->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    d->point.x = lx; d->point.y = ly;
}

void flushCb(lv_display_t *disp, const lv_area_t *a, uint8_t *px) {
    esp_lcd_panel_draw_bitmap(panel, a->x1, a->y1, a->x2 + 1, a->y2 + 1, px);
    lv_display_flush_ready(disp);
}

void lvTask(void *) {
    for (;;) {
        xSemaphoreTakeRecursive(lvMux, portMAX_DELAY);
        uint32_t wait = lv_timer_handler();
        xSemaphoreGiveRecursive(lvMux);
        if (wait > 20) wait = 20;
        if (wait < 3) wait = 3;
        vTaskDelay(pdMS_TO_TICKS(wait));
    }
}
}  // namespace

void displayLock() { xSemaphoreTakeRecursive(lvMux, portMAX_DELAY); }
void displayUnlock() { xSemaphoreGiveRecursive(lvMux); }
void displayBacklight(bool on) { displayLock(); exSet(EX_DISP, on); displayUnlock(); }
void displayBrightness(int pct) {
    if (pct < 1) pct = 1; if (pct > 100) pct = 100;
    displayLock();
    if (veil) {
        if (pct >= 100) lv_obj_add_flag(veil, LV_OBJ_FLAG_HIDDEN);
        else { lv_obj_remove_flag(veil, LV_OBJ_FLAG_HIDDEN); lv_obj_set_style_bg_opa(veil, (lv_opa_t)((100 - pct) * 230 / 100), 0); }
    }
    displayUnlock();
}
uint32_t displayInactiveMs() { displayLock(); const uint32_t t = lv_display_get_inactive_time(nullptr); displayUnlock(); return t; }
bool displayTouchOk() { return gtAddr != 0; }
void displayInjectTap(int x, int y, int ms) { injX = x; injY = y; injectUntil = millis() + ms; }

void displayInit() {
    lvMux = xSemaphoreCreateRecursiveMutex();
    Wire.begin(PIN_SDA, PIN_SCL, 400000);
    Wire.setTimeOut(50);
#ifdef BOARD_VIEWE50
    pinMode(PIN_TP_RST, OUTPUT);
    ledcAttach(PIN_BL, 1000, 8);
    ledcWrite(PIN_BL, 0);                                          // backlight off until the first frame is drawn
#else
    if (!chWrite(CH_MODE, 0x01)) Serial.println("[lcd] CH422G not answering");
    exSet(0, true);
    exSet(EX_LCD_RST, false); delay(20); exSet(EX_LCD_RST, true); delay(20);
#endif
    touchBegin();

#ifdef BOARD_VIEWE50
    const Timing &t = TVIEWE;
#else
    const Timing &t = (gtW == 800 && gtH == 480) ? T800 : T1024;
#endif
    LCD_W = t.w; LCD_H = t.h;

    esp_lcd_rgb_panel_config_t cfg = {};
    cfg.clk_src = LCD_CLK_SRC_DEFAULT;
    cfg.data_width = 16;
    cfg.bits_per_pixel = 16;
#ifdef BOARD_VIEWE50
    cfg.hsync_gpio_num = 39;
    cfg.vsync_gpio_num = 41;
    cfg.de_gpio_num = 40;
    cfg.pclk_gpio_num = 42;
    cfg.disp_gpio_num = -1;
    const int data[16] = {8, 3, 46, 9, 1, 5, 6, 7, 15, 16, 4, 45, 48, 47, 21, 14};         // B0-B4, G0-G5, R0-R4
#else
    cfg.hsync_gpio_num = 46;
    cfg.vsync_gpio_num = 3;
    cfg.de_gpio_num = 5;
    cfg.pclk_gpio_num = 7;
    cfg.disp_gpio_num = -1;
    const int data[16] = {14, 38, 18, 17, 10, 39, 0, 45, 48, 47, 21, 1, 2, 42, 41, 40};   // B3-B7, G2-G7, R3-R7
#endif
    for (int i = 0; i < 16; i++) cfg.data_gpio_nums[i] = data[i];
    cfg.timings.pclk_hz = t.pclk;
    cfg.timings.h_res = t.w;
    cfg.timings.v_res = t.h;
    cfg.timings.hsync_pulse_width = t.hpw;
    cfg.timings.hsync_back_porch = t.hbp;
    cfg.timings.hsync_front_porch = t.hfp;
    cfg.timings.vsync_pulse_width = t.vpw;
    cfg.timings.vsync_back_porch = t.vbp;
    cfg.timings.vsync_front_porch = t.vfp;
    cfg.timings.flags.pclk_active_neg = 1;
    cfg.num_fbs = 1;
#ifdef BOARD_VIEWE50
    cfg.bounce_buffer_size_px = LCD_W * 20;
#else
    cfg.bounce_buffer_size_px = LCD_W * 10;
#endif
    cfg.dma_burst_size = 64;
    cfg.flags.fb_in_psram = 1;
    ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&cfg, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
#ifdef BOARD_VIEWE50
    { const esp_err_t e = esp_lcd_panel_mirror(panel, true, true); Serial.printf("[lcd] rotate 180: %s\n", esp_err_to_name(e)); }
#endif
    void *fb = nullptr;
    esp_lcd_rgb_panel_get_frame_buffer(panel, 1, &fb);
    if (fb) memset(fb, 0, (size_t)LCD_W * LCD_H * 2);

    lv_init();
    lv_tick_set_cb([]() -> uint32_t { return millis(); });
    lv_display_t *disp = lv_display_create(LCD_W, LCD_H);
    lv_display_set_flush_cb(disp, flushCb);
    const size_t bytes = (size_t)LCD_W * 24 * 2;                  // draw buffer in internal RAM; kept small, Wi-Fi needs the rest
    void *b1 = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!b1) b1 = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    lv_display_set_buffers(disp, b1, nullptr, bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);

    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, touchRead);

    veil = lv_obj_create(lv_layer_sys());                          // software dimming
    lv_obj_remove_style_all(veil);
    lv_obj_set_size(veil, LCD_W, LCD_H);
    lv_obj_set_style_bg_color(veil, lv_color_black(), 0);
    lv_obj_remove_flag(veil, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(veil, LV_OBJ_FLAG_HIDDEN);

    Serial.printf("[lcd] panel %dx%d, GT911 at 0x%02X configured for %dx%d\n", LCD_W, LCD_H, gtAddr, gtW, gtH);
    xTaskCreatePinnedToCore(lvTask, "lvgl", 12288, nullptr, 2, nullptr, 1);
    delay(120);                                                     // let the first frame be drawn
    displayBacklight(true);
}

uint16_t *displayGrabFrame() {
    void *fb = nullptr;
    esp_lcd_rgb_panel_get_frame_buffer(panel, 1, &fb);
    const size_t n = (size_t)LCD_W * LCD_H;
    uint16_t *copy = (uint16_t *)ps_malloc(n * 2);
    if (copy && fb) memcpy(copy, fb, n * 2);
    return copy;
}
