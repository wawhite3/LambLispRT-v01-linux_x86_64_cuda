// Copyright 2026 by Frobenius Norm LLC 2026-09-20 17:52:27
//
// The panel driver, separate from the camera driver so a board with a panel and no camera can
// use it.  [P231]
//
// WHAT IS GENERIC AND WHAT IS THE BOARD'S.  Everything above the ---- BOARD ----
// line is panel-model-independent: the active-panel registry and the `lcd-*` mops,
// which work through `LL_Panel` and never name a controller.  Everything below it
// belongs to one board and is guarded by that board's own macro.
//
// THE MOPS ARE REGISTERED ONLY WHERE THERE IS A PANEL.  On a board without one the
// names stay UNBOUND rather than bound to something that silently does nothing --
// an unbound name tells the caller immediately; a no-op stub makes a missing panel
// look like a working one.
#include "LambLisp.h"
#include "ll_shared_spi_bus.h"
#include <stdlib.h>                     // malloc/free -- host path for the test pattern
#if LL_ESP32S3 || LL_ESP32
  #include "esp_heap_caps.h"            // heap_caps_malloc -- PSRAM for the test pattern
#endif

//! @defgroup xmop3_panel Panel (LCD/AMOLED/RGB)
//! @ingroup xmop3
//! @brief LambLisp display-panel builtins -- board-independent.
//! @{

// ===========================================================================
// Generic: the active-panel registry
// ===========================================================================

static const LL_Panel *ll_panel_cur   = 0;     //!< the board's panel, or NULL if it has none
static bool            ll_panel_inited = false; //!< true once init() ran AND returned true

const LL_Panel *ll_panel_active(void) { return ll_panel_cur; }
bool            ll_panel_ready(void)  { return ll_panel_cur && ll_panel_inited; }
void            ll_panel_register(const LL_Panel *p) { ll_panel_cur = p; }

/*! The call the CAMERA driver makes.  It is the entire decoupling: the camera hands
    over pixels and geometry and does not know, and must not know, whether that is a
    bus transaction or a store into a framebuffer the hardware is already scanning. */
//! Defined further down, beside the AITRIP framebuffer it flushes; declared here because
//! the blit is the first writer in the file and every writer of the scanned framebuffer calls it.
void ll_panel_fb_writeback(int y, int h);

void ll_panel_blit_rgb565(Lamb &lamb, int x, int y, int w, int h, const uint16_t *src)
{
  if (!ll_panel_ready() || !src || w <= 0 || h <= 0) return;
  const LL_Panel *p = ll_panel_cur;
  if (p->model == LL_PANEL_PUSH) {
    if (p->blit) p->blit(lamb, x, y, w, h, src);
    return;
  }
  //! SCAN: there is no bus.  Store into the scanned framebuffer, clipped to the panel.
  //! Deliberately NOT a memcpy of the whole region: `src` stride is `w`, the framebuffer
  //! stride is the PANEL width, and they are equal only when the source happens to be
  //! full width -- which a camera thumbnail never is.
  //! The rows written are flushed at the end -- the scan DMA does not read our cache.
  uint16_t *fb = p->fb ? p->fb() : 0;
  if (!fb) return;
  int dw = (x + w > p->w) ? (p->w - x) : w;
  int dh = (y + h > p->h) ? (p->h - y) : h;
  if (dw <= 0 || dh <= 0) return;
  for (int r = 0; r < dh; r++) {
    const uint16_t *srow = src + (size_t) r * w;
    uint16_t       *drow = fb  + (size_t) (y + r) * p->w + x;
    for (int i = 0; i < dw; i++) drow[i] = srow[i];
  }
  ll_panel_fb_writeback(y, dh);            //!< the scan DMA does not read our cache
}

/*! Allocate the test-pattern buffer.  PSRAM on an MCU -- a 480x480 pattern is 450 KB and
    has no business in internal DMA RAM, which the band buffer and the camera line buffer are
    already competing for.  Plain malloc on a host so this file is not MCU-only. */
static void *ll_panel_alloc_pattern(size_t nbytes)
{
#if LL_ESP32S3 || LL_ESP32
  return heap_caps_malloc(nbytes, MALLOC_CAP_SPIRAM);
#else
  return malloc(nbytes);
#endif
}

//! Fill through the active panel, whichever model it is.
static void ll_panel_fill_rect(Lamb &lamb, int x, int y, int w, int h, uint16_t color)
{
  if (!ll_panel_ready()) return;
  const LL_Panel *p = ll_panel_cur;
  if (p->fill) { p->fill(lamb, x, y, w, h, color); return; }
  uint16_t *fb = (p->model == LL_PANEL_SCAN && p->fb) ? p->fb() : 0;
  if (!fb) return;
  int dw = (x + w > p->w) ? (p->w - x) : w;
  int dh = (y + h > p->h) ? (p->h - y) : h;
  for (int r = 0; r < dh; r++) {
    uint16_t *drow = fb + (size_t) (y + r) * p->w + x;
    for (int i = 0; i < dw; i++) drow[i] = color;
  }
}

// ===========================================================================
// ---- BOARD: ESP32-S3-EYE, ST7789 240x240 IPS on SPI3 (PUSH model) ----------
// ===========================================================================
#if LL_PANEL_ST7789_EYE

#include "driver/spi_master.h"          // spi_bus_initialize, SPI3_HOST, SPI_DMA_CH_AUTO
#include "esp_lcd_panel_io.h"           // esp_lcd_panel_io_spi_config_t, new_panel_io_spi
#include "esp_lcd_panel_vendor.h"       // esp_lcd_panel_dev_config_t, new_panel_st7789
#include "esp_lcd_panel_ops.h"          // reset/init/draw_bitmap/invert/disp_on_off
#include "driver/ledc.h"                // LEDC PWM -- backlight brightness (ACTIVE-LOW panel)
#include "driver/gpio.h"                // gpio_reset_pin -- free DC/CS from the UART0 console
#include "esp_heap_caps.h"

// --- LCD: ST7789 240x240 IPS on SPI3 (S3-EYE only) ---
#define EYE_LCD_HOST    SPI3_HOST
#define EYE_LCD_SCLK    21
#define EYE_LCD_MOSI    47
#define EYE_LCD_CS      44
#define EYE_LCD_DC      43
#define EYE_LCD_RST     (-1)            //!< reset not wired (tied high on the board)
#define EYE_LCD_BL      48              //!< backlight -- ACTIVE-LOW, LEDC/PWM (per esp-bsp)
#define EYE_BL_TIMER    LEDC_TIMER_1    //!< dedicated timer (camera XCLK uses LEDC_TIMER_0)
#define EYE_BL_CHANNEL  LEDC_CHANNEL_1  //!< dedicated channel (camera XCLK uses LEDC_CHANNEL_0)
#define EYE_LCD_W       240
#define EYE_LCD_H       240
#define EYE_LCD_HZ        (40 * 1000 * 1000)   //!< 40 MHz pclk
#define EYE_LCD_BAND_ROWS 16                    //!< 16-row band -> ~15 draw_bitmap calls/frame.
                                                //!< ~7.5 KB internal-DMA; halves down to 1 row if the alloc
                                                //!< is tight.  The camera's 23 KB line buffer is reserved
                                                //!< from the same pool and barely fits, so keep the LCD minimal.

static esp_lcd_panel_io_handle_t  ll_lcd_io    = 0;      //!< SPI panel-IO handle
static esp_lcd_panel_handle_t     ll_lcd_panel = 0;      //!< ST7789 panel handle
static bool                       ll_lcd_ok    = false;  //!< true once the panel is initialised
static bool                       ll_bl_ok     = false;  //!< true once the backlight LEDC is set up
static uint16_t                  *ll_lcd_band = 0;      //!< persistent internal-DMA band buffer (reserved at lcd-init)
static int                        ll_lcd_band_rows = 0; //!< rows in ll_lcd_band (EYE_LCD_BAND_ROWS, or fewer if DMA is tight)

/*
  Byte order note (RGB565):
  The OV2640 emits RGB565 in big-endian (byte-swapped) order, and
  esp_lcd_panel_draw_bitmap() ships the buffer to the panel as-is.  On this
  board the pairing lines up, so the camera frame blits directly.  If colours
  look wrong, the fix is one of: byte-swap each 16-bit pixel before blitting,
  set the panel-IO `flags.` swap option, or flip color_space RGB<->BGR below.
*/

//! Set the LCD backlight brightness (0..100 %).  On the ESP32-S3-EYE the backlight is
//! ACTIVE-LOW and PWM-driven: LEDC duty 0 = full brightness, duty 1023 = off (verified
//! against the Espressif esp-bsp bsp_display_brightness_set).  A plain digitalWrite(HIGH)
//! is therefore the DARKEST setting.  A dedicated timer
//! and channel keep this off the camera's LEDC_TIMER_0/LEDC_CHANNEL_0 (used for XCLK).
static void ll_st7789_set_brightness(Lamb &lamb, int percent)
{
  if (percent < 0)   percent = 0;
  if (percent > 100) percent = 100;
  esp_err_t e;
  if (!ll_bl_ok) {
    ledc_timer_config_t t = {};
    t.speed_mode      = LEDC_LOW_SPEED_MODE;
    t.duty_resolution = LEDC_TIMER_10_BIT;   // 10-bit -> duty 0..1023
    t.timer_num       = EYE_BL_TIMER;
    t.freq_hz         = 5000;
    t.clk_cfg         = LEDC_AUTO_CLK;
    e = ledc_timer_config(&t);
    lamb.log("[eyecam] ledc_timer_config -> %s\n", esp_err_to_name(e));
    ledc_channel_config_t ch = {};
    ch.gpio_num   = EYE_LCD_BL;
    ch.speed_mode = LEDC_LOW_SPEED_MODE;
    ch.channel    = EYE_BL_CHANNEL;
    ch.intr_type  = LEDC_INTR_DISABLE;
    ch.timer_sel  = EYE_BL_TIMER;
    ch.duty       = 0;
    ch.hpoint     = 0;
    e = ledc_channel_config(&ch);
    lamb.log("[eyecam] ledc_channel_config gpio=%d ch=%d -> %s\n",
             (int) EYE_LCD_BL, (int) EYE_BL_CHANNEL, esp_err_to_name(e));
    ll_bl_ok = true;
  }
  uint32_t duty = (1023 * (100 - percent)) / 100;   // active-low: 100% -> 0, 0% -> 1023
  e = ledc_set_duty(LEDC_LOW_SPEED_MODE, EYE_BL_CHANNEL, duty);
  lamb.log("[eyecam] ledc_set_duty %d%% duty=%d -> %s\n", percent, (int) duty, esp_err_to_name(e));
  e = ledc_update_duty(LEDC_LOW_SPEED_MODE, EYE_BL_CHANNEL);
  lamb.log("[eyecam] ledc_update_duty -> %s\n", esp_err_to_name(e));
}

//! Bring up SPI3, the ST7789 panel and the backlight.  Idempotent: the bus/panel half
//! runs once, the backlight is re-applied on every call (that is what makes a second
//! (lcd-init) a cheap way to recover a blanked screen).
static bool ll_st7789_init(Lamb &lamb)
{
  ME("::ll_st7789_init()");
  ll_try {
    esp_err_t e;
    if (!ll_lcd_ok) {
      // 0. GPIO43(DC)/44(CS) are the ESP32-S3 default UART0 console pins, and the
      //    arduino-esp32 core binds the IDF console to UART0 (CONFIG_ESP_CONSOLE_UART_
      //    DEFAULT).  While UART0 holds those pins the panel's DC/CS never reach the
      //    ST7789 -- every draw returns ESP_OK but the screen stays blank.  Reset the
      //    pins to a clean GPIO state (disconnects the UART0 signal + IO_MUX) before the
      //    panel claims them.  The factory firmware sidesteps this by running its console
      //    on USB-Serial-JTAG; we use USB-CDC, so UART0 is free to release here.
      gpio_reset_pin((gpio_num_t) EYE_LCD_DC);
      gpio_reset_pin((gpio_num_t) EYE_LCD_CS);
      lamb.log("[eyecam] freed DC=%d / CS=%d from UART0\n", (int) EYE_LCD_DC, (int) EYE_LCD_CS);

      // 1. Initialise the SPI3 bus (MOSI + SCLK only; this panel is write-only).
      spi_bus_config_t buscfg = {};
      buscfg.mosi_io_num     = EYE_LCD_MOSI;
      buscfg.miso_io_num     = -1;
      buscfg.sclk_io_num     = EYE_LCD_SCLK;
      buscfg.quadwp_io_num   = -1;
      buscfg.quadhd_io_num   = -1;
      // Sized for one band (16 rows).  Keep it modest: a full-frame (115 KB) value reserves a
      // large internal-DMA chunk that starves the camera's ~23 KB DVP line buffer (esp_camera_init
      // then fails with cam_dma_config malloc).
      buscfg.max_transfer_sz = EYE_LCD_W * EYE_LCD_BAND_ROWS * (int) sizeof(uint16_t) + 64;
      e = spi_bus_initialize(EYE_LCD_HOST, &buscfg, SPI_DMA_CH_AUTO);
      lamb.log("[eyecam] spi_bus_initialize host=%d -> %s\n", (int) EYE_LCD_HOST, esp_err_to_name(e));

      // 2. Attach the ST7789 as an SPI panel-IO device.  The bus handle is the
      //    host id cast to esp_lcd_spi_bus_handle_t (a void*), per the esp_lcd API.
      esp_lcd_panel_io_spi_config_t io_config = {};
      io_config.cs_gpio_num       = EYE_LCD_CS;
      io_config.dc_gpio_num       = EYE_LCD_DC;
      io_config.spi_mode          = 0;
      io_config.pclk_hz           = EYE_LCD_HZ;
      io_config.trans_queue_depth = 1;    // serialize: each draw_bitmap blocks until the previous band's
                                          // SPI DMA drains, so the ping-pong band buffer is safe to repack
      io_config.lcd_cmd_bits      = 8;
      io_config.lcd_param_bits    = 8;
      e = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t) EYE_LCD_HOST, &io_config, &ll_lcd_io);
      lamb.log("[eyecam] new_panel_io_spi -> %s (io=%p)\n", esp_err_to_name(e), (void *) ll_lcd_io);

      // 3. Create and initialise the ST7789 panel.
      esp_lcd_panel_dev_config_t panel_config = {};
      panel_config.reset_gpio_num = EYE_LCD_RST;
      panel_config.color_space    = ESP_LCD_COLOR_SPACE_RGB;   // BGR here if R/B look swapped
      panel_config.bits_per_pixel = 16;
      e = esp_lcd_new_panel_st7789(ll_lcd_io, &panel_config, &ll_lcd_panel);
      lamb.log("[eyecam] new_panel_st7789 -> %s (panel=%p)\n", esp_err_to_name(e), (void *) ll_lcd_panel);

      e = esp_lcd_panel_reset(ll_lcd_panel);        lamb.log("[eyecam] panel_reset -> %s\n", esp_err_to_name(e));
      delay(150);   // ST7789 needs ~120ms after (software) reset before init commands
      e = esp_lcd_panel_init(ll_lcd_panel);         lamb.log("[eyecam] panel_init -> %s\n", esp_err_to_name(e));
      delay(20);

      // The IDF-4.4 esp_lcd ST7789 driver (arduino-esp32 2.0.17) leaves the panel asleep /
      // display-off after panel_init -- so every draw returns ESP_OK but nothing shows.  The
      // IDF-6.x driver sends these itself; here we send the essential power-on sequence
      // explicitly over the version-stable low-level tx_param path.  Harmless if redundant.
      #define LL_ST7789(cmd, ...) do { \
          const uint8_t _p[] = { __VA_ARGS__ }; \
          esp_lcd_panel_io_tx_param(ll_lcd_io, (cmd), sizeof(_p) ? _p : NULL, sizeof(_p)); \
        } while (0)
      esp_lcd_panel_io_tx_param(ll_lcd_io, 0x11, NULL, 0);   // SLPOUT (sleep out)
      delay(120);
      LL_ST7789(0x3A, 0x55);                                 // COLMOD = 16-bit/pixel (RGB565)
      LL_ST7789(0x36, 0x00);                                 // MADCTL = 0 (RGB, no rotation)
      esp_lcd_panel_io_tx_param(ll_lcd_io, 0x21, NULL, 0);   // INVON (IPS panel wants inversion)
      esp_lcd_panel_io_tx_param(ll_lcd_io, 0x13, NULL, 0);   // NORON (normal display mode)
      esp_lcd_panel_io_tx_param(ll_lcd_io, 0x29, NULL, 0);   // DISPON (display on)
      delay(20);
      lamb.log("[eyecam] manual ST7789 power-on sequence sent\n");
      #undef LL_ST7789

      // Reserve the DMA band buffer NOW, before the camera claims internal DMA RAM, so every
      // later fill/blit reuses it.  A per-draw malloc fails silently once esp_camera_init has run.
      if (!ll_lcd_band) {
        // Internal DMA-capable SRAM is the scarce resource (the camera's ~23 KB line buffer and this
        // band both draw from it).  Report the budget, then take the largest band that fits by halving
        // on failure -- best refresh speed without starving the camera.
        lamb.log("[eyecam] internal-DMA free=%d largest=%d (before band)\n",
                 (int) heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                 (int) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
        for (int rows = EYE_LCD_BAND_ROWS; rows >= 1; rows = (rows > 1) ? rows / 2 : 0) {
          ll_lcd_band = (uint16_t *) heap_caps_malloc(
              (size_t) EYE_LCD_W * rows * sizeof(uint16_t), MALLOC_CAP_DMA);
          if (ll_lcd_band) { ll_lcd_band_rows = rows; break; }
        }
        //! Report the largest free block as well as the total: a claim succeeds or fails on the
        //! largest CONTIGUOUS block, so a board with 32 KB free can still fail a 23 KB request.
        lamb.log("[eyecam] LCD band buffer: %d rows @ %p (internal-DMA free now %d, largest %d)\n",
                 ll_lcd_band_rows, (void *) ll_lcd_band,
                 (int) heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                 (int) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
      }
      ll_lcd_ok = true;
    }
    // Backlight full on (active-low LEDC -- see ll_st7789_set_brightness).
    ll_st7789_set_brightness(lamb, 100);
    return true;
  }
  ll_catch();
}

//! Fill an axis-aligned rectangle with one RGB565 colour, one scanline at a time
//! (a single small DMA buffer, so a full-screen clear costs only ~480 bytes).
static void ll_st7789_fill(Lamb &lamb, int x, int y, int w, int h, uint16_t color)
{
  if (!ll_lcd_ok || !ll_lcd_band || w <= 0 || h <= 0) return;
  if (w > EYE_LCD_W) w = EYE_LCD_W;
  const int bandrows = ll_lcd_band_rows;
  const uint16_t be = (uint16_t) ((color >> 8) | (color << 8));    // ST7789 latches big-endian on the wire; esp_lcd
  for (int i = 0; i < w * bandrows; i++) ll_lcd_band[i] = be;      // sends memory order, so store byte-swapped. reuse-safe.
  for (int r = 0; r < h; r += bandrows) {
    int rows = (h - r < bandrows) ? (h - r) : bandrows;
    esp_lcd_panel_draw_bitmap(ll_lcd_panel, x, y + r, x + w, y + r + rows, ll_lcd_band);
  }
}

//! Blit a w*h RGB565 image from `src` to the panel at (x,y).  `src` may live in PSRAM
//! (e.g. a camera frame buffer), which SPI DMA CANNOT read -- so every row is copied
//! through a persistent internal-DMA bounce buffer before draw_bitmap.  This is the
//! reason a direct draw_bitmap(fb->buf) silently shows nothing.
static void ll_st7789_blit(Lamb &lamb, int x, int y, int w, int h, const uint16_t *src)
{
  if (!ll_lcd_ok || !ll_lcd_band || w <= 0 || h <= 0 || !src) return;
  const int stride = w;                       // source row stride = actual frame width
  int dw = (w > EYE_LCD_W) ? EYE_LCD_W : w;    // clamp the DRAWN width to the panel
  int dh = (h > EYE_LCD_H) ? EYE_LCD_H : h;    // clamp the DRAWN height to the panel
  const int bandrows = ll_lcd_band_rows;
  for (int r = 0; r < dh; r += bandrows) {
    int rows = (dh - r < bandrows) ? (dh - r) : bandrows;
    for (int rr = 0; rr < rows; rr++) {       // copy `rows` scanlines into the band.
      // The OV2640 fb is ALREADY big-endian RGB565, and the ST7789 (via esp_lcd, which sends memory
      // byte order) also wants big-endian -- so copy the pixels RAW, no swap.  A swap here would
      // double-swap against the fill path and scramble every varying pixel.
      const uint16_t *srow = src + (size_t) (r + rr) * stride;
      uint16_t       *drow = ll_lcd_band + (size_t) rr * dw;
      for (int i = 0; i < dw; i++) drow[i] = srow[i];
    }
    esp_lcd_panel_draw_bitmap(ll_lcd_panel, x, y + r, x + dw, y + r + rows, ll_lcd_band);
    // draw_bitmap is async fire-and-forget here (neither trans_queue_depth=1 nor on_color_trans_done
    // gate reuse in this arduino-esp32/IDF build), and we pack ~15x faster than the 40 MHz bus drains
    // -- so block for the transfer to complete before repacking the single band buffer:
    //   t = rows * width * 16bit / pclk  (+400us margin).  Busy-wait, but the whole blit still fits
    // well inside the ~46 ms camera frame interval, so it is not the throughput bottleneck.
    delayMicroseconds((uint32_t) rows * dw * 16 / (EYE_LCD_HZ / 1000000) + 400);
  }
}


//! The board's panel record.  `fb` is NULL because this is a PUSH panel -- there is no
//! framebuffer the hardware scans, and a caller that wants one must be told so rather
//! than handed a buffer that reaches no screen.
static const LL_Panel ll_panel_st7789_eye = {
  "st7789-240x240-spi3",
  EYE_LCD_W, EYE_LCD_H,
  LL_PANEL_PUSH,
  ll_st7789_init,
  ll_st7789_fill,
  ll_st7789_blit,
  0,                          //!< fb: PUSH panel, nothing to expose
  ll_st7789_set_brightness,
  0                           //!< on_off: not wired on this board (backlight is the control)
};
#endif  // LL_PANEL_ST7789_EYE

// ===========================================================================
// ---- BOARD: AITRIP / Guition ESP32-4848S040, ST7701S 480x480 (SCAN model) --
// ===========================================================================
// The SCAN half of the abstraction: the S3's LCD_CAM peripheral
// reads a PSRAM framebuffer forever at the pixel clock, so there is no bus to
// write to and `blit` is NULL.  An update is a STORE into fb(); the hardware
// finds it on the next scan.
//
// THE PANEL NEEDS TWO BUSES AND THEY ARE NOT THE SAME BUS.  A 3-wire 9-bit SPI
// (CS 39 / SCK 48 / MOSI 47, bit-banged) runs a 36-command init ONCE; after that
// the panel is driven entirely by the 16 data lines plus DE/HSYNC/VSYNC/PCLK and
// the SPI pins are never touched again.  The SD card shares SCK/MOSI, which is
// why init must finish before anything mounts it.
//
// *** THERE IS NO RESET GPIO, AND THAT IS A DEVELOPMENT CONSTRAINT, NOT A DETAIL. ***
// LCD1 pin 6 is driven by an RC power-on network (R16/C21/C22) on no GPIO.  Three
// independent sources agree: the manufacturer's schematic; the vendor's own demo,
// which passes GFX_NOT_DEFINED for RST; and that demo at runtime, which logs
// `gpio_set_level(226): GPIO output gpio_num error` five times trying to drive a
// pin that is not there.  SO A WEDGED ST7701 CANNOT BE RECOVERED IN SOFTWARE --
// not by a reboot (the module's EN resets the S3 while the panel's RC network
// stays charged), not by re-running init.  It needs POWER REMOVED.  If you are
// iterating on the init sequence, "flash, observe, adjust, re-flash" IS NOT A
// VALID LOOP; power-cycle between attempts or you will be reading the state left
// by the previous attempt and calling it the result of this one.
//! Rotation state belongs to the panel abstraction, not to one controller: `mop3_lcd_init()` is
//! generic and reads it on every panel board.  The `ait_` prefix is historical.
static int ll_ait_rotation_deg = 0;              //!< 0 or 180, set by (lcd-init [DEG]); any panel

#if LL_PANEL_ST7701_AITRIP

#include "esp_lcd_panel_rgb.h"          // esp_lcd_new_rgb_panel, esp_lcd_rgb_panel_config_t
#include "esp_lcd_panel_ops.h"          // esp_lcd_panel_reset/init/disp_on_off
#include "driver/ledc.h"                // backlight PWM
#include "esp_cache.h"                   // esp_cache_msync -- flush CPU writes out for the RGB DMA
#include "driver/gpio.h"                // bit-banged 9-bit init SPI
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define AIT_W        480
#define AIT_H        480

// Init SPI -- 3-wire 9-bit, bit-banged.  Shared with the SD card (SCK/MOSI).
#define AIT_SPI_CS   39
#define AIT_SPI_SCK  48
#define AIT_SPI_SDA  47

// RGB sync + clock
#define AIT_DE       18
#define AIT_VSYNC    17
#define AIT_HSYNC    16
#define AIT_PCLK     21
#define AIT_BL       38

/*! Timing.  From the VENDOR'S OWN DEMO (`4.0_LvglWidgets.ino`), not derived:
    hsync fp/pw/bp = 10/8/50, vsync fp/pw/bp = 10/8/20, pclk 16 MHz.
    That gives 548 x 518 total = 283,864 px/frame and **56.4 Hz**, which costs a
    SUSTAINED 26.0 MB/s of PSRAM read whether or not a pixel changed -- measured against the
    published worst-case GC pause, so do not change these timings without re-measuring it.
    NOTE the panel's own datasheet (HSD040BPN1-A00) specifies vbp=15/vfp=12 at 60 Hz
    and a 32 us line time (~17.1 MHz).  The vendor's demo uses neither exactly and
    works; these are the numbers with evidence of running on THIS board. */
/*! PIXEL CLOCK.  16 MHz, matching the published reference for this module, as do all the other
    timings here.
    The ceiling for a 16-bit RGB bus is around 40 MHz, so at 16 MHz this bus is not near a timing
    limit.  The panel's red channel ramps to full brightness over ~312 ns after a step from black
    (analog settling in its source drivers), so a red region narrower than ~7 px at 16 MHz never
    reaches full red; a slower clock spans that ramp in fewer pixels, at the cost of refresh rate
    (8 MHz: ~4.5 px, ~28 Hz). */
#define AIT_PCLK_HZ  (16 * 1000 * 1000)
//! Drive capability for the 16 RGB data lines: GPIO_DRIVE_CAP_3, the strongest (the IDF default
//! is CAP_2, ~20 mA).
#define AIT_DATA_DRIVE GPIO_DRIVE_CAP_3   //!< strongest
#define AIT_HSYNC_FP 10
#define AIT_HSYNC_PW 8
#define AIT_HSYNC_BP 50
#define AIT_VSYNC_FP 10
#define AIT_VSYNC_PW 8
#define AIT_VSYNC_BP 20

//! Data lines in BUS order, D0..D15.  Confirmed FOUR ways and they all agree: the
//! vendor's IO pin distribution xlsx, the schematic's LCD1 connector, the vendor's
//! demo source, and the demo RENDERING CORRECTLY on this panel.  The low five are
//! BLUE and the high five RED -- i.e. BGR, which is why the demo passes `true/*BGR*/`.
//! DB0 and DB12 are not wired: this is an 18-bit RGB666 panel fed 16 lines, so the
//! LSB of blue and of red are dropped.  The 5-6-5 is in the COPPER, not a setting.
static const int ait_data_gpios[16] = {
   4,  5,  6,  7, 15,          // B0..B4   (panel DB1..DB5)
   8, 20,  3, 46,  9, 10,      // G0..G5   (panel DB6..DB11)
  11, 12, 13, 14,  0           // R0..R4   (panel DB13..DB17)
};

static esp_lcd_panel_handle_t ait_panel = 0;
static uint16_t              *ait_fb    = 0;

/*! ST7701S init sequence for the 480x480 RGB panel, transcribed mechanically from the panel
    manufacturer's validated init file `ST7701S_HSD3.95IPS(HSD040BPN1)480x480_V1.0 -RGB` (marked
    "verified OK", dated 2023-05-31, shipped inside the factory archive).  166 data bytes across
    36 commands.

    THE MANUFACTURER'S OWN DRIVER CODE DISAGREES WITH THEIR VALIDATED TEXT in four places
    -- `st7701_type1_init_operations[]` in their `Arduino_ST7701_RGBPanel.h` has 0xC2 (INVSEL) as
    `31 05` against the text's `21 08`, 0xB1 bank 11 as `32` against `30`, 0xB2 bank 11 as `07`
    against `87`, and an extra bank-13 `E5 E4` write the text omits.  This table uses the DRIVER
    CODE's values in all four places, and each is marked at its row.
    0xC2 selects the inversion scheme and the text declares `Inversion : 2dot`; if you see vertical
    crosstalk at high-contrast column edges, that register is where to look first -- it is not
    affected by pixel clock or drive strength.

    DELAYS ARE PART OF THE SEQUENCE, NOT PADDING.  The 120 ms after 0x11 (sleep-out) is the
    controller's own requirement, and skipping it yields a panel that initialises "successfully"
    and shows nothing. */
typedef struct { uint8_t cmd; uint8_t n; uint16_t delay_ms; uint8_t data[16]; } ait_init_op_t;
static const ait_init_op_t ait_init_ops[] = {
  { 0xFF,  5,   0, { 0x77, 0x01, 0x00, 0x00, 0x13 } },
  { 0xEF,  1,   0, { 0x08 } },
  { 0xFF,  5,   0, { 0x77, 0x01, 0x00, 0x00, 0x10 } },
  { 0xC0,  2,   0, { 0x3B, 0x00 } },
  { 0xC1,  2,   0, { 0x0D, 0x02 } },
  { 0xC2,  2,   0, { 0x31, 0x05 } },   //!< VENDOR-CODE value; the validated text says 21 08
  { 0xCD,  1,   0, { 0x00 } },
  { 0xB0, 16,   0, { 0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F, 0xAA, 0x31, 0x18 } },
  { 0xB1, 16,   0, { 0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11, 0xA9, 0x32, 0x18 } },
  { 0xFF,  5,   0, { 0x77, 0x01, 0x00, 0x00, 0x11 } },
  { 0xB0,  1,   0, { 0x60 } },
  { 0xB1,  1,   0, { 0x32 } },         //!< VENDOR-CODE value; the validated text says 30
  { 0xB2,  1,   0, { 0x07 } },         //!< VENDOR-CODE value; the validated text says 87
  { 0xB3,  1,   0, { 0x80 } },
  { 0xB5,  1,   0, { 0x49 } },
  { 0xB7,  1,   0, { 0x85 } },
  { 0xB8,  1,   0, { 0x21 } },
  { 0xC1,  1,   0, { 0x78 } },
  { 0xC2,  1,  20, { 0x78 } },
  { 0xE0,  3,   0, { 0x00, 0x1B, 0x02 } },
  { 0xE1, 11,   0, { 0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44 } },
  { 0xE2, 12,   0, { 0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00 } },
  { 0xE3,  4,   0, { 0x00, 0x00, 0x11, 0x11 } },
  { 0xE4,  2,   0, { 0x44, 0x44 } },
  { 0xE5, 16,   0, { 0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10, 0xEF, 0xD8, 0xA0 } },
  { 0xE6,  4,   0, { 0x00, 0x00, 0x11, 0x11 } },
  { 0xE7,  2,   0, { 0x44, 0x44 } },
  { 0xE8, 16,   0, { 0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F, 0xEE, 0xD8, 0xA0 } },
  { 0xEB,  7,   0, { 0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40 } },
  { 0xEC,  2,   0, { 0x3C, 0x00 } },
  { 0xED, 16,   0, { 0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45, 0x67, 0x98, 0xBA } },
  //! VENDOR-CODE write: the vendor's shipped driver returns to bank 13 and writes E5 here; the
  //! validated text does not.
  { 0xFF,  5,   0, { 0x77, 0x01, 0x00, 0x00, 0x13 } },
  { 0xE5,  1,   0, { 0xE4 } },
  { 0xFF,  5,   0, { 0x77, 0x01, 0x00, 0x00, 0x00 } },
  { 0x3A,  1,   0, { 0x66 } },
  //! MADCTL bit 3 is the RGB/BGR selector.  The vendor's table sets it (0x08 = BGR) because their
  //! demo's graphics stack emits BGR pixels -- it passes `true/*BGR*/` to its library.  LVGL and
  //! the `lcd-*` procedures emit RGB, so with the bit set red and blue arrive exchanged: a light
  //! blue label renders brown and an amber one renders cyan.  Clearing it tells the controller to
  //! take RGB, which is what everything in this tree actually produces.
  { 0x36,  1,   0, { 0x00 } },
  //! LEAVE THE INVERSION STATE DEFINED, DO NOT INHERIT IT.  Nothing else in this sequence touches
  //! inversion, and the state survives re-init AND a warm MCU reboot (the ST7701 has no reset line
  //! the MCU can drive), so without this INVOFF `(lcd-reinit)` could not clear an inverted panel.
  //! An init that sets MOST of a chip's state reads as if it sets ALL of it.
  { 0x20,  0,   0, {  } },
  { 0x11,  0, 120, {  } },
  { 0x29,  0,  20, {  } },
};

/*! One 9-bit word on the 3-wire SPI: DCX then 8 data bits, MSB first.
    DCX = 0 selects COMMAND, 1 selects DATA -- there is no separate D/C pin, which is
    the whole point of "3-wire".  Bit-banged because this runs 36 times at boot and
    never again; a DMA SPI device here would cost setup and a pin conflict with the SD
    card for no gain. */
static void ait_spi9(bool is_data, uint8_t byte)
{
  gpio_set_level((gpio_num_t) AIT_SPI_SCK, 0);
  gpio_set_level((gpio_num_t) AIT_SPI_SDA, is_data ? 1 : 0);
  gpio_set_level((gpio_num_t) AIT_SPI_SCK, 1);
  for (int i = 7; i >= 0; i--) {
    gpio_set_level((gpio_num_t) AIT_SPI_SCK, 0);
    gpio_set_level((gpio_num_t) AIT_SPI_SDA, (byte >> i) & 1);
    gpio_set_level((gpio_num_t) AIT_SPI_SCK, 1);
  }
}

//! ROTATION: 0 and 180 degrees only, set in the controller's own scan direction
//! (`ait_send_rotation`), never by rotating pixels in software -- LVGL's software rotation costs a
//! pass over the framebuffer every frame.  It is needed because the board's ANTENNA is
//! directional, so the orientation that is right for the radio is not necessarily the one that is
//! right for the viewer, and the cheap one to change is the image.
//!
//! 90 and 270 ARE REFUSED RATHER THAN APPROXIMATED.  They need a row/column exchange, and while
//! this panel is square so the geometry survives, the framebuffer stride and LVGL's notion of
//! width/height do not follow it, so the result would be a scrambled image from a call that
//! returned success.  Refusing names the limit; guessing hides it.

/*! Send one 3-wire op: CS low, command byte, data bytes, CS high. */
static void ait_spi9_op(uint8_t cmd, const uint8_t *data, int n)
{
  gpio_set_level((gpio_num_t) AIT_SPI_CS, 0);
  ait_spi9(false, cmd);
  for (int j = 0; j < n; j++) ait_spi9(true, data[j]);
  gpio_set_level((gpio_num_t) AIT_SPI_CS, 1);
}

/*! ROTATION ON A DPI PANEL IS NOT MADCTL MX/MY, AND WRITING THOSE BITS DOES NOTHING.

    WHY MX/MY CANNOT WORK HERE.  They reorder GRAM ADDRESSING, which is what the MCU writes through
    on the DBI interface.  This panel runs DPI: pixels stream in on 16 parallel lines at the pixel
    clock and never enter GRAM, so there is no addressing for those bits to reorder.  Scan direction
    in DPI mode is a property of the GATE and SOURCE drivers, and lives in Command2 BK1.

    THE SEQUENCE IS THE VENDOR'S, VERBATIM -- `Arduino_ST7701_RGBPanel::setRotation`:

        rotation 0:    bank1, 0xC7 = 0x00   then bank0, 0x36 = 0x00
        rotation 180:  bank1, 0xC7 = 0x04   then bank0, 0x36 = 0x10   (bit 4 = ML, NOT MX/MY)

    Note the two registers live in DIFFERENT BANKS, which is why this cannot be a one-byte
    substitution inside `ait_init_ops[]`: it has to carry its own bank switches.

    It is sent AFTER the init table, as the vendor does -- their `begin()` runs the table and then
    calls `setRotation`.  The table's own `0x36` stays at its static 0x00 and this overrides it. */
static void ait_send_rotation(Lamb &lamb, int deg)
{
  static const uint8_t bank1[5] = { 0x77, 0x01, 0x00, 0x00, 0x10 };
  static const uint8_t bank0[5] = { 0x77, 0x01, 0x00, 0x00, 0x00 };
  const bool    flip   = (deg == 180);
  const uint8_t c7     = flip ? 0x04 : 0x00;   //!< gate scan direction (Y)
  const uint8_t madctl = flip ? 0x10 : 0x00;   //!< line address order (X) + colour order
  ait_spi9_op(0xFF, bank1, 5);
  ait_spi9_op(0xC7, &c7, 1);
  ait_spi9_op(0xFF, bank0, 5);
  ait_spi9_op(0x36, &madctl, 1);
  AsciiConverter a1, a2, a3;
  lamb.log("[panel] rotation %s deg: C7=0x%s MADCTL=0x%s\n",
           a1.dec((LL_int32) deg), a2.hex((Word_t) c7), a3.hex((Word_t) madctl));
}

/*! Send the controller's initialisation table over the 3-wire serial link.

    THIS FUNCTION SHARES ITS CLOCK AND DATA PINS WITH THE SD CARD SOCKET, and
    that is the reason for the lock below -- see ll_shared_spi_bus.h, which
    carries the full argument, and the matching note in ll_xmop3_SD.cpp.
    `AIT_SPI_SCK` and `AIT_SPI_SDA` are also the card's clock and command lines
    on this board.  Bit-banging them while a card transfer is in flight corrupts
    both, and the symptom is either a card I/O error or a scrambled panel --
    neither of which names the other subsystem.

    IT IS SAFE IN ORDINARY OPERATION WITHOUT THE LOCK, which is exactly why the
    lock is easy to leave out: this table goes out once at startup, before
    anything has mounted a card.  The hazard is that re-initialising the panel
    is a legitimate RUNTIME operation and a card transfer may be in flight when
    it is requested.

    WHEN NO CARD SOCKET IS COMPILED IN the take/give pair are inline no-ops, so
    boards without the SD feature are completely unaffected.

    IT PROCEEDS ON A TIMEOUT RATHER THAN REFUSING.  A panel that declines to
    initialise is a board with no display, which is a worse outcome than a
    small risk of one corrupt transfer -- and the caller here cannot report a
    refusal to anyone who can act on it.  The SD side makes the opposite choice
    for the same reason: it CAN report, so it refuses.
*/
static void ait_send_init(Lamb &lamb)
{
    const int n = (int) (sizeof(ait_init_ops) / sizeof(ait_init_ops[0]));
  const bool bus = ll_spi_bus_take("panel-init", 2000);
  if (!bus) lamb.log("ST7701S init: shared SPI bus busy -- proceeding anyway, see ll_shared_spi_bus.h\n");
  lamb.log("ST7701S init: %s commands\n", ascii.dec((LL_int32) n));
  for (int i = 0; i < n; i++) {
    const ait_init_op_t *op = &ait_init_ops[i];
    gpio_set_level((gpio_num_t) AIT_SPI_CS, 0);
    ait_spi9(false, op->cmd);
    //! The table sends a static 0x36 = 0x00 (MX/MY do nothing on a DPI panel); `ait_send_rotation()`
    //! sets the real scan direction afterwards, in two registers in two banks, as the vendor does.
    for (int j = 0; j < op->n; j++) ait_spi9(true, op->data[j]);
    gpio_set_level((gpio_num_t) AIT_SPI_CS, 1);
    if (op->delay_ms) vTaskDelay(pdMS_TO_TICKS(op->delay_ms));
  }
  ait_send_rotation(lamb, ll_ait_rotation_deg);   //!< after the table, as the vendor does
  if (bus) ll_spi_bus_give("panel-init");
}

static void ait_set_brightness(Lamb &lamb, int percent)
{
  if (percent < 0)   percent = 0;
  if (percent > 100) percent = 100;
  //! ACTIVE HIGH here, unlike the S3-EYE's active-low backlight -- and unlike it,
  //! IO38 does not drive an LED directly: it is BL_CTR into the FEEDBACK node of a
  //! boost regulator (U5).  So brightness is NOT linear in duty cycle, and a
  //! calibration curve belongs here if anyone ever needs real photometric steps.
  ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t) ((percent * 8191) / 100));
  ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static uint16_t *ait_framebuffer(void) { return ait_fb; }

/*! PUSH CPU WRITES OUT TO PSRAM, BECAUSE THE SCAN DMA DOES NOT READ OUR CACHE.
    The framebuffer lives in PSRAM (`cfg.flags.fb_in_psram`) and the RGB peripheral fetches it by
    DMA.  A CPU store lands in cache and reaches PSRAM whenever the cache feels like it, so the
    scan can read a line the CPU has already "written" and get the PREVIOUS contents.

    The manufacturer's driver does the same after every framebuffer write.  A CPU read-back (as
    `lvgl-fb-pixel` does) goes through the same cache, so it cannot show this fault.

    Flushes the whole SPAN OF ROWS touched, not the exact rectangle: rows are contiguous in the
    framebuffer, so one range covers them, and over-flushing costs time rather than correctness.
    UNALIGNED is set because a caller's y/h are arbitrary and the sync must not be refused for
    landing off a cache-line boundary -- a refused flush is the silent version of this whole bug. */
static void ait_fb_writeback(Lamb &lamb, int y, int h)
{
  if (!ait_fb || h <= 0) return;
  if (y < 0) { h += y; y = 0; }
  if (y + h > AIT_H) h = AIT_H - y;
  if (h <= 0) return;
  void        *addr  = (void *) (ait_fb + (size_t) y * AIT_W);
  const size_t nbyte = (size_t) h * AIT_W * sizeof(uint16_t);
  const esp_err_t rc = esp_cache_msync(addr, nbyte,
                                       ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
  if (rc != ESP_OK) {
    //! SAY SO RATHER THAN DEGRADE QUIETLY: a refused flush leaves the scan reading stale lines.
    static bool moaned = false;
    if (!moaned) { moaned = true; lamb.log("ST7701S: cache msync REFUSED (%s) -- scan may read stale lines\n",
                                           ascii.dec((LL_int32) rc)); }
  }
}

static void ait_fill(Lamb &lamb, int x, int y, int w, int h, uint16_t color)
{
  if (!ait_fb) return;                       //!< guard BEFORE any scaffolding -- nothing to unwind
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > AIT_W) w = AIT_W - x;
  if (y + h > AIT_H) h = AIT_H - y;
  /*! NO BYTE SWAP: the RGB peripheral fetches the 16-bit word and drives the data lines with it as
      stored, the same convention LVGL uses for this framebuffer. */
  for (int r = 0; r < h; r++) {
    uint16_t *row = ait_fb + (size_t) (y + r) * AIT_W + x;
    for (int c = 0; c < w; c++) row[c] = color;
  }
  ait_fb_writeback(lamb, y, h);
}

static void ait_on_off(Lamb &lamb, bool on)
{
  if (ait_panel) esp_lcd_panel_disp_on_off(ait_panel, on);
}

static bool ait_init(Lamb &lamb)
{
  bool res = true;                           //!< SINGLE EXIT
    if (ait_panel) return true;                //!< idempotent, and nothing acquired yet

  // --- backlight OFF first, so a half-initialised panel is not shown ---
  ledc_timer_config_t lt = {};
  lt.speed_mode = LEDC_LOW_SPEED_MODE; lt.duty_resolution = LEDC_TIMER_13_BIT;
  lt.timer_num  = LEDC_TIMER_0;        lt.freq_hz = 5000; lt.clk_cfg = LEDC_AUTO_CLK;
  ledc_timer_config(&lt);
  ledc_channel_config_t lc = {};
  lc.gpio_num = AIT_BL; lc.speed_mode = LEDC_LOW_SPEED_MODE; lc.channel = LEDC_CHANNEL_0;
  lc.timer_sel = LEDC_TIMER_0; lc.duty = 0; lc.hpoint = 0;
  ledc_channel_config(&lc);

  // --- 3-wire init SPI, bit-banged.  CS idles high. ---
  gpio_config_t io = {};
  io.mode = GPIO_MODE_OUTPUT;
  io.pin_bit_mask = (1ULL << AIT_SPI_CS) | (1ULL << AIT_SPI_SCK) | (1ULL << AIT_SPI_SDA);
  gpio_config(&io);
  gpio_set_level((gpio_num_t) AIT_SPI_CS, 1);
  gpio_set_level((gpio_num_t) AIT_SPI_SCK, 1);
  ait_send_init(lamb);

  // --- the RGB peripheral: it owns the framebuffer and scans it forever ---
  esp_lcd_rgb_panel_config_t cfg = {};
  cfg.clk_src            = LCD_CLK_SRC_DEFAULT;
  cfg.data_width         = 16;
  cfg.bits_per_pixel     = 16;
  cfg.num_fbs            = 1;              //!< ONE buffer, deliberately: a second one
                                           //!< costs another 460,800 B AND doubles the scan-side
                                           //!< PSRAM pressure, which is measured against a
                                           //!< PUBLISHED GC pause figure.  Do not raise this
                                           //!< until that measurement has been re-run.
  cfg.psram_trans_align  = 64;
  /*! BOUNCE BUFFERS PREVENT SCAN DESYNC.  With `fb_in_psram` and no bounce buffer, the LCD's DMA
      fetches every pixel straight from PSRAM at the pixel clock.  Any contention on that bus -- the
      CPU, the collector walking a PSRAM heap, WiFi -- starves the LCD FIFO, and an underrun shows as
      FLICKER that looks like a bad cable, panel or timing rather than a bandwidth problem.  A bounce
      buffer decouples the two: the DMA fills a small INTERNAL-DRAM buffer from PSRAM in bursts and
      the LCD drains that.

      20 ROWS (W*20): the IDF allocates TWO buffers of this size in internal DRAM, 38,400 B in all.
      0 flickers; larger sizes leave too little internal DRAM.  If flicker returns under load, this
      is the first lever.  It has no effect on the red-edge artefact (see AIT_PCLK_HZ), and a second
      framebuffer addresses tearing, not this. */
  cfg.bounce_buffer_size_px = AIT_W * 20;   //!< see the block above; bigger is not better here
  cfg.de_gpio_num        = AIT_DE;
  cfg.pclk_gpio_num      = AIT_PCLK;
  cfg.vsync_gpio_num     = AIT_VSYNC;
  cfg.hsync_gpio_num     = AIT_HSYNC;
  cfg.disp_gpio_num      = -1;             //!< no DISP pin on this board
  for (int i = 0; i < 16; i++) cfg.data_gpio_nums[i] = ait_data_gpios[i];
  cfg.timings.pclk_hz           = AIT_PCLK_HZ;
  cfg.timings.h_res             = AIT_W;
  cfg.timings.v_res             = AIT_H;
  cfg.timings.hsync_front_porch = AIT_HSYNC_FP;
  cfg.timings.hsync_pulse_width = AIT_HSYNC_PW;
  cfg.timings.hsync_back_porch  = AIT_HSYNC_BP;
  cfg.timings.vsync_front_porch = AIT_VSYNC_FP;
  cfg.timings.vsync_pulse_width = AIT_VSYNC_PW;
  cfg.timings.vsync_back_porch  = AIT_VSYNC_BP;
  //! Latch on the NEGATIVE pclk edge.  The vendor's library defaults to 0; both settings render
  //! identically on this board.
  cfg.timings.flags.pclk_active_neg = 1;
  cfg.flags.fb_in_psram  = 1;              //!< 460,800 B will not fit internal DRAM

  //! Hand the reservation back so THIS allocation lands in the hole the installer held.
  //! Releasing later, or not at all, would leave the panel allocating from a pool LambLisp has
  //! already picked over -- which is the state this whole reservation exists to prevent.
  ll_fastram_release("panel-scan");            //!< the bounce buffers land in THIS hole
  esp_err_t err = esp_lcd_new_rgb_panel(&cfg, &ait_panel);
  if (err != ESP_OK) {
    lamb.log("ST7701S: esp_lcd_new_rgb_panel failed (%s)\n", ascii.dec((LL_int32) err));
    ait_panel = 0;
    res = false;
  }
  if (res && esp_lcd_panel_init(ait_panel) != ESP_OK) {
    lamb.log("ST7701S: esp_lcd_panel_init failed\n");
    res = false;
  }
  /*! DATA-BUS DRIVE STRENGTH, SET AFTER THE PERIPHERAL HAS CLAIMED THE PINS.
      `esp_lcd_new_rgb_panel` configures these GPIOs itself, so anything set BEFORE it is
      overwritten and the change reads as having no effect.  It must come after panel init. */
  if (res) {
    for (int i = 0; i < 16; i++)
      gpio_set_drive_capability((gpio_num_t) ait_data_gpios[i], AIT_DATA_DRIVE);
    lamb.log("ST7701S: data-bus drive capability set to %s\n",
             ascii.dec((LL_int32) AIT_DATA_DRIVE));
  }
  if (res) {
    void *fb0 = 0;
    if (esp_lcd_rgb_panel_get_frame_buffer(ait_panel, 1, &fb0) != ESP_OK || !fb0) {
      lamb.log("ST7701S: no framebuffer returned\n");
      res = false;
    }
    else ait_fb = (uint16_t *) fb0;
  }
  if (res) {
    ait_fill(lamb, 0, 0, AIT_W, AIT_H, 0x0000);   //!< black before the backlight comes up
    ait_set_brightness(lamb, 100);
    /*! RE-SYNC THE SCAN ONCE, HERE, BECAUSE BRINGING THE PANEL UP IS ITSELF A STARVING EVENT.
        If the RGB DMA is ever starved, the scan loses its place and the picture stays displaced --
        see `(lcd-restart)`.  Bring-up starves it reliably (the framebuffer is being allocated and
        first filled just as the scan starts), so without this the displacement appears on every
        cold boot.  The driver defers the restart to the next VSYNC, so the picture snaps back at a
        frame boundary instead of tearing further. */
    esp_lcd_rgb_panel_restart(ait_panel);
    lamb.log("ST7701S 480x480 RGB up: %s Hz pclk, fb in PSRAM\n", ascii.dec((LL_int32) AIT_PCLK_HZ));
  }
  return res;                                     //!< SINGLE EXIT
}

/*! The board's panel record.  `blit` is NULL because this is a SCAN panel -- there is
    no bus transaction to make.  A caller that wants pixels on screen takes fb() and
    stores into it, which is exactly what a camera-rectangle overlay needs and why
    `ll_panel_blit_rgb565` can serve both models from one call. */
static const LL_Panel ll_panel_st7701_aitrip = {
  "st7701s-480x480-par16",
  AIT_W, AIT_H,
  LL_PANEL_SCAN,
  ait_init,
  ait_fill,
  0,                          //!< blit: SCAN panel, there is no bus to push to
  ait_framebuffer,
  ait_set_brightness,
  ait_on_off
};
#endif  // LL_PANEL_ST7701_AITRIP

// ===========================================================================
// ---- BOARD: a desktop window, drawn with SDL2 (PUSH model) -----------------
// ===========================================================================
// The bus is the window.  `blit` stores pixels into a shadow framebuffer and copies the changed
// rows to an SDL texture; the window is presented at most once per `ll_sdl_present_ms`, so a
// partial LVGL repaint arriving as ten small flushes costs one present, not ten.  The shadow is
// also what `lcd-snapshot` writes, so a snapshot shows exactly what the window shows.
// The window size is chosen at run time, `(lcd-init 0 W H)`, before the window exists.
#if LL_PANEL_SDL

#include <SDL.h>

static SDL_Window   *ll_sdl_win  = 0;
static SDL_Renderer *ll_sdl_ren  = 0;
static SDL_Texture  *ll_sdl_tex  = 0;
static uint16_t     *ll_sdl_fb   = 0;      //!< shadow of the window, RGB565, w*h
static bool          ll_sdl_quit = false;  //!< the window's close button was pressed
static int           ll_sdl_mx = 0, ll_sdl_my = 0;
/*! THE SHADOW AND THE TEXTURE ARE ALLOCATED ONCE, AT THE LARGEST CANVAS THE WINDOW MAY REACH,
    AND ARE NEVER REALLOCATED.  A resize then changes only how much of them is drawn and
    presented: it cannot fail for want of memory, and it cannot free a buffer a flush is still
    inside.  Rows are `ll_sdl_stride` pixels apart whatever the panel's current width is -- do
    NOT use the panel's width as a row pitch. */
static int           ll_sdl_stride = 0;   //!< shadow row pitch IN PIXELS: the maximum width
static int           ll_sdl_max_h  = 0;   //!< rows allocated
static int           ll_sdl_pend_w = 0, ll_sdl_pend_h = 0; //!< a resize awaiting a safe point
static bool          ll_sdl_down = false;
static bool          ll_sdl_latched = false; //!< a press not yet reported, so a quick click is kept
static uint32_t      ll_sdl_last_present = 0;
static bool          ll_sdl_dirty = false;
static const uint32_t ll_sdl_present_ms = 15;

static bool ll_sdl_init(Lamb &lamb);
static void ll_sdl_fill(Lamb &lamb, int x, int y, int w, int h, uint16_t color);
static void ll_sdl_blit(Lamb &lamb, int x, int y, int w, int h, const uint16_t *src);
static bool ll_sdl_pointer(int *x, int *y, bool *pressed);
static bool ll_sdl_set_size(int w, int h);
static bool ll_sdl_snapshot(const char *path);
static void ll_sdl_present(void);

//! Not const: the size is set at run time, which is the one way this panel differs from a chip.
static LL_Panel ll_panel_sdl = {
  "sdl-window", 1024, 640, LL_PANEL_PUSH,
  ll_sdl_init, ll_sdl_fill, ll_sdl_blit, 0, 0, 0,
  ll_sdl_pointer, ll_sdl_set_size, ll_sdl_snapshot
};

static bool ll_sdl_set_size(int w, int h)
{
  bool res = false;
  if (!ll_sdl_win && w >= 64 && h >= 64 && w <= 8192 && h <= 8192) {
    ll_panel_sdl.w = w; ll_panel_sdl.h = h; res = true;
  }
  return res;
}

static bool ll_sdl_init(Lamb &lamb)
{
  bool res = false;
  if (SDL_Init(SDL_INIT_VIDEO) != 0) {
    lamb.log("[panel] sdl: SDL_Init failed: %s\n", SDL_GetError());
  }
  else {
    const int w = ll_panel_sdl.w, h = ll_panel_sdl.h;
    //! Size the canvas to the DESKTOP, so the window can be grown to anything this screen can
    //! show without a reallocation.  A desktop mode we cannot read falls back to a size above
    //! any window dragged out by hand.
    SDL_DisplayMode dm;
    int maxw = 2560, maxh = 1600;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0) {
      if (dm.w > maxw) maxw = dm.w;
      if (dm.h > maxh) maxh = dm.h;
    }
    if (maxw < w) maxw = w;
    if (maxh < h) maxh = h;
    ll_sdl_stride = maxw; ll_sdl_max_h = maxh;
    ll_sdl_win = SDL_CreateWindow("LambLisp", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                  w, h, SDL_WINDOW_RESIZABLE);
    if (ll_sdl_win) ll_sdl_ren = SDL_CreateRenderer(ll_sdl_win, -1, 0);
    if (ll_sdl_ren) ll_sdl_tex = SDL_CreateTexture(ll_sdl_ren, SDL_PIXELFORMAT_RGB565,
                                                   SDL_TEXTUREACCESS_STREAMING, maxw, maxh);
    ll_sdl_fb = (uint16_t *) calloc((size_t) maxw * (size_t) maxh, sizeof(uint16_t));
    if (!ll_sdl_win || !ll_sdl_ren || !ll_sdl_tex || !ll_sdl_fb) {
      lamb.log("[panel] sdl: window %dx%d could not be created: %s\n", w, h, SDL_GetError());
    }
    else res = true;
  }
  return res;
}

//! Copy the shadow rows y..y+h-1 to the texture, and present if the last present is old enough.
static void ll_sdl_update(int y, int h, bool force)
{
  if (!ll_sdl_tex) return;
  const int W = ll_panel_sdl.w;
  SDL_Rect r = { 0, y, W, h };
  SDL_UpdateTexture(ll_sdl_tex, &r, ll_sdl_fb + (size_t) y * ll_sdl_stride,
                    ll_sdl_stride * (int) sizeof(uint16_t));
  ll_sdl_dirty = true;
  const uint32_t now = SDL_GetTicks();
  if (force || now - ll_sdl_last_present >= ll_sdl_present_ms) {
    ll_sdl_present();
    SDL_RenderPresent(ll_sdl_ren);
    ll_sdl_last_present = now;
    ll_sdl_dirty = false;
  }
}

/*! Present the live part of the canvas at 1:1.  The texture is canvas-sized and the window is
    panel-sized, so both rects are given explicitly: with a NULL destination SDL would STRETCH
    the copy to the window, which is the one thing a resize here must not do. */
static void ll_sdl_present(void)
{
  const SDL_Rect src = { 0, 0, ll_panel_sdl.w, ll_panel_sdl.h };
  SDL_RenderClear(ll_sdl_ren);
  SDL_RenderCopy(ll_sdl_ren, ll_sdl_tex, &src, &src);
  SDL_RenderPresent(ll_sdl_ren);
  ll_sdl_last_present = SDL_GetTicks();
  ll_sdl_dirty = false;
}

//! Clip a rectangle to the window; false if nothing is left.
static bool ll_sdl_clip(int &x, int &y, int &w, int &h, int &sx, int &sy)
{
  sx = 0; sy = 0;
  if (x < 0) { sx = -x; w += x; x = 0; }
  if (y < 0) { sy = -y; h += y; y = 0; }
  if (x + w > ll_panel_sdl.w) w = ll_panel_sdl.w - x;
  if (y + h > ll_panel_sdl.h) h = ll_panel_sdl.h - y;
  return w > 0 && h > 0;
}

static void ll_sdl_fill(Lamb &lamb, int x, int y, int w, int h, uint16_t color)
{
  (void) lamb;
  int sx, sy;
  if (!ll_sdl_fb || !ll_sdl_clip(x, y, w, h, sx, sy)) return;
  for (int r = 0; r < h; r++) {
    uint16_t *d = ll_sdl_fb + (size_t) (y + r) * ll_sdl_stride + x;
    for (int i = 0; i < w; i++) d[i] = color;
  }
  ll_sdl_update(y, h, false);
}

static void ll_sdl_blit(Lamb &lamb, int x, int y, int w, int h, const uint16_t *src)
{
  (void) lamb;
  const int stride = w;
  int sx, sy;
  if (!ll_sdl_fb || !src || !ll_sdl_clip(x, y, w, h, sx, sy)) return;
  for (int r = 0; r < h; r++) {
    const uint16_t *s = src + (size_t) (r + sy) * stride + sx;
    uint16_t       *d = ll_sdl_fb + (size_t) (y + r) * ll_sdl_stride + x;
    for (int i = 0; i < w; i++) d[i] = s[i];
  }
  ll_sdl_update(y, h, false);
}

/*! Drain the window's event queue.  Called by LVGL's input poll on every refresh, so it is also
    what keeps the window responsive; it presents a frame left pending by the rate limit. */
static bool ll_sdl_pointer(int *x, int *y, bool *pressed)
{
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    switch (e.type) {
      case SDL_QUIT:            ll_sdl_quit = true; break;
      case SDL_MOUSEMOTION:     ll_sdl_mx = e.motion.x; ll_sdl_my = e.motion.y; break;
      case SDL_MOUSEBUTTONDOWN: if (e.button.button == SDL_BUTTON_LEFT) ll_sdl_down = ll_sdl_latched = true;
                                ll_sdl_mx = e.button.x; ll_sdl_my = e.button.y; break;
      case SDL_MOUSEBUTTONUP:   if (e.button.button == SDL_BUTTON_LEFT) ll_sdl_down = false;
                                ll_sdl_mx = e.button.x; ll_sdl_my = e.button.y; break;
      case SDL_WINDOWEVENT:     if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                                  //! RECORD ONLY -- this runs inside `lv_timer_handler`.  The
                                  //! canvas is resized by ll_panel_poll_resize(), between renders.
                                  ll_sdl_pend_w = e.window.data1;
                                  ll_sdl_pend_h = e.window.data2;
                                }
                                if (ll_sdl_ren) ll_sdl_dirty = true;
                                break;
      default: break;
    }
  }
  if (ll_sdl_dirty && ll_sdl_ren) {
    ll_sdl_present();
    ll_sdl_last_present = SDL_GetTicks();
    ll_sdl_dirty = false;
  }
  if (x) *x = ll_sdl_mx;
  if (y) *y = ll_sdl_my;
  /*! A press and its release can both arrive between two polls when the program's loop is busy;
      reporting only the current state would then lose the click.  So a press is reported at least
      once, and the release on the next poll. */
  if (pressed) *pressed = ll_sdl_down || ll_sdl_latched;
  ll_sdl_latched = false;
  return ll_sdl_quit;
}

//! Write the shadow framebuffer as a BMP.  What the window shows, pixel for pixel.
static bool ll_sdl_snapshot(const char *path)
{
  bool res = false;
  if (ll_sdl_fb && path) {
    SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormatFrom(ll_sdl_fb, ll_panel_sdl.w, ll_panel_sdl.h,
                                                         16, ll_panel_sdl.w * 2,
                                                         SDL_PIXELFORMAT_RGB565);
    if (sf) { res = (SDL_SaveBMP(sf, path) == 0); SDL_FreeSurface(sf); }
  }
  return res;
}

/*! Take a window resize, if one arrived, and make the CANVAS match it -- the content keeps its
    size and more of it becomes visible.  ENTRY: called where nothing is mid-render.  EXIT: true
    with the new size written when the panel changed; no buffer was reallocated. */
bool ll_panel_poll_resize(int *w, int *h)
{
  bool res = false;
  if (ll_sdl_pend_w > 0 && ll_sdl_pend_h > 0) {
    int nw = ll_sdl_pend_w, nh = ll_sdl_pend_h;
    ll_sdl_pend_w = 0; ll_sdl_pend_h = 0;
    if (nw > ll_sdl_stride) nw = ll_sdl_stride;   //!< clamp to what was allocated
    if (nh > ll_sdl_max_h)  nh = ll_sdl_max_h;
    if (nw >= 64 && nh >= 64 && (nw != ll_panel_sdl.w || nh != ll_panel_sdl.h)) {
      ll_panel_sdl.w = nw; ll_panel_sdl.h = nh;
      if (w) *w = nw;
      if (h) *h = nh;
      ll_sdl_dirty = true;
      res = true;
    }
  }
  return res;
}
#endif  // LL_PANEL_SDL

#if !LL_PANEL_SDL
//! No window on this target, so nothing can resize and the graphics layer's poll is a no-op.
bool ll_panel_poll_resize(int *, int *) { return false; }
#endif

// ===========================================================================
// Generic: the `lcd-*` mops.  These name no controller and no bus.
// ===========================================================================
#if LL_PANEL

/*! (lcd-init [DEGREES [W H]]) -> #t / #f.  Bring up the board's panel.

    DEGREES is 0 (default) or 180; 90 and 270 are refused.  W and H choose the size of a panel whose
    size is not fixed by hardware, such as the desktop window of the Linux GUI build:
    `(lcd-init 0 1280 800)`.  A hardware panel refuses a size.

    On a panel that is already up this returns #t and changes nothing, the rotation included.  Use
    `(lcd-rotate 180)` to turn a running panel, `(lcd-reinit)` to send the controller's registers
    again, or `(lcd-restart)` to realign a shifted picture. */
LL_MOP3_ARGV(lcd_init)
{
  ME("::mop3_lcd_init()"); LL_ARGV_ARITY(0, 3);
  ll_try {
    const LL_Panel *p = ll_panel_active();
    if (!p) return HASHF;                       //!< no panel on this board: say so, do not pretend
    if (nargs > 0) {
      const LL_int32 deg = argv[0]->mustbe_int32();
            if (deg != 0 && deg != 180) {
        lamb.log("[panel] lcd-init: rotation %s unsupported -- only 0 and 180; leaving at %s\n",
                 ascii.dec(deg), AsciiConverter().dec((LL_int32) ll_ait_rotation_deg));
        return HASHF;                           //!< refuse loudly; do NOT silently use 0
      }
      if (ll_panel_ready() && (int) deg != ll_ait_rotation_deg)
        lamb.log("[panel] lcd-init: panel already up -- rotation %s NOT applied, reboot to change\n",
                 ascii.dec(deg));
      ll_ait_rotation_deg = (int) deg;
      //! (lcd-init DEG W H): a size, for a panel whose size is not fixed by hardware.
      if (nargs > 1) {
        const LL_int32 w = argv[1]->mustbe_int32();
        const LL_int32 h = (nargs > 2) ? argv[2]->mustbe_int32() : 0;
        if (ll_panel_ready()) {
          lamb.log("[panel] lcd-init: panel already up -- size %sx%s NOT applied\n",
                   AC().dec(w), AC().dec(h));
        }
        else if (!p->set_size || !p->set_size((int) w, (int) h)) {
          lamb.log("[panel] lcd-init: %s cannot be sized to %sx%s\n", p->name, AC().dec(w), AC().dec(h));
          return HASHF;                         //!< refuse loudly; do NOT open at another size
        }
      }
    }
    if (!ll_panel_ready()) ll_panel_inited = p->init ? p->init(lamb) : false;
    lamb.log("[panel] %s %dx%d %s -> %s\n", p->name, p->w, p->h,
             (p->model == LL_PANEL_PUSH) ? "push" : "scan",
             ll_panel_inited ? "ready" : "FAILED");
    return ll_panel_inited ? HASHT : HASHF;
  }
  ll_catch();
}

/*! (lcd-reinit [DEGREES]) -> #t / #f.  Send the panel controller's whole start-up sequence again to a
    panel that is already running, then restart the scan.

    Use it when the controller itself is in a wrong state: inverted colours, wrong gamma or wrong scan
    order.  It allocates nothing and keeps the framebuffer.  The panel is disturbed for about 140 ms.
    DEGREES, when given, is 0 or 180 and takes effect at once. */
LL_MOP3_ARGV(lcd_reinit)
{
  ME("::mop3_lcd_reinit()"); LL_ARGV_ARITY(0, 1);
  ll_try {
    Sexpr_t res = HASHF;                       //!< SINGLE EXIT
    /*! THE BODY IS GUARDED, THE MOP IS NOT -- same reasoning as `mop3_lcd_restart` below:
        `ait_panel` and `ait_send_init` live inside `#if LL_PANEL_ST7701_AITRIP`, and the compiler
        parses this text on every target.  Registered everywhere so a caller on a non-panel board
        gets a sentence rather than an unbound symbol. */
#if LL_PANEL_ST7701_AITRIP
    bool ok = true;
    if (!ait_panel) {
      lamb.log("lcd-reinit: panel is not up -- call (lcd-init) first, there is nothing to re-send\n");
      ok = false;
    }
    if (ok && nargs > 0) {
      const LL_int32 deg = argv[0]->mustbe_int32();
      if (deg != 0 && deg != 180) {
        lamb.log("lcd-reinit: rotation %s unsupported -- only 0 and 180; leaving at %s\n",
                 ascii.dec(deg), AsciiConverter().dec((LL_int32) ll_ait_rotation_deg));
        ok = false;                            //!< refuse loudly; do NOT silently use 0
      }
      else ll_ait_rotation_deg = (int) deg;
    }
    if (ok) {
      ait_send_init(lamb);                     //!< the whole point: the table, again, to a live panel
      //! RESYNC THE SCAN, OR THE PANEL FLICKERS -- see `(lcd-reinit)` above.  The controller is
      //! now on new timing and the RGB engine is not; restarting the engine is what re-phases them.
      //! Report the rc rather than discarding it: a silent failure here looks exactly like a
      //! successful re-init that happens to flicker, which is the harder thing to diagnose.
      const esp_err_t rrc = esp_lcd_rgb_panel_restart(ait_panel);
      if (rrc != ESP_OK)
        lamb.log("lcd-reinit: table re-sent but scan restart refused, rc %s -- expect flicker;"
                 " try (lcd-restart)\n", ascii.dec((LL_int32) rrc));
      lamb.log("lcd-reinit: init sequence re-sent and scan restarted, rotation %s\n",
               ascii.dec((LL_int32) ll_ait_rotation_deg));
      res = HASHT;
    }
#else
    lamb.log("lcd-reinit: no ST7701 panel on this target -- no init sequence to re-send\n");
#endif
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lcd-rotate DEGREES) -> #t / #f.  Set the scan direction of a running panel to 0 or 180 degrees.
    Quicker than `(lcd-reinit DEGREES)`, which sends the whole start-up sequence. */
LL_MOP3_ARGV(lcd_rotate)
{
  ME("::mop3_lcd_rotate()"); LL_ARGV_ARITY(0, 1);
  ll_try {
    Sexpr_t res = HASHF;                       //!< SINGLE EXIT
#if LL_PANEL_ST7701_AITRIP
    bool ok = (ait_panel != 0);
    if (!ok) lamb.log("lcd-rotate: panel is not up -- call (lcd-init) first\n");
    LL_int32 deg = ll_ait_rotation_deg;
    if (ok) {
      if (nargs == 0) {
        lamb.log("lcd-rotate: usage (lcd-rotate 0|180); currently %s\n",
                 ascii.dec((LL_int32) ll_ait_rotation_deg));
        ok = false;
      }
      else {
        deg = argv[0]->mustbe_int32();
        if (deg != 0 && deg != 180) {
          lamb.log("lcd-rotate: %s unsupported -- only 0 and 180; leaving at %s\n",
                   ascii.dec(deg), AsciiConverter().dec((LL_int32) ll_ait_rotation_deg));
          ok = false;                          //!< refuse loudly; do NOT silently use 0
        }
      }
    }
    if (ok) {
      ll_ait_rotation_deg = (int) deg;
      ait_send_rotation(lamb, ll_ait_rotation_deg);
      const esp_err_t rrc = esp_lcd_rgb_panel_restart(ait_panel);
      if (rrc != ESP_OK)
        lamb.log("lcd-rotate: direction set but scan restart refused, rc %s -- expect flicker\n",
                 ascii.dec((LL_int32) rrc));
      res = HASHT;
    }
#else
    lamb.log("lcd-rotate: no ST7701 panel on this target\n");
#endif
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lcd-backlight [PERCENT]) -> #t / #f.  Set the brightness, 0 to 100 (default 100).
    Returns #f when the panel has no brightness control.  `(lcd-backlight 0)` blanks the screen without
    shutting the panel down. */
LL_MOP3_ARGV(lcd_backlight)
{
  ME("::mop3_lcd_backlight()");
  LL_ARGV_ARITY(0, 1);
  ll_try {
    Sexpr_t res = HASHF;
    mop3_gc_frame({
      const LL_Panel *p = ll_panel_active();
      if (p && p->set_brightness) {
        int pct = 100;
        if (nargs > 0 && (argv[0]->is_any_int() || argv[0]->is_any_real())) pct = (int) argv[0]->coerce_int32();
        p->set_brightness(lamb, pct);
        res = HASHT;
      }
    });
    return res;
  }
  ll_catch();
}

/*! (lcd-restart) -> #t / #f.  Restart the scan that feeds the panel, at the next frame.

    Use it when the picture has shifted sideways or up and stays there: the scan has lost its place,
    usually because other memory traffic starved it, while the framebuffer is still correct.  It sends
    nothing to the panel's controller; `(lcd-reinit)` does that. */
LL_MOP3_ARGV(lcd_restart)
{
  ME("::mop3_lcd_restart()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    Sexpr_t res = HASHF;
    /*! THE BODY IS GUARDED, THE MOP IS NOT.  `ait_panel` and `esp_lcd_rgb_panel_restart` both live
        inside `#if LL_PANEL_ST7701_AITRIP`, so referring to them from out here is a SCOPE error on
        every board that does not define that panel -- and a scope error is not something the gate
        can save, because the compiler still parses this text with the block elided.  A build on the
        panel board cannot expose it: there the guard is 1 and everything resolves.
        The mop stays REGISTERED on every target on purpose, so a caller on a non-panel board gets a
        message saying why rather than an unbound symbol. */
#if LL_PANEL_ST7701_AITRIP
    if (!ait_panel) {
      lamb.log("lcd-restart: RGB panel not initialised -- call (lcd-init) first\n");
    }
    else {
      const esp_err_t rc = esp_lcd_rgb_panel_restart(ait_panel);
      if (rc != ESP_OK) lamb.log("lcd-restart: refused, rc %s\n", ascii.dec((LL_int32) rc));
      else              res = HASHT;
    }
#else
    lamb.log("lcd-restart: no RGB scan panel on this target -- nothing to re-sync\n");
#endif
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lcd-size) -> (W H), the panel's current size in pixels, or #f where there is no panel.
    On the desktop the window can be resized, so ask for the size before laying anything out. */
LL_MOP3_ARGV(lcd_size)
{
  ME("::mop3_lcd_size()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    Sexpr_t res = HASHF;
    const LL_Panel *p = ll_panel_active();
    if (p) {
      mop3_gc_frame({
        //! BUILT INNER TO OUTER, AND THE TAIL IS ROOTED.  `cons` protects its arguments, so the H
        //! box is safe by position -- but the (H) pair is then HELD while the W box allocates, and
        //! nothing else names it.  That is the one root this needs.
        Sexpr_t tail = lamb.cons(lamb.mk_int32((LL_int32) p->h, env_exec), NIL, env_exec);
        rootstack.push(tail);
        res = lamb.cons(lamb.mk_int32((LL_int32) p->w, env_exec), tail, env_exec);
      });
    }
    return res;                                 //!< SINGLE EXIT
  }
  ll_catch();
}

//! (lcd-clear [rgb565]) -> void.  Clear the whole panel (default black).
LL_MOP3_ARGV(lcd_clear)
{
  ME("::mop3_lcd_clear()"); LL_ARGV_ARITY(0, 1);
  ll_try {
    const LL_Panel *p = ll_panel_active();
    if (!p) return OBJ_VOID;
    uint16_t color = (nargs > 0) ? (uint16_t) argv[0]->mustbe_int32() : 0;
    ll_panel_fill_rect(lamb, 0, 0, p->w, p->h, color);
    return OBJ_VOID;
  }
  ll_catch();
}

//! (lcd-box x y w h rgb565) -> void.  Draw a filled rectangle.
LL_MOP3_ARGV(lcd_box)
{
  ME("::mop3_lcd_box()"); LL_ARGV_ARITY(5, 5);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      int      x = argv[0]->mustbe_int32();
      int      y = argv[1]->mustbe_int32();
      int      w = argv[2]->mustbe_int32();
      int      h = argv[3]->mustbe_int32();
      uint16_t c = (uint16_t) argv[4]->mustbe_int32();
      ll_panel_fill_rect(lamb, x, y, w, h, c);
      res = OBJ_VOID;
    });
    return res;
  }
  ll_catch();
}

/*! (lcd-cmd CMD BYTE ...) -> #t / #f.  Send one raw command to an ST7701S panel controller.

    For bring-up and experiments: nothing is checked, and a wrong register can leave the panel dark or
    scrambled.  `(lcd-reinit)` or a power cycle restores it.  Select the register bank first:
    `(lcd-cmd #xFF #x77 #x01 #x00 #x00 #x10)` for bank 0 (display and gamma), and the same ending in
    `#x11` for bank 1 (power and timing). */
LL_MOP3_ARGV(lcd_cmd)
{
  ME("::mop3_lcd_cmd()"); LL_ARGV_ARITY(0, INT32_MAX);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
  #if LL_PANEL_ST7701_AITRIP
      if (nargs == 0) { lamb.log("lcd-cmd: needs at least a command byte\n"); }
      else {
        uint8_t cmd = (uint8_t) argv[0]->mustbe_int32();
        gpio_set_level((gpio_num_t) AIT_SPI_CS, 0);
        ait_spi9(false, cmd);
        LL_int32 n = 0;
        for (int i = 1; i < nargs; i++) {
          ait_spi9(true, (uint8_t) argv[i]->mustbe_int32());
          n++;
        }
        gpio_set_level((gpio_num_t) AIT_SPI_CS, 1);
        AsciiConverter a1, a2;
        lamb.log("lcd-cmd: sent %s with %s data byte(s)\n", a1.hex(cmd), a2.dec(n));
        res = HASHT;
      }
  #else
      lamb.log("lcd-cmd: no ST7701S panel on this target\n");
  #endif
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

//! (lcd-rgb565! bvec x y w h) -> void.  Blit a big-endian RGB565 region to the panel.
LL_MOP3_ARGV(lcd_rgb565)
{
  ME("::mop3_lcd_rgb565()"); LL_ARGV_ARITY(5, 5);
  ll_try {
    if (!ll_panel_ready()) return OBJ_VOID;
    Sexpr_t bv = argv[0];
    int     x = argv[1]->mustbe_int32(), y = argv[2]->mustbe_int32();
    int     w = argv[3]->mustbe_int32(), h = argv[4]->mustbe_int32();
    LL_int32  nbytes;
    ByteVec_t elems;
    bv->any_bvec_get_info(nbytes, elems);
    if (nbytes < (LL_int32)(w * h * (int) sizeof(uint16_t))) return OBJ_VOID;   // short buffer: skip
    ll_panel_blit_rgb565(lamb, x, y, w, h, (const uint16_t *) elems);
    return OBJ_VOID;
  }
  ll_catch();
}

/*! (lcd-testpat) -> #t.  Fill the panel with a known pattern, drawn the way a camera frame is, so a
    fault can be traced to the panel or to the picture's source.  From top to bottom, a quarter each:
    vertical colour bars, horizontal colour bars, a grey ramp, and stripes 2 pixels wide. */
LL_MOP3_ARGV(lcd_testpat)
{
  ME("::mop3_lcd_testpat()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    Sexpr_t res = HASHF;
    const LL_Panel *p = ll_panel_active();
    //! SAY WHICH GATE REFUSED.  This procedure exists so a wrong or blank screen can be ATTRIBUTED,
    //! and a bare #f attributes nothing: it is returned both when no panel is up and when the
    //! pattern buffer cannot be had, which are a timing problem and a memory problem respectively.
    if (!ll_panel_ready() || !p)
      lamb.log("[panel] lcd-testpat: no panel is up -- nothing was drawn; (lcd-init) first\n");
    if (ll_panel_ready() && p) {
      const int W = p->w, H = p->h;
      const int striprows = 32;                   //!< one strip of scratch, reused down the glass
      //! A PUSH panel's bus ships memory byte order and wants big-endian; a SCAN panel's peripheral
      //! drives the data lines with the word as stored.  One convention cannot serve both.
      const bool bigendian = (p->model == LL_PANEL_PUSH);
      static uint16_t *pat = 0;
      static int       patw = 0;
      if (pat && patw != W) { free(pat); pat = 0; }                  //!< width changed: re-make
      if (!pat) {
        pat = (uint16_t *) ll_panel_alloc_pattern((size_t) W * striprows * sizeof(uint16_t));
        patw = W;
      }
      if (pat) {
        static const uint16_t bars[4] = { 0xF800, 0x07E0, 0x001F, 0xFFFF };  // R G B W (native RGB565)
        for (int y0 = 0; y0 < H; y0 += striprows) {
          const int rows = (H - y0 < striprows) ? (H - y0) : striprows;
          for (int r = 0; r < rows; r++) {
            const int y = y0 + r;                                    //!< zones are keyed on the GLASS row
            for (int x = 0; x < W; x++) {
              uint16_t c;
              if      (y < H/4)   c = bars[(x * 8 / W) & 3];                   // vertical bars
              else if (y < H/2)   c = bars[((y - H/4) * 4 / (H/4 ? H/4 : 1)) & 3];  // horizontal bars
              else if (y < 3*H/4) { int g = x * 31 / (W - 1);                  // grayscale ramp
                                    c = (uint16_t) ((g << 11) | ((2 * g) << 5) | g); }
              else                c = ((x / 2) & 1) ? 0xFFFF : 0x0000;         // fine 2px stripes
              pat[r * W + x] = bigendian ? (uint16_t) ((c >> 8) | (c << 8)) : c;
            }
          }
          ll_panel_blit_rgb565(lamb, 0, y0, W, rows, pat);
        }
        res = HASHT;
      }
      else
        lamb.log("[panel] lcd-testpat: %s-byte pattern strip refused -- nothing was drawn\n",
                 AC().dec((LL_int32) ((size_t) W * striprows * sizeof(uint16_t))));
    }
    return res;                    //!< SINGLE EXIT -- nothing below may be skipped
  }
  ll_catch();
}
#endif  // LL_PANEL

#if LL_PANEL
/*! (lcd-snapshot PATH) -> #t / #f.  Write what the panel shows to an image file (BMP).
    #f if the panel is not up, the panel cannot take a snapshot, or the file could not be written. */
LL_MOP3_ARGV(lcd_snapshot)
{
  ME("::mop3_lcd_snapshot()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t res = HASHF;
    const LL_Panel *p = ll_panel_active();
    Charst_t path = argv[0]->mustbe_any_str_t()->any_str_get_chars();
    if (p && ll_panel_ready() && p->snapshot && p->snapshot(path)) res = HASHT;
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}
#endif

/*! THE PUBLIC WRITEBACK -- DEFINED OUTSIDE EVERY PANEL GATE, ON PURPOSE.
    Every writer of a scanned framebuffer calls this: `ll_panel_blit_rgb565` stores camera
    thumbnails, and LVGL's flush callback copies every widget and every camera frame.  Those calls
    are UNGATED because the writers are, so the definition must be too; on a panel that is not the
    AITRIP it is a no-op. */
void ll_panel_fb_writeback(int y, int h)
{
#if LL_PANEL_ST7701_AITRIP
  extern Lamb *ll_lamb_singleton_for_lvgl(void);
  Lamb *l = ll_lamb_singleton_for_lvgl();
  if (l) ait_fb_writeback(*l, y, h);
#else
  //! A PUSH panel's pixels travel over a bus and were never subject to cache coherency.
  (void) y; (void) h;
#endif
}

/*! Installer.  Defined UNCONDITIONALLY so main.cpp's table needs no #if -- on a board
    with no panel it binds nothing, which is the correct outcome and leaves `lcd-*`
    unbound rather than stubbed. */
Sexpr_t Panel_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::Panel_install_mop3()");
  ll_try {
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
#if LL_PANEL
    #if LL_PANEL_ST7789_EYE
          ll_panel_register(&ll_panel_st7789_eye);
    #endif
    #if LL_PANEL_SDL
          ll_panel_register(&ll_panel_sdl);
    #endif
    #if LL_PANEL_ST7701_AITRIP
          ll_panel_register(&ll_panel_st7701_aitrip);
          /*! THE DISPLAY IS A REQUIRED CONSUMER AND MUST BE AHEAD OF LAMBLISP IN THE INTERNAL
              DRAM QUEUE.  The panel comes up LATER, on `lcd-init`, by which time the native-code
              exec pool and the .scm load phase have already taken internal DRAM.  So the panel
              reserves here, at INSTALL time, while the pool is still whole: the scan's bounce
              buffers (2 x W*20 px) plus LVGL's draw buffer.  `ait_init` releases the scan
              reservation immediately before `esp_lcd_new_rgb_panel`, so the real allocation lands
              in the hole.

              Best-effort by design, like every other reservation here: a board that cannot meet it
              simply allocates without one. */
          /*! ONE RESERVATION PER CONSUMER, NOT ONE PER SUBSYSTEM.  The scan's bounce buffers are
              allocated at `esp_lcd_new_rgb_panel` and LVGL's draw buffer later at
              `lv_display_set_buffers`, so they need two reservations released at two points; one
              bundled block is also the hardest to find contiguous. */
          {
            const size_t bounce = (size_t) AIT_W * 20u * 2u * 2u;         //!< two bounce buffers
            /*! 24 LINES: what fits beside the bounce buffers in the contiguous memory available at
                install time, and enough for a flicker-free display. */
            const size_t draw   = (size_t) AIT_W * (AIT_H / 20u) * 2u;    //!< LVGL, 24 lines
            //! PINNED: this board is compiled WITH a panel, so the display is a REQUIRED consumer.
            //! It starts from the app-loop's first tick, after `ll_fastram_release_unclaimed()`,
            //! so an unpinned reservation would be swept before the panel starts.
            ll_fastram_reserve_pinned("panel-scan", bounce);
            ll_fastram_reserve_pinned("panel-draw", draw);
          }
    #endif
        static const Lamb::Mop3Def panel_procs[] = {
          LL_MOP3_DEF(lcd_init,      "lcd-init"),
          LL_MOP3_DEF(lcd_reinit,    "lcd-reinit"),      //!< re-send the table to a LIVE panel
          LL_MOP3_DEF(lcd_rotate,    "lcd-rotate"),      //!< scan direction, 4 ops not 39
          LL_MOP3_DEF(lcd_backlight, "lcd-backlight"),
          LL_MOP3_DEF(lcd_clear,     "lcd-clear"),
          LL_MOP3_DEF(lcd_size,      "lcd-size"),       //!< (W H); the window is resizable
          LL_MOP3_DEF(lcd_restart,   "lcd-restart"),
          LL_MOP3_DEF(lcd_box,       "lcd-box"),
          LL_MOP3_DEF(lcd_cmd,       "lcd-cmd"),
          LL_MOP3_DEF(lcd_rgb565,    "lcd-rgb565!"),
          LL_MOP3_DEF(lcd_testpat,   "lcd-testpat"),
          LL_MOP3_DEF(lcd_snapshot,  "lcd-snapshot"),
        };
        const int Npanel_procs = sizeof(panel_procs)/sizeof(panel_procs[0]);
        lamb.log("%s defining %d Mops (panel %s)\n", me, Npanel_procs,
                 ll_panel_active() ? ll_panel_active()->name : "none");
        lamb.mop3_install(env_target, panel_procs, Npanel_procs, env_exec);
#endif
    });
    return NIL;
  }
  ll_catch();
}

//! @}
