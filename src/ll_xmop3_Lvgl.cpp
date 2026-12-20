// Copyright 2026 by Frobenius Norm LLC 2026-09-22
//
// LVGL BOUND TO THE PANEL ABSTRACTION, NOT TO A BOARD.  [P231]
//
// This file names no controller, no bus and no GPIO.  It asks `ll_panel_active()`
// what the board has and binds LVGL to it, which is the point of the panel layer:
// the same code must serve a SCAN panel (LVGL draws straight into the framebuffer
// the hardware is already reading) and a PUSH panel (LVGL draws into a partial
// buffer and a flush callback sends it over a bus).
//
// *** RENDER MODE IS PER PANEL AND IT IS NOT A PREFERENCE (section 6). ***
// `lv_conf.h` is global, so this choice CANNOT be a compile-time one without
// permanently making one of the two panels pay for the other's model:
//
//   SCAN: point LVGL's draw buffer AT fb() and use LV_DISPLAY_RENDER_MODE_DIRECT.
//         The flush callback then has NOTHING TO COPY -- the pixels are already in
//         the buffer the RGB peripheral scans.  A flush that memcpy'd here would be
//         a full-frame copy, every frame, into a buffer the hardware is reading.
//   PUSH: a partial buffer plus a real flush that calls the panel's blit.
//
// THE TICK IS COOPERATIVE AND BUDGETED, NOT A TASK.  `LV_USE_OS` is `LV_OS_NONE`
// on purpose: this runtime has ONE loop and publishes a worst-case pause, so LVGL
// does not get a thread that can preempt the collector.  `lvgl-tick!` takes a
// budget in milliseconds and RETURNS WHETHER IT FINISHED, because a tick that
// silently runs long is indistinguishable from one that had nothing to do.
#include "LambLisp.h"

//! Select DIRECT rendering (pixel-correct, repaints the whole framebuffer, takes the main loop)
//! over PARTIAL (a flush copy, slightly unclean glyph edges, leaves the board reachable).
//! Default OFF.
/*! LL_LVGL_DIRECT -- 0 (PARTIAL) by default.  DIRECT IS NOT USABLE ON A CONTINUOUSLY-SCANNED
    SINGLE-FRAMEBUFFER PANEL: the framebuffer would be read as a source while it is also the
    render target, and the image area fills with nested miniatures of the screen.  DIRECT needs a
    second framebuffer the scan is not reading.  PARTIAL costs a flush copy per region.

    Only a panel whose framebuffer is scanned continuously takes the guarded path
    (`LL_LVGL_DIRECT && p->model == LL_PANEL_SCAN && p->fb && p->fb()`); a push panel is
    unaffected either way.  Defined here rather than as a build flag; override it from the build
    only to turn it OFF for a specific board. */
#ifndef LL_LVGL_DIRECT
  #define LL_LVGL_DIRECT 0
#endif

#if LL_LVGL

#include "lvgl.h"
/*! TJPGD DIRECTLY, BECAUSE LVGL'S DECODER CHAIN ACCEPTS THE IMAGE AND DRAWS NOTHING.
    See ll_lv_show_jpeg(). */
#include "src/libs/tjpgd/tjpgd.h"
#if LL_ESP32
  #include "esp_timer.h"
  #include "freertos/FreeRTOS.h"
  #include "freertos/task.h"
  #include "freertos/semphr.h"
  #include "esp_cache.h"                 // esp_cache_msync -- flush CPU writes for the RGB DMA
  //! Microseconds since boot.  esp_timer rather than millis(), so this file needs no Arduino layer.
  static inline int64_t ll_lv_us(void) { return esp_timer_get_time(); }
  #define LL_LV_TASK 1                   //!< LVGL renders on its own FreeRTOS task (below)
#else
  /*! A HOSTED BUILD (the Linux GUI env): one address space, no PSRAM, no render task.  The memory
      calls map to the C library, and LVGL is pumped on the main loop by `lvgl-tick!`. */
  #include <stdlib.h>
  #include <time.h>
  static inline int64_t ll_lv_us(void)
  {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000LL + (int64_t) (ts.tv_nsec / 1000);
  }
  #define MALLOC_CAP_SPIRAM   0u
  #define MALLOC_CAP_INTERNAL 0u
  #define MALLOC_CAP_8BIT     0u
  static inline void *heap_caps_malloc(size_t n, unsigned caps) { (void) caps; return malloc(n); }
  static inline void *heap_caps_aligned_alloc(size_t a, size_t n, unsigned caps)
  {
    (void) caps;
    void *p = 0;
    if (a < sizeof(void *)) a = sizeof(void *);
    return (posix_memalign(&p, a, n) == 0) ? p : 0;
  }
  static inline void heap_caps_free(void *p) { free(p); }
  //! No DMA and no separate cache to invalidate: report "not done", which voids the comparison.
  typedef int esp_err_t;
  #define ESP_CACHE_MSYNC_FLAG_DIR_M2C 0
  static inline esp_err_t esp_cache_msync(void *a, size_t n, int f) { (void) a; (void) n; (void) f; return -1; }
  #define LL_LV_TASK 0
#endif

/*! Forward declarations: the render-task machinery is defined further down, next to the tick
    mop it replaces, because that is where a reader looking for "who calls lv_timer_handler" will go.
    `lvgl-init` appears earlier in the file and has to start it, hence these. */
static bool ll_lv_lock(uint32_t wait_ms);
static void ll_lv_unlock(void);
static bool ll_lv_task_start(Lamb &lamb);

static bool          ll_lv_ready = false;
static lv_display_t *ll_lv_disp  = 0;

/*! HANDLES TO THE TWO HUD STRIPS, so Scheme can write live values into them.  This is
    deliberately NOT a general widget DSL. */
static lv_obj_t     *ll_lv_top = 0;      //!< status strip, top
static lv_obj_t     *ll_lv_bot = 0;      //!< telemetry strip, bottom
static lv_obj_t     *ll_lv_rssi = 0;     //!< link-strength readout, its own object

/*! OBJECT HANDLES FOR SCHEME.  A display layout is application policy, not driver policy: which
    widgets exist, where they sit and what they say differs per target and changes far more often
    than the driver does.  So the C++ side offers GENERIC primitives -- make a label, make a bar,
    set text/position/colour/size/value -- and Scheme decides the arrangement.  Adding a widget
    then costs an edit to a `.scm` file that can be pushed in seconds, rather than a mop, a
    rebuild and a reflash.

    Scheme cannot hold a pointer, so each object is addressed by a small integer index into this
    table.  An out-of-range or stale handle is REFUSED rather than dereferenced: a wrong handle
    must not be able to write through a dangling pointer. */
#ifndef LL_LV_MAX_OBJS
  #if LL_ESP32
    #define LL_LV_MAX_OBJS 64
  #else
    #define LL_LV_MAX_OBJS 2048       //!< a desktop window can show many more objects
  #endif
#endif
static lv_obj_t     *ll_lv_objs[LL_LV_MAX_OBJS];
static int           ll_lv_nobjs = 0;  //!< high-water mark; slots below it may be NULL (deleted)

/*! -> handle index, or -1 when the table is full.  An object already in the table keeps its
    handle (so asking for the screen twice does not use two slots), and a slot freed by
    `lv-obj-delete` is reused. */
static int ll_lv_obj_put(lv_obj_t *o)
{
  int res = -1;
  if (o) {
    for (int i = 0; i < ll_lv_nobjs && res < 0; i++) if (ll_lv_objs[i] == o) res = i;
    for (int i = 0; i < ll_lv_nobjs && res < 0; i++) if (!ll_lv_objs[i]) { ll_lv_objs[i] = o; res = i; }
    if (res < 0 && ll_lv_nobjs < LL_LV_MAX_OBJS) { ll_lv_objs[ll_lv_nobjs] = o; res = ll_lv_nobjs++; }
  }
  return res;
}

//! -> the object, or NULL for any handle this table does not currently hold.
static lv_obj_t *ll_lv_obj_get(LL_int32 h)
{
  return (h >= 0 && h < ll_lv_nobjs) ? ll_lv_objs[h] : 0;
}

//! -> the handle of object `o`, or -1 if the table does not hold it.
static int ll_lv_obj_find(const lv_obj_t *o)
{
  int res = -1;
  for (int i = 0; i < ll_lv_nobjs && res < 0; i++) if (o && ll_lv_objs[i] == o) res = i;
  return res;
}

//! LVGL needs a millisecond clock.
static uint32_t ll_lv_tick_cb(void) { return (uint32_t) (ll_lv_us() / 1000); }

/*! Flush.  On a SCAN panel in DIRECT mode this is deliberately a no-op that only reports
    completion: LVGL rendered DIRECTLY into the scanned framebuffer, so there is nothing to move.
    A memcpy here would be a full-frame copy into a buffer the LCD DMA is concurrently reading. */
static void ll_lv_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
  const LL_Panel *p = ll_panel_active();
  if (p && p->model == LL_PANEL_SCAN) {
    /*! SCAN + PARTIAL: LVGL rendered into its OWN buffer, so the region must be copied into the
        scanned framebuffer.  THE SOURCE STRIDE IS THE DRAW BUFFER'S, NOT THE AREA WIDTH.  Those
        differ whenever LVGL renders a region narrower than the buffer -- which is every label --
        and copying with the area width as stride shears each row progressively, so text arrives
        chopped and scattered across the screen while wide regions look roughly right.
        `lv_display_get_buf_active` reports the real stride in bytes; ask rather than assume. */
    uint16_t *fb = p->fb ? p->fb() : 0;
    if (fb) {
      lv_draw_buf_t *db = lv_display_get_buf_active(disp);
      const int w = area->x2 - area->x1 + 1;
      const int h = area->y2 - area->y1 + 1;
      const int src_stride = (db && db->header.stride) ? (int) (db->header.stride / 2) : w;
      const uint16_t *src = (const uint16_t *) px;
      for (int r = 0; r < h; r++) {
        const int dy = area->y1 + r;
        if (dy < 0 || dy >= p->h) continue;
        uint16_t       *drow = fb + (size_t) dy * p->w + area->x1;
        const uint16_t *srow = src + (size_t) r * src_stride;
        for (int i = 0; i < w; i++) {
          if (area->x1 + i < p->w) drow[i] = srow[i];
        }
      }
      /*! PUSH THIS COPY OUT TO PSRAM.  The RGB peripheral reads the scanned framebuffer by DMA
          and does not see the CPU cache, so without a writeback the scan can fetch stale contents
          of a region LVGL has just rendered.  The panel layer owns the call because only it knows
          whether the active panel is the PSRAM-scanned one. */
      extern void ll_panel_fb_writeback(int y, int h);
      ll_panel_fb_writeback(area->y1, h);
    }
  }
  else if (p && p->model == LL_PANEL_PUSH && p->blit) {
    //! PUSH: the pixels really do have to travel.  Not yet exercised by any push panel.
    //! The source stride is the draw buffer's, which can be wider than the area -- see SCAN above.
    extern Lamb *ll_lamb_singleton_for_lvgl(void);
    Lamb *l = ll_lamb_singleton_for_lvgl();
    const int w = area->x2 - area->x1 + 1;
    const int h = area->y2 - area->y1 + 1;
    lv_draw_buf_t *db = lv_display_get_buf_active(disp);
    const int src_stride = (db && db->header.stride) ? (int) (db->header.stride / 2) : w;
    if (l && src_stride == w) p->blit(*l, area->x1, area->y1, w, h, (const uint16_t *) px);
    else if (l) {
      for (int r = 0; r < h; r++)
        p->blit(*l, area->x1, area->y1 + r, w, 1, (const uint16_t *) px + (size_t) r * src_stride);
    }
  }
  lv_display_flush_ready(disp);
}

static void ll_lv_log_cb(lv_log_level_t level, const char *buf);   //!< fwd
static Lamb *ll_lv_lamb = 0;
Lamb *ll_lamb_singleton_for_lvgl(void) { return ll_lv_lamb; }

//! LVGL's log sink.  Prefixed so its lines are attributable at a glance in a mixed transcript.
static void ll_lv_log_cb(lv_log_level_t level, const char *buf)
{
  (void) level;
  if (ll_lv_lamb && buf) ll_lv_lamb->log("LVGL: %s\n", buf);
}

/*! POINTER INPUT AND THE CLOSE BUTTON, for a panel that has them (the desktop window).
    LVGL polls the pointer on every refresh.  A click is not delivered to Scheme as a callback --
    that would run Scheme inside LVGL's renderer -- but recorded in a small queue that the program
    reads with `(lvgl-clicked)` at a point of its own choosing.  The queue allocates nothing; if the
    program does not read it, the oldest clicks are dropped. */
static bool ll_lv_quit = false;                       //!< the user closed the window
#define LL_LV_CLICKQ 32
static int  ll_lv_clickq[LL_LV_CLICKQ];
static int  ll_lv_clickq_n = 0;

static void ll_lv_pointer_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
  (void) indev;
  const LL_Panel *p = ll_panel_active();
  int  x = 0, y = 0;
  bool pressed = false;
  if (p && p->pointer && p->pointer(&x, &y, &pressed)) ll_lv_quit = true;
  data->point.x = (int32_t) x;
  data->point.y = (int32_t) y;
  data->state   = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void ll_lv_click_cb(lv_event_t *e)
{
  const int h = ll_lv_obj_find((const lv_obj_t *) lv_event_get_current_target(e));
  if (h < 0) return;
  if (ll_lv_clickq_n == LL_LV_CLICKQ) {               //!< full: drop the oldest
    for (int i = 1; i < LL_LV_CLICKQ; i++) ll_lv_clickq[i - 1] = ll_lv_clickq[i];
    ll_lv_clickq_n--;
  }
  ll_lv_clickq[ll_lv_clickq_n++] = h;
}

/*! (lvgl-init) -> #t / #f.  Idempotent.  Requires the panel to be up already:
    LVGL binds to fb(), and fb() is NULL until the panel's own init has run. */
LL_MOP3_ARGV(lvgl_init)
{
  ME("::mop3_lvgl_init()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    Sexpr_t res = HASHT;
    if (ll_lv_ready) return HASHT;             //!< guard before any scaffolding

    const LL_Panel *p = ll_panel_active();
    if (!p || !ll_panel_ready()) {
      lamb.log("lvgl-init: no panel, or (lcd-init) has not run -- refusing\n");
      res = HASHF;
    }
    else {
      ll_lv_lamb = &lamb;
      //! ROUTE LVGL'S OWN DIAGNOSTICS TO THE CONSOLE BEFORE ANYTHING CAN FAIL.
      //! `LV_ASSERT_HANDLER` is `while(1);` -- a failed assertion does not crash, it SPINS, and
      //! with `LV_LOG_PRINTF 0` and no print callback the reason is written nowhere.  The result
      //! is a board that stops inside an LVGL call with no output at all, which reads as a
      //! hardware or DMA fault rather than as LVGL refusing a bad argument.
      lv_log_register_print_cb(ll_lv_log_cb);
      lamb.log("lvgl-init: A before lv_init\n");
      lv_init();
      lamb.log("lvgl-init: B after lv_init\n");
      lv_tick_set_cb(ll_lv_tick_cb);
      ll_lv_disp = lv_display_create(p->w, p->h);
      lamb.log("lvgl-init: C after display_create\n");
      if (!ll_lv_disp) {
        lamb.log("lvgl-init: lv_display_create failed\n");
        res = HASHF;
      }
      else {
        lv_display_set_flush_cb(ll_lv_disp, ll_lv_flush_cb);
        //! THE FRAMEBUFFER'S BYTE ORDER IS NATIVE RGB565, AND EVERY WRITER USES IT.  The RGB
        //! peripheral fetches the 16-bit word and drives the data lines with it as stored, so there
        //! is no swap anywhere: LVGL is left at its default and `ait_fill` stores `color` unchanged.
        //! LV_COLOR_FORMAT_RGB565_SWAPPED renders the wrong colours on this panel.
        lv_display_set_color_format(ll_lv_disp, LV_COLOR_FORMAT_RGB565);
        lamb.log("lvgl-init: D after flush_cb + native RGB565 cf\n");
        /*! *** DIRECT RENDERS CORRECTLY AND CAN STARVE THE MAIN LOOP.  READ THIS BEFORE CHANGING
            THE RENDER MODE. ***

            In DIRECT mode LVGL repaints the WHOLE framebuffer -- 480x480 here -- on every
            refresh.  If that repaint outruns the caller's tick budget it consumes the loop, and
            everything else the loop drives stops: the serial receiver and the TCP REPL vanish while
            the display looks correct and WiFi still answers pings.  So the board is alive and
            unreachable by every remote path at once.

            The panel is OPT-IN at boot (`panel_autostart`, default 0), so a board always comes up
            reachable.  If you make DIRECT the default, pair it with a tick budget that covers a
            full-screen repaint, or drive LVGL from its own task (below).  The framebuffer must
            satisfy LV_DRAW_BUF_ALIGN (64 bytes) for DIRECT. */

        //! PARTIAL IS THE DEFAULT BECAUSE IT KEEPS THE BOARD REACHABLE, NOT BECAUSE IT RENDERS
        //! BETTER: its flush copy produces slightly unclean glyph edges where DIRECT is
        //! pixel-correct.  `LL_LVGL_DIRECT` selects DIRECT.
        if (LL_LVGL_DIRECT && p->model == LL_PANEL_SCAN && p->fb && p->fb()) {
          //! THE POINT OF THE WHOLE ABSTRACTION: LVGL's draw buffer IS the scanned
          //! framebuffer.  No flush copy, no second buffer, no tearing beyond what
          //! the scan already implies (G2).
          const size_t bytes = (size_t) p->w * (size_t) p->h * 2u;
          lamb.log("lvgl-init: E before set_buffers\n");
          lv_display_set_buffers(ll_lv_disp, (void *) p->fb(), 0, bytes,
                                 LV_DISPLAY_RENDER_MODE_DIRECT);
          lamb.log("lvgl: DIRECT into the scan framebuffer fb=%p, no flush copy\n", (void *) p->fb());
        }
        else {
          //! The condition has four terms, and the one that is false is almost always the build
          //! switch -- name it.
          lamb.log("lvgl: PARTIAL -- LL_LVGL_DIRECT=%d scan_panel=%d fb=%p\n",
                   (int) LL_LVGL_DIRECT, (int) (p->model == LL_PANEL_SCAN),
                   (void *) (p->fb ? p->fb() : nullptr));
          //! PUSH: a partial buffer LVGL owns, flushed over the bus.  A tenth of the
          //! screen, which is the sizing prices.
          const size_t part = (size_t) p->w * (size_t) (p->h / 10) * 2u;
          //! ALIGNMENT IS A HARD PRECONDITION, NOT A PREFERENCE.  `lv_display_set_buffers`
          //! asserts `buf1 == lv_draw_buf_align(buf1, cf)`, and `LV_ASSERT_HANDLER` is
          //! `while(1);` -- so a buffer that merely came back from `heap_caps_malloc` (4/8-byte
          //! aligned) makes the call SPIN FOREVER with no crash and no message.
          /*! THE DRAW BUFFER GOES IN INTERNAL DRAM IF IT FITS, NOT PSRAM -- A BANDWIDTH ARGUMENT,
              NOT A CAPACITY ONE.  The RGB peripheral streams the framebuffer out of PSRAM
              continuously (~26 MB/s).  A draw buffer in PSRAM makes every flush copy read from that
              same bus too; starve the scan and it emits dummy bytes, seen as short horizontal
              discontinuities.  The LOCATION matters, not the size, so take the largest slice of
              internal DRAM that fits.

              IT SHRINKS RATHER THAN FAILING, AND SAYS WHICH IT GOT: the log line names the region
              and the line count. */
          //! Release the display's DRAW-BUFFER reservation here, immediately before the
          //! allocation it was held for -- the panel reserved it at install time, while the pool
          //! was still whole, so this lands in that hole instead of in what LambLisp left behind.
          { void ll_fastram_release(const char *); ll_fastram_release("panel-draw"); }
          void *b1 = 0;
          size_t part_used = 0;
          const char *where = "PSRAM";
          //! Start at the size the PANEL RESERVED for us (h/20 = 24 lines), not at h/10: the
          //! reservation is what guarantees the memory is there.
          for (size_t lines = (size_t) (p->h / 20); lines >= 8u && !b1; lines /= 2u) {
            const size_t want = (size_t) p->w * lines * 2u;
            b1 = heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, want,
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (b1) { part_used = want; where = "INTERNAL"; }
          }
          if (!b1) {                                  //!< internal is full: fall back to PSRAM
            b1 = heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, part, MALLOC_CAP_SPIRAM);
            part_used = part;
          }
          lamb.log("lvgl-init: G draw buffer in %s, %s lines, %s bytes, buf=%p\n",
                   where, ascii.dec((LL_int32) (part_used / (size_t) p->w / 2u)),
                   ascii.dec((LL_int32) part_used), b1);
          if (!b1) { lamb.log("lvgl-init: partial buffer alloc failed\n"); res = HASHF; }
          else {
            lamb.log("lvgl-init: H before set_buffers(partial)\n");
            lv_display_set_buffers(ll_lv_disp, b1, 0, part_used,
                                   LV_DISPLAY_RENDER_MODE_PARTIAL);
            lamb.log("lvgl-init: I after set_buffers(partial)\n");
            lamb.log("lvgl: PARTIAL buffer, flush over the bus\n");
          }
        }
      }
    }
    if (res == HASHT) {
      //! CLEAR THE FRAMEBUFFER ONCE, HERE.  PARTIAL mode repaints only dirty areas, so anything
      //! LVGL has not yet drawn shows whatever was in PSRAM when the framebuffer was allocated --
      //! which looks like scrambled text rather than like an empty screen.  One clear at init is
      //! not the per-frame full-screen copy that starves the scan; it happens once.
      if (p && p->model == LL_PANEL_SCAN && p->fb && p->fb()) {
        uint16_t *fb = p->fb();
        const size_t px = (size_t) p->w * (size_t) p->h;
        for (size_t i = 0; i < px; i++) fb[i] = 0;
      }
      ll_lv_ready = true;
      if (p && p->pointer) {
        lv_indev_t *ind = lv_indev_create();
        lv_indev_set_type(ind, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(ind, ll_lv_pointer_cb);
        lv_indev_set_display(ind, ll_lv_disp);
      }
      /*! START THE RENDER TASK LAST, AFTER `ll_lv_ready`.    It calls `lv_timer_handler`
          immediately, so nothing may still be half-built when it first runs.  Started here rather
          than lazily in `lvgl-tick!` so a board that never ticks still repaints, and so a failure to
          create it is reported once at init instead of silently every tick.
          If it does not start, `lvgl-tick!` keeps pumping LVGL on the main loop. */
      ll_lv_task_start(lamb);
      lamb.log("lvgl-init: LVGL %s.%s.%s up on %s\n",
               "9", "3", "0", p ? p->name : "?");
    }
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! --- LVGL ON ITS OWN TASK ----------------------------------------------------------
    Rendering runs off the main loop, so a full DIRECT repaint costs DISPLAY latency instead of
    taking the REPL with it.

    THE MUTEX IS NOT OPTIONAL.  LVGL is not thread-safe: every `lv_*` call, from this task and from
    every mop, must hold it.  A recursive mutex, because the mops nest (a `frame-jpeg!` both writes
    the buffer and invalidates the object, and `lvgl-init` builds widgets while holding it).
    HOLD IT BRIEFLY AND NEVER ACROSS A BLOCKING CALL -- the main loop takes it too, so anything that
    sleeps while holding it stalls the REPL, which is the exact failure this change exists to avoid. */
#if LL_LV_TASK
static SemaphoreHandle_t ll_lv_mux  = 0;
static TaskHandle_t      ll_lv_task = 0;
static volatile bool     ll_lv_task_run = false;

//! -> true when the caller now holds the LVGL lock.  Answers true when there is no mutex yet, so
//! code paths that run before `lvgl-init` behave exactly as they did before this change.
static bool ll_lv_lock(uint32_t wait_ms)
{
  if (!ll_lv_mux) return true;
  return xSemaphoreTakeRecursive(ll_lv_mux, pdMS_TO_TICKS(wait_ms)) == pdTRUE;
}

static void ll_lv_unlock(void)
{
  if (ll_lv_mux) xSemaphoreGiveRecursive(ll_lv_mux);
}

/*! The render task.  Nothing else belongs in here: it takes the lock, lets LVGL do its work, and
    gives the lock back.  The delay is OUTSIDE the lock on purpose -- holding it while sleeping would
    block every mop and therefore the main loop. */
static void ll_lv_render_task(void *arg)
{
  (void) arg;
  while (ll_lv_task_run) {
    uint32_t next = 10;
    if (ll_lv_lock(50)) {
      next = lv_timer_handler();
      /*! DO NOT ADD A CACHE FLUSH HERE: `esp_cache_msync(fb, ...)` at this point produced a
          RECURSIVE display (nested miniatures of the screen), cause not established. */
      ll_lv_unlock();
    }
    if (next == 0 || next > 30) next = (next == 0) ? 1 : 30;
    vTaskDelay(pdMS_TO_TICKS(next));
  }
  ll_lv_task = 0;
  vTaskDelete(NULL);
}

//! Start the render task once.  Idempotent; returns true if the task is running afterwards.
static bool ll_lv_task_start(Lamb &lamb)
{
  if (ll_lv_task) return true;
  if (!ll_lv_mux) {
    ll_lv_mux = xSemaphoreCreateRecursiveMutex();
    if (!ll_lv_mux) { lamb.log("lvgl: mutex alloc failed -- staying on the main loop\n"); return false; }
  }
  ll_lv_task_run = true;
  //! Core 1: the LambLisp main loop runs on the loopTask, and a full repaint should not compete with
  //! it for the same core.  8 KB is measured-generous for LVGL's own stack; the draw buffers are in
  //! PSRAM and not on it.
  const BaseType_t rc = xTaskCreatePinnedToCore(ll_lv_render_task, "lvgl", 8192, 0, 4,
                                                &ll_lv_task, 1);
  if (rc != pdPASS) {
    ll_lv_task_run = false; ll_lv_task = 0;
    lamb.log("lvgl: render task create failed -- staying on the main loop\n");
    return false;
  }
  lamb.log("lvgl: render task running on core 1 -- DIRECT repaints no longer touch the main loop\n");
  return true;
}
#else
//! Hosted: no render task and so nothing to lock; `lvgl-tick!` pumps LVGL on the main loop.
static void *ll_lv_task = 0;
static bool ll_lv_lock(uint32_t wait_ms) { (void) wait_ms; return true; }
static void ll_lv_unlock(void) { }
static bool ll_lv_task_start(Lamb &lamb) { (void) lamb; return false; }
#endif

/*! RAII, NOT A HAND-WRITTEN PAIR.  Every mop below has several exits -- guard clauses, a SINGLE
    EXIT `res`, and `ll_catch()` which unwinds -- so the unlock is in the destructor, which runs on
    every path including the throwing one.
    `held` is recorded rather than assumed -- a timed-out take must not give back a lock it never
    got, which would release the render task's. */
struct LlLvGuard {
  bool held;
  explicit LlLvGuard(uint32_t wait_ms = 200) { held = ll_lv_lock(wait_ms); }
  ~LlLvGuard() { if (held) ll_lv_unlock(); }
  LlLvGuard(const LlLvGuard &) = delete;
  LlLvGuard &operator=(const LlLvGuard &) = delete;
};


/*! (lvgl-tick! MS) -> #t if LVGL finished its work inside the budget, #f if it was
    still busy when the budget ran out.  THE RETURN VALUE IS THE POINT: a UI that
    quietly overruns is how a runtime that publishes a worst-case pause stops being
    able to. */
LL_MOP3_ARGV(lvgl_tick)
{
  ME("::mop3_lvgl_tick()"); LL_ARGV_ARITY(0, 1);
  ll_try {
    Sexpr_t res = HASHF;
    mop3_gc_frame({
      if (ll_lv_ready) {
        LL_int32 budget = 8;
        if (nargs > 0 && argv[0] != NIL) budget = argv[0]->mustbe_int32();
        if (budget < 1) budget = 1;

        /*! WHEN THE RENDER TASK OWNS RENDERING, THIS MUST NOT ALSO RENDER: two threads inside
            `lv_timer_handler` is what the mutex forbids.  With the task running this is a yield and
            answers #t.  Without the task, it pumps LVGL on the main loop within the budget. */
        if (ll_lv_task) {
          res = HASHT;
        }
        else {
          /*! A WINDOW RESIZE IS APPLIED HERE, BETWEEN RENDERS -- never in the event handler,
              which runs inside `lv_timer_handler`.  The canvas grows; nothing in it is scaled. */
          {
            extern bool ll_panel_poll_resize(int *w, int *h);
            int nw = 0, nh = 0;
            if (ll_panel_poll_resize(&nw, &nh) && ll_lv_disp) {
              lv_display_set_resolution(ll_lv_disp, nw, nh);
              lv_obj_invalidate(lv_screen_active());
            }
          }
          const int64_t t0 = ll_lv_us();
          uint32_t      next = lv_timer_handler();
          //! `lv_timer_handler` returns ms until it next wants running.  Keep pumping only
          //! while it wants to run NOW and we are still inside the budget.
          while (next == 0 && (ll_lv_us() - t0) < (int64_t) budget * 1000) {
            next = lv_timer_handler();
          }
          res = (next != 0) ? HASHT : HASHF;
        }
      }
    });
    return res;
  }
  ll_catch();
}

/*! (lvgl-smoke) -> #t.  Build a few real widgets so the stack is proved end to end:
    LVGL allocates from its PSRAM pool, renders into the scanned framebuffer, and the
    result is visible without any flush copy.

    LVGL's PlatformIO package compiles only its `src/` directory, so the vendor's
    `lv_demo_widgets` compiles and then fails at LINK; this builds the HUD's skeleton (two label
    strips and a bar) instead. */
LL_MOP3_ARGV(lvgl_smoke)
{
  ME("::mop3_lvgl_smoke()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
    Sexpr_t res = HASHF;
    if (!ll_lv_ready) { lamb.log("lvgl-smoke: (lvgl-init) has not run\n"); return HASHF; }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101418), LV_PART_MAIN);

    lv_obj_t *top = lv_label_create(scr);
    //! Overwritten by `lvgl-status!` as soon as the HUD runs; dashes until then.
    lv_label_set_text(top, "LambLisp   link --   f --   bad --");
    lv_obj_set_style_text_color(top, lv_color_hex(0x8fd8e8), LV_PART_MAIN);
    lv_obj_align(top, LV_ALIGN_TOP_LEFT, 12, 18);
    ll_lv_top = top;

    /*! The link-strength readout is a SEPARATE object from the status strip, and that is the
        point rather than a layout choice.  LVGL invalidates and repaints the whole of any object
        whose text changes, so a single line carrying SSID, address and RSSI together redraws all
        of it every time the signal moves a decibel -- which is visible as the line flickering.
        RSSI is the only part that changes on a timescale of seconds, so it gets its own object
        and the rest of the line is written once and left alone. */
    lv_obj_t *rssi = lv_label_create(scr);
    lv_label_set_text(rssi, "-- dBm");
    lv_obj_set_style_text_color(rssi, lv_color_hex(0x8fd8e8), LV_PART_MAIN);
    lv_obj_align(rssi, LV_ALIGN_TOP_RIGHT, -12, 18);
    ll_lv_rssi = rssi;

    lv_obj_t *mid = lv_label_create(scr);
    lv_label_set_text(mid, "ST7701S 480x480  scan  LVGL 9.3.0");
    lv_obj_set_style_text_color(mid, lv_color_hex(0xe6eaf0), LV_PART_MAIN);
    lv_obj_align(mid, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *bar = lv_bar_create(scr);
    lv_obj_set_size(bar, 400, 22);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -46);
    /*! EMPTY, NOT A PLAUSIBLE VALUE: the interface must show when it is not reporting, so the
        bar stays empty until a live sonar feed is wired to it. */
    lv_bar_set_range(bar, 0, 2000);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);

    lamb.log("lvgl-smoke: scr=%p top=%p\n", (void *) scr, (void *) top);
    lv_obj_t *bot = lv_label_create(scr);
    //! NO FABRICATED TELEMETRY: dashes say "not connected yet" in a way a number cannot.
    lv_label_set_text(bot, "sonar --      MOT -- --      (no telemetry)");
    lv_obj_set_style_text_color(bot, lv_color_hex(0xf0a552), LV_PART_MAIN);
    lv_obj_align(bot, LV_ALIGN_BOTTOM_MID, 0, -14);
    ll_lv_bot = bot;

    lamb.log("lvgl-smoke: bot=%p -- strips built\n", (void *) bot);
    res = HASHT;
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-status! STRING) / (lvgl-telemetry! STRING) -> #t/#f.
    Write the top and bottom HUD strips.  Returns #f if `lvgl-smoke` has not created them, rather
    than pretending: a caller that thinks it updated the display and did not is worse than one
    told it failed.  The text is copied by LVGL (`lv_label_set_text`), so the Scheme string may be
    collected immediately after -- no rooting needed here. */
LL_MOP3_ARGV(lvgl_status)
{
  ME("::mop3_lvgl_status()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
      res = HASHF;
      if (ll_lv_top && nargs > 0) {
        lv_label_set_text(ll_lv_top, argv[0]->mustbe_any_str_t()->any_str_get_chars());
        lv_obj_invalidate(ll_lv_top);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/* ---------------------------------------------------------------------------------------------
   THIN SHIM OVER LVGL.  Each procedure below is ONE LVGL call and nothing else: no defaults, no
   convenience pairings, no layout.  That is deliberate.  A shim that quietly does two things --
   sets a range AND an initial value, or a text colour AND an indicator colour -- is a widget
   wearing a primitive's name, and every widget built on it inherits a decision it cannot see or
   undo.  Policy belongs one layer up, in Scheme, where it can be read and changed without a
   rebuild.

   Objects are addressed by small integer handles: Scheme cannot hold a pointer, and a handle can
   be range-checked, which a pointer cannot.  A stale or out-of-range handle is refused rather
   than dereferenced.

   Naming mirrors LVGL's own (`lv-obj-set-pos` for `lv_obj_set_pos`) so that LVGL's documentation
   is directly usable from Scheme, and so a reader can tell shim from policy by the name alone.
   --------------------------------------------------------------------------------------------- */

//! Read handle H from arg position 0; returns NULL if absent, stale or out of range.
static lv_obj_t *ll_lv_arg_obj(Sexpr_t *argv, int nargs)
{
  return (nargs > 0) ? ll_lv_obj_get(argv[0]->mustbe_int32()) : 0;
}

/*! (lv-screen-active) -> handle | #f. */
LL_MOP3_ARGV(lv_screen_active)
{
  ME("::mop3_lv_screen_active()"); LL_ARGV_ARITY(0, 0);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      if (ll_lv_ready) {
        int h = ll_lv_obj_put(lv_screen_active());
        if (h >= 0) res = lamb.mk_int32((LL_int32) h, env_exec);
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-label-create PARENT) -> handle | #f. */
LL_MOP3_ARGV(lv_label_create)
{
  ME("::mop3_lv_label_create()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *par = ll_lv_arg_obj(argv, nargs);
      if (ll_lv_ready && par) {
        int h = ll_lv_obj_put(lv_label_create(par));
        if (h >= 0) res = lamb.mk_int32((LL_int32) h, env_exec);
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-line-create PARENT) -> handle | #f.  An outline widget: a polyline from a point list.

    A species silhouette for the HUD is a POINT LIST, not a bitmap -- tens of bytes, recolourable
    at runtime, and scalable without a second asset.  `lv_line` rather than `lv_canvas`: a canvas
    needs its own pixel buffer in scarce internal DRAM; a line draws through LVGL's existing render
    pass and adds no buffer at all. */
LL_MOP3_ARGV(lv_line_create)
{
  ME("::mop3_lv_line_create()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *par = ll_lv_arg_obj(argv, nargs);
      if (ll_lv_ready && par) {
        int h = ll_lv_obj_put(lv_line_create(par));
        if (h >= 0) res = lamb.mk_int32((LL_int32) h, env_exec);
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-line-set-points HANDLE '(x0 y0 x1 y1 ...)) -> #t / #f.

    LVGL does NOT COPY THE POINT ARRAY -- `lv_line_set_points` stores the pointer and dereferences it
    on every redraw.  A Scheme list is garbage-collected and would be freed under the renderer, so
    the points are copied into a malloc'd array owned by this layer and the PREVIOUS array for that
    handle is freed on replacement.  Getting this wrong does not crash at the call; it crashes at the
    next repaint, in the render task, which is the hardest possible place to attribute it. */
static lv_point_precise_t *ll_lv_line_pts[LL_LV_MAX_OBJS] = { 0 };
static bool                ll_lv_click_on[LL_LV_MAX_OBJS] = { 0 };   //!< click callback attached

LL_MOP3_ARGV(lv_line_set_points)
{
  ME("::mop3_lv_line_set_points()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      const LL_int32 hdl = argv[0]->mustbe_int32();
      lv_obj_t *obj = ll_lv_obj_get((int) hdl);
      if (ll_lv_ready && obj) {
        //! Count first, then fill: one pass to size the array, one to populate it.  A list of ODD
        //! length is a caller error and is refused rather than half-drawn.
        Sexpr_t lst = argv[1];
        int n = 0;
        for (Sexpr_t p = lst; p != NIL; p = lamb.cdr(p, env_exec)) n++;
        if ((n & 1) || n < 4) {
          lamb.log("lv-line-set-points: need an EVEN count of at least 2 points, got %s value(s)\n",
                   ascii.dec((LL_int32) n));
        }
        else {
          const int npt = n / 2;
          lv_point_precise_t *pts =
            (lv_point_precise_t *) heap_caps_malloc(sizeof(lv_point_precise_t) * (size_t) npt,
                                                    MALLOC_CAP_SPIRAM);
          if (!pts) {
            lamb.log("lv-line-set-points: alloc of %s point(s) failed\n", ascii.dec((LL_int32) npt));
          }
          else {
            Sexpr_t p = lst;
            for (int i = 0; i < npt; i++) {
              mop3_gc_frame({
                pts[i].x = (lv_value_precise_t) lamb.car_mustbe_int32(p); p = lamb.cdr(p, env_exec);
                pts[i].y = (lv_value_precise_t) lamb.car_mustbe_int32(p); p = lamb.cdr(p, env_exec);
              });
            }
            lv_line_set_points(obj, pts, (uint32_t) npt);
            //! Free the OLD array only after LVGL has been pointed at the new one.  The bounds test
            //! is not redundant with `ll_lv_obj_get` above: that validates against the LIVE object
            //! count, this indexes a fixed-size table, and a future change to either must not be able
            //! to turn a valid handle into an out-of-range write here.
            if (hdl >= 0 && hdl < LL_LV_MAX_OBJS) {
              if (ll_lv_line_pts[hdl]) heap_caps_free(ll_lv_line_pts[hdl]);
              ll_lv_line_pts[hdl] = pts;
            }
            lv_obj_invalidate(obj);
            res = HASHT;
          }
        }
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-line-style HANDLE WIDTH COLOR) -> #t / #f.  Make a line widget actually visible.

    LVGL's DEFAULT LINE WIDTH IS 0, so a freshly created `lv_line` with valid points draws NOTHING
    and reports no error; the width is therefore set explicitly here.

    COLOR is RGB565, the same convention as `lcd-box`, so a caller can use one palette for both the
    raw panel calls and the LVGL widgets instead of converting between two. */
LL_MOP3_ARGV(lv_line_style)
{
  ME("::mop3_lv_line_style()"); LL_ARGV_ARITY(3, 3);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *obj = ll_lv_obj_get(argv[0]->mustbe_int32());
      if (ll_lv_ready && obj) {
        const LL_int32 w   = argv[1]->mustbe_int32();
        const LL_int32 c16 = argv[2]->mustbe_int32();
        //! RGB565 -> LVGL's 8-bit-per-channel colour.  Replicate the high bits into the low ones so
        //! full-scale input gives full-scale output: 0x1F -> 0xFF, not 0xF8.  Without that, "white"
        //! renders as a slightly grey white and nobody can say why.
        const uint8_t r5 = (uint8_t) ((c16 >> 11) & 0x1F);
        const uint8_t g6 = (uint8_t) ((c16 >> 5)  & 0x3F);
        const uint8_t b5 = (uint8_t) ( c16        & 0x1F);
        const uint8_t r8 = (uint8_t) ((r5 << 3) | (r5 >> 2));
        const uint8_t g8 = (uint8_t) ((g6 << 2) | (g6 >> 4));
        const uint8_t b8 = (uint8_t) ((b5 << 3) | (b5 >> 2));
        lv_obj_set_style_line_width(obj, (int32_t) w, LV_PART_MAIN);
        lv_obj_set_style_line_color(obj, lv_color_make(r8, g8, b8), LV_PART_MAIN);
        lv_obj_set_style_line_rounded(obj, true, LV_PART_MAIN);
        lv_obj_invalidate(obj);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-bar-create PARENT) -> handle | #f. */
LL_MOP3_ARGV(lv_bar_create)
{
  ME("::mop3_lv_bar_create()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *par = ll_lv_arg_obj(argv, nargs);
      if (ll_lv_ready && par) {
        int h = ll_lv_obj_put(lv_bar_create(par));
        if (h >= 0) res = lamb.mk_int32((LL_int32) h, env_exec);
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-label-set-text HANDLE STRING) -> #t/#f. */
LL_MOP3_ARGV(lv_label_set_text)
{
  ME("::mop3_lv_label_set_text()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1) {
        lv_label_set_text(o, argv[1]->mustbe_any_str_t()->any_str_get_chars());
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-obj-set-pos HANDLE X Y) -> #t/#f. */
LL_MOP3_ARGV(lv_obj_set_pos)
{
  ME("::mop3_lv_obj_set_pos()"); LL_ARGV_ARITY(3, 3);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1 && nargs > 2) {
        lv_obj_set_pos(o, (int32_t) argv[1]->mustbe_int32(),
                          (int32_t) argv[2]->mustbe_int32());
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-obj-set-size HANDLE W H) -> #t/#f. */
LL_MOP3_ARGV(lv_obj_set_size)
{
  ME("::mop3_lv_obj_set_size()"); LL_ARGV_ARITY(3, 3);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1 && nargs > 2) {
        lv_obj_set_size(o, (int32_t) argv[1]->mustbe_int32(),
                           (int32_t) argv[2]->mustbe_int32());
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-obj-set-style-text-color HANDLE RGB888) -> #t/#f. */
LL_MOP3_ARGV(lv_set_text_color)
{
  ME("::mop3_lv_set_text_color()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1) {
        lv_obj_set_style_text_color(o, lv_color_hex((uint32_t) argv[1]->mustbe_int32()),
                                    LV_PART_MAIN);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-obj-set-style-bg-color HANDLE RGB888 PART) -> #t/#f.  PART 0 = MAIN, 1 = INDICATOR. */
LL_MOP3_ARGV(lv_set_bg_color)
{
  ME("::mop3_lv_set_bg_color()"); LL_ARGV_ARITY(2, 3);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1) {
        LL_int32 part = (nargs > 2) ? argv[2]->mustbe_int32() : 0;
        lv_obj_set_style_bg_color(o, lv_color_hex((uint32_t) argv[1]->mustbe_int32()),
                                  part ? LV_PART_INDICATOR : LV_PART_MAIN);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-bar-set-range HANDLE LO HI) -> #t/#f. */
LL_MOP3_ARGV(lv_bar_set_range)
{
  ME("::mop3_lv_bar_set_range()"); LL_ARGV_ARITY(3, 3);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1 && nargs > 2) {
        lv_bar_set_range(o, (int32_t) argv[1]->mustbe_int32(),
                            (int32_t) argv[2]->mustbe_int32());
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-bar-set-value HANDLE N) -> #t/#f.  No animation: a HUD reports, it does not perform. */
LL_MOP3_ARGV(lv_bar_set_value)
{
  ME("::mop3_lv_bar_set_value()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1) {
        lv_bar_set_value(o, (int32_t) argv[1]->mustbe_int32(), LV_ANIM_OFF);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-obj-invalidate HANDLE) -> #t/#f.  Mark dirty so the next tick repaints it. */
LL_MOP3_ARGV(lv_obj_invalidate)
{
  ME("::mop3_lv_obj_invalidate()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t res = HASHF;
    lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
    if (o) { lv_obj_invalidate(o); res = HASHT; }
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-rssi! STRING) -> #t/#f.  Write the link-strength readout only.  Returns #f if
    `lvgl-smoke` has not built it, rather than reporting a write that did not happen. */
LL_MOP3_ARGV(lvgl_rssi)
{
  ME("::mop3_lvgl_rssi()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
      res = HASHF;
      if (ll_lv_rssi && nargs > 0) {
        lv_label_set_text(ll_lv_rssi, argv[0]->mustbe_any_str_t()->any_str_get_chars());
        lv_obj_invalidate(ll_lv_rssi);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

LL_MOP3_ARGV(lvgl_telemetry)
{
  ME("::mop3_lvgl_telemetry()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
      res = HASHF;
      if (ll_lv_bot && nargs > 0) {
        lv_label_set_text(ll_lv_bot, argv[0]->mustbe_any_str_t()->any_str_get_chars());
        lv_obj_invalidate(ll_lv_bot);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/* ------------------------------------------------------------------------
   THE CAMERA RECTANGLE, AS AN LVGL OBJECT.

   Writing straight into fb() (as `lcd-rgb565!` does) is wrong while LVGL owns the framebuffer:
   pixels written behind LVGL's back vanish at the next redraw of that area, with no error.

   So the frame is an `lv_image` over a buffer WE own.  LVGL composites it like
   any other object: it knows the area is occupied, redraws around it, and never
   paints over it.  Updating a frame is a memcpy into that buffer plus an
   invalidate -- no full-screen redraw, which is what keeps a 15 fps camera from
   costing 15 full renders a second.

   THE BUFFER IS NOT THE FRAMEBUFFER AND THAT COSTS 115,200 B OF PSRAM at
   240x240.  That is the price of letting LVGL composite, and it is worth it:
   the alternative is re-blitting the camera rectangle after every LVGL redraw,
   i.e. doing the copy anyway plus tracking when to do it. */
static uint8_t       *ll_lv_frame_buf = 0;
static lv_image_dsc_t ll_lv_frame_dsc;
static lv_obj_t      *ll_lv_frame_obj = 0;
static int            ll_lv_frame_w = 0, ll_lv_frame_h = 0;

/*! Camera-surface rotation in degrees CLOCKWISE (0/90/180/270), applied by `ll_jd_out` as it
    writes.  Set with `(lvgl-frame-rotate! DEG)`.  This is INDEPENDENT of `(lcd-init DEG)`, which
    turns the whole panel and only supports 0 and 180 -- the two exist because the panel's
    orientation is chosen by the radio and the mounting, while the image's orientation is chosen by
    where the camera happens to be pointing. */
static int ll_lv_frame_rot = 0;


/*! (lvgl-frame-create W H) -> #t/#f.  Centres a W x H RGB565 image on the screen. */
LL_MOP3_ARGV(lvgl_frame_create)
{
  ME("::mop3_lvgl_frame_create()"); LL_ARGV_ARITY(2, 2);
  ll_try {
    Sexpr_t res = HASHF;
    mop3_gc_frame({
      LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
      const int w = ll_lv_ready ? argv[0]->mustbe_int32() : 0;
      const int h = ll_lv_ready ? argv[1]->mustbe_int32() : 0;
      if (!ll_lv_ready) lamb.log("lvgl-frame-create: (lvgl-init) has not run\n");
      else if (w <= 0 || h <= 0) lamb.log("lvgl-frame-create: bad geometry\n");
      else {
        if (ll_lv_frame_obj) { lv_obj_del(ll_lv_frame_obj); ll_lv_frame_obj = 0; }
        if (ll_lv_frame_buf) { heap_caps_free(ll_lv_frame_buf); ll_lv_frame_buf = 0; }

        const size_t bytes = (size_t) w * (size_t) h * 2u;
        /*! 64-BYTE ALIGNED, BECAUSE `LV_DRAW_BUF_ALIGN` IS 64 AND PLAIN malloc IS NOT: this is the
            buffer LVGL reads pixels out of.  `bytes` is w*h*2 (115,200 for 240x240), an exact
            multiple of 64, which `heap_caps_aligned_alloc` requires. */
        ll_lv_frame_buf = (uint8_t *) heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM);
        if (!ll_lv_frame_buf) {
                lamb.log("lvgl-frame-create: PSRAM alloc of %s B failed\n", ascii.dec((LL_int32) bytes));
        }
        else {
          memset(ll_lv_frame_buf, 0, bytes);
          memset(&ll_lv_frame_dsc, 0, sizeof(ll_lv_frame_dsc));
          ll_lv_frame_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
          ll_lv_frame_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
          ll_lv_frame_dsc.header.w      = (uint32_t) w;
          ll_lv_frame_dsc.header.h      = (uint32_t) h;
          ll_lv_frame_dsc.header.stride = (uint32_t) (w * 2);
          ll_lv_frame_dsc.data_size     = (uint32_t) bytes;
          ll_lv_frame_dsc.data          = ll_lv_frame_buf;

          ll_lv_frame_obj = lv_image_create(lv_screen_active());
          lv_image_set_src(ll_lv_frame_obj, &ll_lv_frame_dsc);
          lv_obj_align(ll_lv_frame_obj, LV_ALIGN_CENTER, 0, 0);
          ll_lv_frame_w = w; ll_lv_frame_h = h;
                lamb.log("lvgl-frame: %sx%s RGB565 in PSRAM, composited by LVGL\n",
                   ascii.dec((LL_int32) w), ascii.dec((LL_int32) h));
          res = HASHT;
        }
      }
    });
    return res;
  }
  ll_catch();
}

/*! (lvgl-frame-testpat) -> #t.  Fill the frame with a generated gradient: a static image with
    no wire, no camera and no filesystem. */
LL_MOP3_ARGV(lvgl_frame_testpat)
{
  ME("::mop3_lvgl_frame_testpat()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
    Sexpr_t res = HASHF;
    if (!ll_lv_frame_buf) { lamb.log("lvgl-frame-testpat: no frame\n"); return HASHF; }
    uint16_t *px = (uint16_t *) ll_lv_frame_buf;
    for (int y = 0; y < ll_lv_frame_h; y++) {
      for (int x = 0; x < ll_lv_frame_w; x++) {
        const uint16_t r = (uint16_t) ((x * 31) / (ll_lv_frame_w - 1));
        const uint16_t g = (uint16_t) ((y * 63) / (ll_lv_frame_h - 1));
        const uint16_t b = (uint16_t) (31 - ((x * 31) / (ll_lv_frame_w - 1)));
        px[y * ll_lv_frame_w + x] = (uint16_t) ((r << 11) | (g << 5) | b);
      }
    }
    lv_obj_invalidate(ll_lv_frame_obj);        //!< only this area redraws, not the screen
    res = HASHT;
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-frame-fill! RGB565) -> #t/#f.  Fill the camera surface with ONE colour.
    Companion to `lvgl-frame-testpat`: the gradient answers "does the path carry varying data",
    this answers "does the panel carry a SINGLE value cleanly".

    WHY A UNIFORM FIELD IS THE RIGHT INSTRUMENT FOR A SUSPECTED DISPLAY FAULT.  A gradient cannot
    distinguish a per-channel or per-lane defect from the picture: every column already differs from
    its neighbour, so a column that comes out wrong has a plausible innocent explanation.  Fill the
    surface with one value and every pixel is its own control -- ANY structure visible on the glass
    is introduced after the framebuffer, because there is no structure in the data to misrender.
    Choose the two colours so the suspect channel is the only difference: a fault in one channel
    shows on a fill that USES that channel and disappears on one that does not.

    THIS PANEL WIRES AN RGB666 DISPLAY TO 16 DATA LINES WITH DB0 AND DB12 UNCONNECTED, so red and
    blue quantise in steps of 8 while green keeps all six bits -- green is the only channel with live
    wiring on every bit.  A green fill against a magenta one (magenta being green's absence) is
    therefore the two-arm test for the green path specifically.

    ALWAYS READ THE BUFFER BACK, with `lvgl-frame-pixel` or `lvgl-fb-pixel`, before believing what
    the glass shows: a fill that did not happen and a fill the panel renders wrong look identical. */
/*! (lvgl-frame-rotate! DEG) -> DEG or #f.  Rotate the camera surface, degrees CLOCKWISE.
    0, 90, 180 and 270 only; anything else is REFUSED rather than rounded, because a rotation that
    silently did nothing is indistinguishable from a camera that is mounted the way you expected.
    Takes effect on the NEXT frame decoded -- it changes where the decoder writes, not what is
    already on the surface. */
LL_MOP3_ARGV(lvgl_frame_rotate)
{
  ME("::mop3_lvgl_frame_rotate()"); LL_ARGV_ARITY(0, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      if (nargs == 0) res = lamb.mk_integer((LL_int32) ll_lv_frame_rot, env_exec);
      else {
        const LL_int32 d = argv[0]->mustbe_int32();
        if (d == 0 || d == 90 || d == 180 || d == 270) {
          ll_lv_frame_rot = (int) d;
          res = lamb.mk_integer(d, env_exec);
        }
        else lamb.log("lvgl-frame-rotate!: %s is not 0/90/180/270 -- unchanged\n", ascii.dec(d));
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

LL_MOP3_ARGV(lvgl_frame_fill)
{
  ME("::mop3_lvgl_frame_fill()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t res = HASHF;
    mop3_gc_frame({
      LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
      if (!ll_lv_frame_buf) lamb.log("lvgl-frame-fill!: no frame\n");
      else if (!argv[0]->is_any_int()) lamb.log("lvgl-frame-fill!: wants one RGB565 integer 0..65535\n");
      else {
        const LL_int32 v = argv[0]->mustbe_int32();
        if (v < 0 || v > 65535) lamb.log("lvgl-frame-fill!: %s is not an RGB565 value\n", ascii.dec(v));
        else {
          uint16_t *px = (uint16_t *) ll_lv_frame_buf;
          const uint16_t c = (uint16_t) v;
          const int n = ll_lv_frame_w * ll_lv_frame_h;
          for (int i = 0; i < n; i++) px[i] = c;
          lv_obj_invalidate(ll_lv_frame_obj);    //!< only this area redraws, not the screen
          res = HASHT;
        }
      }
    });
    return res;
  }
  ll_catch();
}

/*! (lvgl-frame-write! BVEC) -> #t/#f.  Copy one RGB565 frame in.  This is the call the
    camera path makes.
    REFUSES a short buffer rather than reading past it -- a truncated frame is a
    plausible thing to receive over a link, so it must not be a memory error. */
LL_MOP3_ARGV(lvgl_frame_write)
{
  ME("::mop3_lvgl_frame_write()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t res = HASHF;
    mop3_gc_frame({
      LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
      if (!ll_lv_frame_buf) lamb.log("lvgl-frame-write!: no frame\n");
      else {
        Sexpr_t   bv = argv[0];
        LL_int32  nbytes; ByteVec_t elems;
        bv->any_bvec_get_info(nbytes, elems);
        const LL_int32 want = (LL_int32) (ll_lv_frame_w * ll_lv_frame_h * 2);
        if (nbytes < want) {
                lamb.log("lvgl-frame-write!: short frame, %s of %s bytes -- dropped\n",
                   ascii.dec(nbytes), ascii.dec(want));
        }
        else {
          memcpy(ll_lv_frame_buf, elems, (size_t) want);
          lv_obj_invalidate(ll_lv_frame_obj);
          res = HASHT;
        }
      }
    });
    return res;
  }
  ll_catch();
}

/* ------------------------------------------------------------------------
   JPEG STRAIGHT ONTO THE GLASS.

   JPEG rather than RGB565 is a WIRE decision: 240x240 RGB565 is 115,200 B per
   frame, while the camera's JPEGs are a few KB.  `lvgl-frame-write!` (RGB565)
   is kept too: it cannot fail on a frame the decoder rejects, and a camera that
   emits RGB565 directly skips a decode.

   THE CACHE DROP IS LOAD-BEARING.  LVGL caches decoded images KEYED ON THE
   SOURCE POINTER.  Feeding successive frames through one `lv_image_dsc_t`
   without dropping it shows FRAME ONE FOREVER: every later frame is a cache
   hit on a pointer that has not changed.  The picture is correct, static, and
   gives no error -- the worst kind of wrong, and exactly what a camera feed
   that "works but never updates" would look like. */
static uint8_t       *ll_lv_jpg_buf = 0;
static size_t         ll_lv_jpg_cap = 0;
static lv_image_dsc_t ll_lv_jpg_dsc;
static int            ll_lv_jpg_w = 0, ll_lv_jpg_h = 0;
static size_t         ll_lv_jpg_cap_used = 0;

static const uint8_t ll_lv_test_jpg[] = {
  0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x06, 0x04, 0x05, 0x06, 0x05, 0x04, 0x06,
  0x06, 0x05, 0x06, 0x07, 0x07, 0x06, 0x08, 0x0A, 0x10, 0x0A, 0x0A, 0x09, 0x09, 0x0A, 0x14, 0x0E,
  0x0F, 0x0C, 0x10, 0x17, 0x14, 0x18, 0x18, 0x17, 0x14, 0x16, 0x16, 0x1A, 0x1D, 0x25, 0x1F, 0x1A,
  0x1B, 0x23, 0x1C, 0x16, 0x16, 0x20, 0x2C, 0x20, 0x23, 0x26, 0x27, 0x29, 0x2A, 0x29, 0x19, 0x1F,
  0x2D, 0x30, 0x2D, 0x28, 0x30, 0x25, 0x28, 0x29, 0x28, 0xFF, 0xDB, 0x00, 0x43, 0x01, 0x07, 0x07,
  0x07, 0x0A, 0x08, 0x0A, 0x13, 0x0A, 0x0A, 0x13, 0x28, 0x1A, 0x16, 0x1A, 0x28, 0x28, 0x28, 0x28,
  0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28,
  0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28,
  0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0x28, 0xFF, 0xC0,
  0x00, 0x11, 0x08, 0x00, 0xF0, 0x00, 0xF0, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
  0x01, 0xFF, 0xC4, 0x00, 0x16, 0x00, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0xFF, 0xC4, 0x00, 0x15, 0x10, 0x01, 0x01,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11,
  0xFF, 0xC4, 0x00, 0x16, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x07, 0xFF, 0xC4, 0x00, 0x16, 0x11, 0x01, 0x01, 0x01,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x13,
  0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xD6, 0x95,
  0x14, 0xAC, 0xC3, 0x36, 0xBF, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B,
  0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5,
  0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45,
  0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29,
  0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x68, 0xA5, 0x45, 0x2A, 0xEC,
  0xD2, 0xDA, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66,
  0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A,
  0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9,
  0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51,
  0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0x29, 0x51, 0x4A, 0xBB, 0x34, 0x96, 0xBA, 0x54,
  0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52,
  0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99,
  0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96,
  0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA,
  0x54, 0x52, 0x99, 0x96, 0x8A, 0x54, 0x0B, 0xB3, 0x4B, 0x6B, 0xA5, 0x40, 0x66, 0x5A, 0xE9, 0x50,
  0x19, 0x96, 0xBA, 0x54, 0x06, 0x65, 0xAE, 0x95, 0x01, 0x99, 0x6B, 0xA5, 0x40, 0x66, 0x5A, 0xE9,
  0x50, 0x19, 0x96, 0xBA, 0x54, 0x06, 0x65, 0xAE, 0x95, 0x01, 0x99, 0x6B, 0xA5, 0x40, 0x66, 0x5A,
  0xE9, 0x50, 0x19, 0x96, 0xBA, 0x54, 0x06, 0x65, 0xAE, 0x95, 0x01, 0x99, 0x6B, 0xA5, 0x40, 0x66,
  0x5A, 0xE9, 0x50, 0x19, 0x96, 0x8A, 0x54, 0x0B, 0x73, 0x4B, 0x6B, 0xA5, 0x40, 0x66, 0x5A, 0xE9,
  0x50, 0x19, 0x96, 0xBA, 0x54, 0x06, 0x65, 0xAE, 0x95, 0x01, 0x99, 0x6B, 0xA5, 0x40, 0x66, 0x5A,
  0xE9, 0x50, 0x19, 0x96, 0xBA, 0x54, 0x06, 0x65, 0xAE, 0x95, 0x01, 0x99, 0x6B, 0xA5, 0x40, 0x66,
  0x5A, 0xE9, 0x50, 0x19, 0x96, 0xBA, 0x54, 0x06, 0x65, 0xAE, 0x95, 0x01, 0x99, 0x6B, 0xA5, 0x40,
  0x66, 0x5A, 0xE9, 0x50, 0x19, 0x96, 0x8A, 0x54, 0x52, 0xAE, 0xCD, 0x25, 0xAE, 0x95, 0x14, 0xA6,
  0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65,
  0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE,
  0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95,
  0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14,
  0xA6, 0x65, 0xA2, 0x95, 0x14, 0xAB, 0xB3, 0x4B, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45,
  0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29,
  0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99,
  0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B,
  0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x68, 0xA5,
  0x4D, 0x2A, 0xEC, 0xD2, 0xDA, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9,
  0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53,
  0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A,
  0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66,
  0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0xA9, 0x53, 0x4A, 0x66, 0x5A, 0x29, 0x51, 0x4A, 0xBB, 0x34,
  0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96,
  0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA,
  0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54,
  0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52,
  0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0x8A, 0x54, 0x52, 0xAE, 0xCD, 0x2D, 0xAE, 0x95, 0x14,
  0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6,
  0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65,
  0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE,
  0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95,
  0x14, 0xA6, 0x65, 0xA2, 0x95, 0x14, 0xAB, 0x73, 0x4B, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5,
  0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45,
  0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29,
  0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99,
  0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x68,
  0xA5, 0x45, 0x2A, 0xFC, 0xD2, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A,
  0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9,
  0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51,
  0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A,
  0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0xE9, 0x51, 0x4A, 0x66, 0x5A, 0x29, 0x51, 0x4A, 0xB7,
  0x34, 0xB6, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99,
  0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96,
  0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA,
  0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0xBA, 0x54,
  0x52, 0x99, 0x96, 0xBA, 0x54, 0x52, 0x99, 0x96, 0x8A, 0x54, 0x52, 0xAE, 0xCD, 0x2D, 0xAE, 0x95,
  0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14,
  0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6,
  0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65,
  0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE, 0x95, 0x14, 0xA6, 0x65, 0xAE,
  0x95, 0x14, 0xA6, 0x65, 0xA2, 0x95, 0x14, 0xAB, 0xB3, 0x49, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B,
  0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5,
  0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45,
  0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29,
  0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99, 0x6B, 0xA5, 0x45, 0x29, 0x99,
  0x6F, 0xFF, 0xD9,
};

/*! --- JPEG -> the frame's OWN RGB565 BUFFER, decoded by us -------------------------------------
    WHY WE DO NOT HAND THE JPEG TO LVGL.  `lv_image_set_src` with an encoded (LV_COLOR_FORMAT_RAW)
    descriptor puts the image in the hands of LVGL's decoder chain, which on this board ACCEPTS the
    bytes and renders nothing.  So the JPEG is decoded here into the frame's own RGB565 buffer and
    the widget points at that buffer permanently.
    `lv_image_decoder_get_info` is NOT verification: for a memory source it tests three magic
    bytes and echoes the caller's own dimensions.  Read a pixel back out of this buffer instead. */
struct ll_jpg_feed { const uint8_t *p; size_t len; size_t off; };

//! tjpgd input: hand over bytes from memory.  `buf == NULL` means SKIP, not read.
static size_t ll_jd_in(JDEC *jd, uint8_t *buf, size_t n)
{
  ll_jpg_feed *f = (ll_jpg_feed *) jd->device;
  const size_t left = f->len - f->off;
  if (n > left) n = left;
  if (buf && n) memcpy(buf, f->p + f->off, n);
  f->off += n;
  return n;
}

/*! tjpgd output: an RGB888 rectangle (JD_FORMAT 0), converted to RGB565 into the frame buffer.
    The packing is the one `mop3_lvgl_frame_testpat` uses, which is the packing PROVEN to display
    on this panel -- matched deliberately rather than derived, so the two paths cannot disagree.
    Advances `src` for every pixel even when clipped, or the rectangle would shear. */

static int ll_jd_out(JDEC *jd, void *bitmap, JRECT *rect)
{
  LV_UNUSED(jd);
  /*! TJPGD EMITS **BGR**, NOT RGB, AND ITS OWN COMMENT SAYS OTHERWISE.  `JD_FORMAT 0` is documented
      as "RGB output" and `jd_decomp`'s prototype comment repeats it, but the packing loop in
      tjpgd.c writes B, then G, then R (lines 885-887 of the vendored copy).  Taking the comment at
      its word swaps red and blue on every pixel.

      On a vertical red-to-blue gradient a red/blue swap looks exactly like a vertical flip, so
      check with a pixel read back from the BUFFER (`lvgl-frame-pixel`) against a host decode, not
      by eye. */
  /*! ROTATION IS APPLIED HERE, AT THE DESTINATION INDEX, AND NOT BY THE PANEL.
      The ST7701's MADCTL offers 0 and 180 only -- 90 and 270 need its MV bit, and neither the
      framebuffer stride nor LVGL's width/height follow that, so the panel would show a scrambled
      image from a call that reported success.  Rotating the CAMERA SURFACE instead costs nothing:
      the decoder is already writing pixel by pixel, so turning the write index is free, and the
      surface is square, so no geometry changes.
      `ll_lv_frame_rot` is degrees CLOCKWISE as the viewer sees it: 90 sends the image's top edge to
      the viewer's right. */
  const uint8_t *src = (const uint8_t *) bitmap;
  const int W = ll_lv_frame_w, H = ll_lv_frame_h;
  for (int y = rect->top; y <= rect->bottom; y++) {
    for (int x = rect->left; x <= rect->right; x++) {
      const uint8_t b = src[0], g = src[1], r = src[2];   //!< BGR, per tjpgd.c:885-887
      src += 3;
      if (y < 0 || y >= H || x < 0 || x >= W) continue;   //!< clipped, but src already advanced
      int dx = x, dy = y;
      switch (ll_lv_frame_rot) {
        case  90: dx = (H - 1) - y; dy = x;             break;
        case 180: dx = (W - 1) - x; dy = (H - 1) - y;   break;
        case 270: dx = y;           dy = (W - 1) - x;   break;
        default:  break;                                 //!< 0
      }
      if (dx < 0 || dx >= W || dy < 0 || dy >= H) continue;
      //! The packing `mop3_lvgl_frame_testpat` uses, which is the one proven to display here.
      ((uint16_t *) ll_lv_frame_buf)[(size_t) dy * (size_t) W + (size_t) dx] =
        (uint16_t) (((uint16_t) (r >> 3) << 11)
                  | ((uint16_t) (g >> 2) <<  5)
                  |  (uint16_t) (b >> 3));
    }
  }
  return 1;                                    //!< non-zero = continue
}

//! Hand `nbytes` of JPEG to the frame object.  Shared by the test pattern and the wire.
static bool ll_lv_show_jpeg(Lamb &lamb, const uint8_t *src, size_t nbytes)
{
  bool ok = true;
  if (!ll_lv_frame_obj || !ll_lv_frame_buf) {
    lamb.log("jpeg: no frame -- (lvgl-frame-create W H) first\n");
    ok = false;
  }
  //! The workspace is tjpgd's own recommendation (lv_tjpgd uses the same 4096).  Internal DRAM is
  //! not required, and this runs once per frame, so it is allocated and freed per call rather than
  //! held -- a permanent 4 KB in a board this tight is not worth saving 20 us.
  uint8_t *work = 0;
  if (ok) {
    work = (uint8_t *) heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!work) { lamb.log("jpeg: workspace alloc failed\n"); ok = false; }
  }
  if (ok) {
    ll_jpg_feed feed = { src, nbytes, 0 };
    JDEC        jd;
    JRESULT     rc = jd_prepare(&jd, ll_jd_in, work, 4096, &feed);
    if (rc != JDR_OK) {
      lamb.log("jpeg: jd_prepare rejected %s bytes (rc=%s)\n",
               ascii.dec((LL_int32) nbytes), AsciiConverter().dec((LL_int32) rc));
      ok = false;
    }
    else {
      /*! THE PANEL SHOWS A VIEW OF THE CAPTURED IMAGE, NOT A CROP OF IT: capture resolution is
          chosen for what the image is FOR, and the panel renders a scaled view of whatever arrives.

          TJpgDec's third `jd_decomp` argument is a power-of-two downscale -- 0,1,2,3 = 1/1,1/2,1/4,
          1/8 -- applied DURING decode, so the large image is never materialised.  That matters on
          this board: a full 800x600 RGB565 buffer is 960 KB and there is nowhere to put it.
          Pick the SMALLEST scale whose result still fits, so the view is as sharp as the widget
          can show. */
      int jscale = 0;
#if JD_USE_SCALE
      while (jscale < 3 &&
             (((int) jd.width >> jscale) > ll_lv_frame_w ||
              ((int) jd.height >> jscale) > ll_lv_frame_h))
        jscale++;
#else
      /*! DESCALING IS COMPILED OUT OF THIS TJpgDec, so a non-zero scale is not merely
          ineffective -- `jd_decomp` REJECTS it with `JDR_PAR` and the frame does not decode at all.

          LVGL's `tjpgdcnf.h` sets `JD_USE_SCALE 0` with a bare `#define`, so it cannot be
          overridden from the build flags -- hence a compile-time branch here.  If descaling is
          ever turned on there, this code needs no change. */
      (void) jscale;
#endif
      //! Larger than the widget and unable to scale -- clipping is the honest fallback, and it is
      //! reported, because the capture size and the widget size then genuinely disagree.
      if (((int) jd.width >> jscale) > ll_lv_frame_w ||
          ((int) jd.height >> jscale) > ll_lv_frame_h)
        lamb.log("jpeg: %sx%s will not fit %sx%s even at 1/8 -- clipped\n",
                 ascii.dec((LL_int32) jd.width),  AsciiConverter().dec((LL_int32) jd.height),
                 AsciiConverter().dec((LL_int32) ll_lv_frame_w),
                 AsciiConverter().dec((LL_int32) ll_lv_frame_h));
      rc = jd_decomp(&jd, ll_jd_out, jscale);
      if (rc != JDR_OK) {
        lamb.log("jpeg: jd_decomp failed (rc=%s)\n", ascii.dec((LL_int32) rc));
        ok = false;
      }
      else {
        //! REPORT THE DISPLAYED SIZE, NOT THE CAPTURED ONE.  `lvgl-frame-info` is used to check
        //! what is on the glass; returning the pre-scale dimensions would make a correctly scaled
        //! view look like a mismatch.  The captured size is still knowable -- it is what the sender
        //! put in the frame header.
        ll_lv_jpg_w = (int) jd.width >> jscale; ll_lv_jpg_h = (int) jd.height >> jscale;
        ll_lv_jpg_cap_used = nbytes;
        /*! KEEP THE WIDGET ON THE RGB565 DESCRIPTOR.  It already points there from
            `lvgl-frame-create`; re-setting it costs nothing and makes this function correct even
            if something else pointed the widget at an encoded source in between. */
        lv_image_set_src(ll_lv_frame_obj, &ll_lv_frame_dsc);
        lv_obj_invalidate(ll_lv_frame_obj);
      }
    }
  }
  if (work) heap_caps_free(work);
  return ok;                                   //!< SINGLE EXIT
}

/*! (lvgl-frame-pixel X Y) -> the RGB565 value in the frame buffer at X,Y, or #f.
    Makes "is the picture right?" mechanical: decode the same image on the host and compare a
    handful of coordinates, so a wrong orientation, colour order or corrupted column shows up as
    numbers.
    Reads the BUFFER, not the panel, so it proves what was decoded and not what was scanned out --
    those are different claims and this one is the narrower. */
LL_MOP3_ARGV(lvgl_frame_pixel)
{
  ME("::mop3_lvgl_frame_pixel()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      const LL_int32 x = argv[0]->mustbe_int32();
      const LL_int32 y = argv[1]->mustbe_int32();
      if (ll_lv_frame_buf && x >= 0 && y >= 0 && x < ll_lv_frame_w && y < ll_lv_frame_h) {
        const uint16_t px = ((const uint16_t *) ll_lv_frame_buf)[(size_t) y * (size_t) ll_lv_frame_w
                                                                 + (size_t) x];
        res = lamb.mk_integer((LL_int32) px, env_exec);
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-fb-pixel X Y) -> the RGB565 value in the SCANNED FRAMEBUFFER at screen X,Y, or #f.
    The companion to `lvgl-frame-pixel`, which reads the image SOURCE buffer.  This reads the
    framebuffer the RGB peripheral scans, after LVGL has composited into it:
      source correct + framebuffer WRONG  -> the compositing or the flush copy put it there
      source correct + framebuffer RIGHT  -> nothing in software did; it is the scan or the wiring */
LL_MOP3_ARGV(lvgl_fb_pixel)
{
  ME("::mop3_lvgl_fb_pixel()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      const LL_int32  x = argv[0]->mustbe_int32();
      const LL_int32  y = argv[1]->mustbe_int32();
      const LL_Panel *p = ll_panel_active();
      const uint16_t *fb = (p && p->fb) ? p->fb() : 0;
      if (fb && x >= 0 && y >= 0 && x < p->w && y < p->h)
        res = lamb.mk_integer((LL_int32) fb[(size_t) y * (size_t) p->w + (size_t) x], env_exec);
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-fb-pixel-dma X Y) -> RGB565 or #f.  Read the framebuffer pixel THE DISPLAY CONTROLLER
    WOULD FETCH, by invalidating the containing cache line first.

    WHY THIS EXISTS, AND WHY `lvgl-fb-pixel` ALONE CAN MISLEAD.  `lvgl-fb-pixel` is an ordinary CPU
    read, so it is served from the data cache -- the same cache the CPU wrote through.  The RGB DMA
    does NOT go through that cache; it fetches from PSRAM.  So the two can disagree, and when they
    do, a CPU read reports the framebuffer as perfect while the panel scans out something else.

    Pair the two readers: a DISAGREEMENT localises a fault to cache write-back; an AGREEMENT puts
    it past the framebuffer.

    HAZARD, stated because this is a diagnostic and not a general-purpose accessor: an invalidate
    DISCARDS any dirty bytes in that cache line rather than writing them back, so calling this while
    a render is in flight can drop up to one line's worth of just-drawn pixels. It is 64 bytes and the
    next repaint restores them, which is an acceptable price for a measurement and NOT acceptable
    inside a render path. */
LL_MOP3_ARGV(lvgl_fb_pixel_dma)
{
  ME("::mop3_lvgl_fb_pixel_dma()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      const LL_int32  x = argv[0]->mustbe_int32();
      const LL_int32  y = argv[1]->mustbe_int32();
      const LL_Panel *p = ll_panel_active();
      const uint16_t *fb = (p && p->fb) ? p->fb() : 0;
      if (fb && x >= 0 && y >= 0 && x < p->w && y < p->h) {
        const uint16_t *addr = fb + (size_t) y * (size_t) p->w + (size_t) x;
        /*! REPORT THE INVALIDATE'S STATUS, DO NOT ASSUME IT HAPPENED.  If esp_cache_msync refuses the
            call -- wrong alignment, a region it does not consider cacheable, a flag combination it
            rejects -- the read below simply returns the CACHED value, and this mop becomes an
            expensive alias for the plain reader.  It would then AGREE with it unconditionally, and an
            agreement from an instrument that cannot disagree is indistinguishable from a real result.
            So the caller gets (PIXEL RC): rc 0 means the line really was invalidated and the pixel is
            what memory holds; any other rc means the comparison is void, not that the buffers match. */
        /*! ALIGN TO THE CACHE LINE -- AN UNALIGNED INVALIDATE IS REFUSED, NOT SILENTLY WIDENED.
            `ESP_CACHE_MSYNC_FLAG_UNALIGNED` is tolerated for a WRITE-BACK but rejected for an
            INVALIDATE (M2C) with ESP_ERR_INVALID_ARG (258), because dropping a partial line would
            discard a neighbour's dirty bytes that were never written back.
            So round the address DOWN to a 64-byte boundary and invalidate a whole line.  64 is used
            rather than a queried line size because it is the larger of the two the S3 data cache
            uses, and over-aligning an invalidate is safe where under-aligning is refused. */
        const uintptr_t line = (uintptr_t) addr & ~(uintptr_t) 63;
        const esp_err_t rc = esp_cache_msync((void *) line, 64, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        /*! One frame: `px` stays rooted across the allocations that follow it, and a throw out of
            any of them unwinds the depth. */
        mop3_gc_frame({
            mop3_gcroot_Sexpr_t(px, lamb.mk_integer((LL_int32) *addr, env_exec));
            Sexpr_t rcv = lamb.mk_integer((LL_int32) rc, env_exec);   //!< argument to the very next cons
            res = lamb.cons(px, lamb.cons(rcv, NIL, env_exec), env_exec);
        });
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-frame-info) -> (w h bytes) of the last image the DECODER accepted, or #f.
    Exists because "what did the camera actually send?" is the first question when a frame does
    not appear, and guessing it from the sender's configuration is how you chase the wrong end. */
LL_MOP3_ARGV(lvgl_frame_info)
{
  ME("::mop3_lvgl_frame_info()"); LL_ARGV_ARITY(0, 0);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      res = HASHF;
      if (ll_lv_jpg_w > 0) {
        /*! One frame for all three pushes, so a throw out of `cons` unwinds the depth too. */
        mop3_gc_frame({
            mop3_gcroot_Sexpr_t(n, lamb.mk_integer((LL_int32) ll_lv_jpg_cap_used, env_exec));
            mop3_gcroot_Sexpr_t(h, lamb.mk_integer((LL_int32) ll_lv_jpg_h, env_exec));
            mop3_gcroot_Sexpr_t(w, lamb.mk_integer((LL_int32) ll_lv_jpg_w, env_exec));
            res = lamb.cons(w, lamb.cons(h, lamb.cons(n, NIL, env_exec), env_exec), env_exec);
        });
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-frame-jpeg! BVEC) -> #t/#f.  THE call the camera path makes. */
LL_MOP3_ARGV(lvgl_frame_jpeg)
{
  ME("::mop3_lvgl_frame_jpeg()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
      Sexpr_t   bv = argv[0];
      LL_int32  nbytes; ByteVec_t elems;
      bv->any_bvec_get_info(nbytes, elems);
      res = HASHF;
      if (nbytes < 4) lamb.log("lvgl-frame-jpeg!: %d bytes is not an image -- dropped\n", (int) nbytes);
      else res = ll_lv_show_jpeg(lamb, (const uint8_t *) elems, (size_t) nbytes) ? HASHT : HASHF;
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-frame-jpeg-testpat) -> #t.  Decode a real 1,411-byte JPEG built into the
    firmware, so the decoder is proved without the camera or the link. */
LL_MOP3_ARGV(lvgl_frame_jpeg_testpat)
{
  ME("::mop3_lvgl_frame_jpeg_testpat()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    LlLvGuard _lvg;                            //!< LVGL is not thread-safe; the render task holds this too
    Sexpr_t res = ll_lv_show_jpeg(lamb, ll_lv_test_jpg, sizeof(ll_lv_test_jpg)) ? HASHT : HASHF;
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/* ---------------------------------------------------------------------------------------------
   CONTAINERS, STYLE AND INPUT -- for building a screen of many boxes, such as a status board.
   Same rules as the shim above: one LVGL call each, handles not pointers.
   --------------------------------------------------------------------------------------------- */

/*! (lv-obj-create PARENT) -> handle | #f.  A plain container, the base object every widget is
    built on.  Use it for a box (a tile, a panel) and put labels and bars inside it. */
LL_MOP3_ARGV(lv_obj_create)
{
  ME("::mop3_lv_obj_create()"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;
      res = HASHF;
      lv_obj_t *par = ll_lv_arg_obj(argv, nargs);
      if (ll_lv_ready && par) {
        int h = ll_lv_obj_put(lv_obj_create(par));
        if (h >= 0) res = lamb.mk_int32((LL_int32) h, env_exec);
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-obj-delete HANDLE) -> #t / #f.  Delete an object and everything inside it.  The handles of
    the object and of all its children stop working (they are refused from then on), and their
    slots are reused.  A screen cannot be deleted this way; #f. */
LL_MOP3_ARGV(lv_obj_delete)
{
  ME("::mop3_lv_obj_delete()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    LlLvGuard _lvg;
    Sexpr_t res = HASHF;
    lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
    if (o && lv_obj_get_parent(o)) {
      //! Forget every handle at or below `o` BEFORE deleting, so none can reach freed memory.
      for (int i = 0; i < ll_lv_nobjs; i++) {
        for (lv_obj_t *q = ll_lv_objs[i]; q; q = lv_obj_get_parent(q)) {
          if (q == o) {
            if (ll_lv_line_pts[i]) { heap_caps_free(ll_lv_line_pts[i]); ll_lv_line_pts[i] = 0; }
            ll_lv_click_on[i] = false;
            ll_lv_objs[i] = 0;
            break;
          }
        }
      }
      for (int i = 0; i < ll_lv_clickq_n; i++) if (!ll_lv_objs[ll_lv_clickq[i]]) ll_lv_clickq[i] = -1;
      lv_obj_delete(o);
      res = HASHT;
    }
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

//! 'hidden / 'clickable / 'scrollable -> the LVGL flag, or 0 for any other symbol.
static lv_obj_flag_t ll_lv_flag(Lamb &lamb, Sexpr_t sym)
{
  lv_obj_flag_t res = (lv_obj_flag_t) 0;
  if (sym->is_any_sym_atom()) {
    Charst_t n = sym->any_sym_get_chars();
    if      (!strcmp(n, "hidden"))     res = LV_OBJ_FLAG_HIDDEN;
    else if (!strcmp(n, "clickable"))  res = LV_OBJ_FLAG_CLICKABLE;
    else if (!strcmp(n, "scrollable")) res = LV_OBJ_FLAG_SCROLLABLE;
  }
  (void) lamb;
  return res;
}

/*! (lv-obj-add-flag HANDLE FLAG) / (lv-obj-remove-flag HANDLE FLAG) -> #t / #f.
    FLAG is one of the symbols `hidden`, `clickable`, `scrollable`; any other raises.
    An object made `clickable` here reports its clicks through `(lvgl-clicked)`. */
static Sexpr_t ll_lv_flag_op(Lamb &lamb, Sexpr_t *argv, int nargs, bool add, const char *me)
{
  Sexpr_t res = HASHF;
  LlLvGuard _lvg;
  lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
  if (nargs < 2) throw lamb.mk_syserror("%s: wants a handle and a flag", me);
  const lv_obj_flag_t f = ll_lv_flag(lamb, argv[1]);
  if (!f) throw lamb.mk_syserror("%s: flag must be hidden, clickable or scrollable", me);
  if (o) {
    if (add) lv_obj_add_flag(o, f); else lv_obj_remove_flag(o, f);
    if (add && f == LV_OBJ_FLAG_CLICKABLE) {
      const int h = ll_lv_obj_find(o);
      if (h >= 0 && !ll_lv_click_on[h]) {
        lv_obj_add_event_cb(o, ll_lv_click_cb, LV_EVENT_CLICKED, 0);
        ll_lv_click_on[h] = true;
      }
    }
    res = HASHT;
  }
  return res;
}

LL_MOP3_ARGV(lv_obj_add_flag)
{
  ME("::mop3_lv_obj_add_flag()"); LL_ARGV_ARITY(2, 2);
  ll_try { (void) env_exec; return ll_lv_flag_op(lamb, argv, nargs, true, me); }
  ll_catch();
}

LL_MOP3_ARGV(lv_obj_remove_flag)
{
  ME("::mop3_lv_obj_remove_flag()"); LL_ARGV_ARITY(2, 2);
  ll_try { (void) env_exec; return ll_lv_flag_op(lamb, argv, nargs, false, me); }
  ll_catch();
}

/*! (lv-obj-set-style-border HANDLE WIDTH RGB888) -> #t / #f.  Border width in pixels (0 for none)
    and colour. */
LL_MOP3_ARGV(lv_set_border)
{
  ME("::mop3_lv_set_border()"); LL_ARGV_ARITY(3, 3);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1 && nargs > 2) {
        lv_obj_set_style_border_width(o, (int32_t) argv[1]->mustbe_int32(), LV_PART_MAIN);
        lv_obj_set_style_border_color(o, lv_color_hex((uint32_t) argv[2]->mustbe_int32()),
                                      LV_PART_MAIN);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lv-obj-set-style-radius HANDLE R) -> #t / #f.  Corner radius in pixels. */
LL_MOP3_ARGV(lv_set_radius)
{
  ME("::mop3_lv_set_radius()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (o && nargs > 1) {
        lv_obj_set_style_radius(o, (int32_t) argv[1]->mustbe_int32(), LV_PART_MAIN);
        res = HASHT;
      }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

//! Point size -> a compiled-in font, or NULL.  Which sizes exist is decided in lv_conf.h.
static const lv_font_t *ll_lv_font(LL_int32 pt)
{
  const lv_font_t *res = 0;
  switch (pt) {
#if LV_FONT_MONTSERRAT_14
    case 14: res = &lv_font_montserrat_14; break;
#endif
#if LV_FONT_MONTSERRAT_16
    case 16: res = &lv_font_montserrat_16; break;
#endif
#if LV_FONT_MONTSERRAT_20
    case 20: res = &lv_font_montserrat_20; break;
#endif
#if LV_FONT_MONTSERRAT_24
    case 24: res = &lv_font_montserrat_24; break;
#endif
#if LV_FONT_MONTSERRAT_32
    case 32: res = &lv_font_montserrat_32; break;
#endif
#if LV_FONT_MONTSERRAT_48
    case 48: res = &lv_font_montserrat_48; break;
#endif
    default: break;
  }
  return res;
}

/*! (lv-obj-set-style-text-font HANDLE SIZE) -> #t / #f.  Choose a font by point size.  The sizes
    available are the ones compiled into this build -- 14, 16, 20 and 24 everywhere, plus 32 and
    48 in the desktop build; any other size raises. */
LL_MOP3_ARGV(lv_set_text_font)
{
  ME("::mop3_lv_set_text_font()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  ll_try {
    mop3_gc_frame({
      LlLvGuard _lvg;
      res = HASHF;
      lv_obj_t *o = ll_lv_arg_obj(argv, nargs);
      if (nargs < 2) throw lamb.mk_syserror("%s: wants a handle and a size", me);
      const LL_int32 pt = argv[1]->mustbe_int32();
      const lv_font_t *f = ll_lv_font(pt);
      if (!f) throw lamb.mk_syserror("%s: no %s point font in this build", me, AC().dec(pt));
      if (o) { lv_obj_set_style_text_font(o, f, LV_PART_MAIN); res = HASHT; }
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-clicked) -> list of handles clicked since the last call, oldest first; '() if none.
    Only objects made clickable with `(lv-obj-add-flag H 'clickable)` are reported.  The queue
    holds the last 32 clicks; older ones are dropped if the program does not read it. */
LL_MOP3_ARGV(lvgl_clicked)
{
  ME("::mop3_lvgl_clicked()"); LL_ARGV_ARITY(0, 0);
  Sexpr_t res = NIL;
  ll_try {
    mop3_gc_frame({
      for (int i = ll_lv_clickq_n - 1; i >= 0; i--) {
        if (ll_lv_clickq[i] < 0) continue;     //!< its object was deleted
        mop3_gc_frame({
          rootstack.push(res);
          res = lamb.cons(lamb.mk_int32((LL_int32) ll_lv_clickq[i], env_exec), res, env_exec);
        });
      }
      ll_lv_clickq_n = 0;
    });
    return res;                                //!< SINGLE EXIT
  }
  ll_catch();
}

/*! (lvgl-quit?) -> #t once the user has closed the display's window, else #f.  A program's loop
    tests it to end cleanly.  Always #f on a panel with no window. */
LL_MOP3_ARGV(lvgl_quit_q)
{ ME("::mop3_lvgl_quit_q()"); LL_ARGV_ARITY(0, 0);
  (void) lamb;(void) env_exec;
  return ll_lv_quit ? HASHT : HASHF;
}

#endif  // LL_LVGL

/*! Installer.  Defined UNCONDITIONALLY so main.cpp's table needs no #if -- on a build
    without LVGL it binds nothing, which leaves `lvgl-*` UNBOUND rather than stubbed.
    An unbound symbol raises; a stub returns success and does nothing. */
Sexpr_t Lvgl_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::Lvgl_install_mop3()");
  ll_try {
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
#if LL_LVGL
        static const Lamb::Mop3Def lvgl_procs[] = {
          LL_MOP3_DEF(lvgl_init,               "lvgl-init"),
          LL_MOP3_DEF(lvgl_tick,               "lvgl-tick!"),
          LL_MOP3_DEF(lvgl_smoke,              "lvgl-smoke"),
          LL_MOP3_DEF(lvgl_frame_create,       "lvgl-frame-create"),
          LL_MOP3_DEF(lvgl_frame_testpat,      "lvgl-frame-testpat"),
          LL_MOP3_DEF(lvgl_frame_fill,         "lvgl-frame-fill!"),
          LL_MOP3_DEF(lvgl_frame_rotate,       "lvgl-frame-rotate!"),
          LL_MOP3_DEF(lvgl_frame_write,        "lvgl-frame-write!"),
          LL_MOP3_DEF(lvgl_frame_jpeg,         "lvgl-frame-jpeg!"),
          LL_MOP3_DEF(lvgl_frame_pixel,        "lvgl-frame-pixel"),
          LL_MOP3_DEF(lvgl_fb_pixel,           "lvgl-fb-pixel"),
          LL_MOP3_DEF(lvgl_fb_pixel_dma,       "lvgl-fb-pixel-dma"),
          LL_MOP3_DEF(lvgl_frame_jpeg_testpat, "lvgl-frame-jpeg-testpat"),
          LL_MOP3_DEF(lvgl_status,             "lvgl-status!"),
          LL_MOP3_DEF(lvgl_telemetry,          "lvgl-telemetry!"),
          LL_MOP3_DEF(lvgl_rssi,               "lvgl-rssi!"),
          LL_MOP3_DEF(lv_screen_active,        "lv-screen-active"),
          LL_MOP3_DEF(lv_label_create,         "lv-label-create"),
          LL_MOP3_DEF(lv_line_create,          "lv-line-create"),   //!< outline widget
          LL_MOP3_DEF(lv_line_set_points,      "lv-line-set-points"),   //!< polyline points
          LL_MOP3_DEF(lv_line_style,           "lv-line-style"),   //!< width + colour; default width is 0
          LL_MOP3_DEF(lv_bar_create,           "lv-bar-create"),
          LL_MOP3_DEF(lv_label_set_text,       "lv-label-set-text"),
          LL_MOP3_DEF(lv_obj_set_pos,          "lv-obj-set-pos"),
          LL_MOP3_DEF(lv_obj_set_size,         "lv-obj-set-size"),
          LL_MOP3_DEF(lv_set_text_color,       "lv-obj-set-style-text-color"),
          LL_MOP3_DEF(lv_set_bg_color,         "lv-obj-set-style-bg-color"),
          LL_MOP3_DEF(lv_bar_set_range,        "lv-bar-set-range"),
          LL_MOP3_DEF(lv_bar_set_value,        "lv-bar-set-value"),
          LL_MOP3_DEF(lv_obj_invalidate,       "lv-obj-invalidate"),
          LL_MOP3_DEF(lvgl_frame_info,         "lvgl-frame-info"),
          LL_MOP3_DEF(lv_obj_create,           "lv-obj-create"),
          LL_MOP3_DEF(lv_obj_delete,           "lv-obj-delete"),
          LL_MOP3_DEF(lv_obj_add_flag,         "lv-obj-add-flag"),
          LL_MOP3_DEF(lv_obj_remove_flag,      "lv-obj-remove-flag"),
          LL_MOP3_DEF(lv_set_border,           "lv-obj-set-style-border"),
          LL_MOP3_DEF(lv_set_radius,           "lv-obj-set-style-radius"),
          LL_MOP3_DEF(lv_set_text_font,        "lv-obj-set-style-text-font"),
          LL_MOP3_DEF(lvgl_clicked,            "lvgl-clicked"),
          LL_MOP3_DEF(lvgl_quit_q,             "lvgl-quit?"),
        };
        const int n = (int) (sizeof(lvgl_procs) / sizeof(lvgl_procs[0]));
        lamb.log("%s defining %d Mops\n", me, n);
        lamb.mop3_install(env_target, lvgl_procs, n, env_exec);
#endif
    });
    return NIL;
  }
  ll_catch();
}
