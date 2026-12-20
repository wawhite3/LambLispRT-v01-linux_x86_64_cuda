// Copyright 2026 by Frobenius Norm LLC 2026-12-10
// Free for non-commercial use. Commercial use requires a license.
/*! @file ll_platform_Zephyr.cpp
  LambPlatform on Zephyr: the clock, the heaps, the console and the board hooks.

  Built with `-DLL_ZEPHYR=1` beside `-DLL_POSIX=1 -DLL_ARDUINO=1`.  Files need nothing here:
  Zephyr's POSIX layer (CONFIG_POSIX_FILE_SYSTEM) gives newlib's `fopen` a path into the littlefs
  mount, so the host file code runs unchanged with paths under `/lfs`.

  Every RTOS service LambLisp uses is in this file and nowhere else in `src/` ([P335] 4b).
*/
#include "ll_platform_generic.h"
#if LL_ZEPHYR

#include <new>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/reboot.h>
#if defined(CONFIG_SOC_SERIES_STM32H7X)
#include <soc.h>                      //!< CMSIS device registers (RCC, PWR, RTC)
#include <stm32_ll_bus.h>
#include <stm32_ll_rcc.h>
#include <stm32_ll_utils.h>
//! [P343] LL_DUAL: one Lisp per processor.  The M4's console is the link; the M7 relays it to a second USB port.
#if LL_DUAL
#include "ll_zephyr_link.h"
#endif
#if LL_DUAL && defined(CONFIG_CPU_CORTEX_M4)
#define LL_LINK_M4 1
#else
#define LL_LINK_M4 0
#endif
#if LL_DUAL && defined(CONFIG_CPU_CORTEX_M7)
#define LL_LINK_M7 1
#else
#define LL_LINK_M7 0
#endif
#include <zephyr/sys/sys_heap.h>
#include <zephyr/devicetree.h>
#endif
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/random/random.h>
#include <zephyr/fs/fs.h>
#include <zephyr/version.h>
#include <zephyr/cache.h>
#include <zephyr/fatal.h>
#include <zephyr/linker/section_tags.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <reent.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>

//! The littlefs mount point; the zephyr/app.overlay fstab entry names the same path.
#define LL_ZEPHYR_FS_MOUNT "/lfs"

// ---------------------------------------------------------------------------
// Clock
// ---------------------------------------------------------------------------

unsigned long micros(void)  { return (unsigned long) k_cyc_to_us_floor64(k_cycle_get_64()); }
unsigned long millis(void)  { return (unsigned long) k_uptime_get(); }

//! One application thread, so elapsed time is this program's time, as on every MCU.  [B1222]
unsigned long ll_proc_micros(void)  { return micros(); }

//! A real sleep, so the USB stack's threads run while LambLisp waits.
void delay_ms(unsigned long ms)  { k_msleep((int32_t) ms); }
void delay_us(unsigned long us)  { k_busy_wait((uint32_t) us); }
void delayMicroseconds(unsigned long us) { k_busy_wait((uint32_t) us); }

// ---------------------------------------------------------------------------
// Console: the UART API on the chosen console device (USB CDC-ACM on the Portenta M7).
// Receive is interrupt-driven into a ring; transmit goes through newlib's stdout, which Zephyr
// already routes to the same device.
// ---------------------------------------------------------------------------

#if !LL_LINK_M4
static const struct device *const ll_console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
RING_BUF_DECLARE(ll_console_rx, 4096);   //!< holds the LLIP client's longest whole line (NATIVE_LINE_MAX)  [B1311]
static volatile bool ll_console_overrun = false;

static void ll_console_isr(const struct device *dev, void *user)
{
  (void) user;
  uart_irq_update(dev);
  while (uart_irq_rx_ready(dev)) {
    uint8_t chunk[64];
    int n = uart_fifo_read(dev, chunk, sizeof(chunk));
    if (n <= 0) break;
    if ((int) ring_buf_put(&ll_console_rx, chunk, (uint32_t) n) < n) ll_console_overrun = true;
  }
}

#endif

static void ll_lastwords_note(const char *s);   //!< a line in the console ring that a reset keeps  [P335]

#if defined(CONFIG_SOC_SERIES_STM32H7X) && !LL_LINK_M4
//! The Arduino bootloader's "1200-baud touch": a host that opens the console at 1200 baud and drops
//! DTR asks for DFU.  Write the bootloader's magic to RTC backup register 0 and reset, as Arduino's
//! core does (`_ontouch1200bps_`), so `pio upload` reflashes without a double-tap of reset.
//! Polled from a kernel timer, so it works while the interpreter is busy.
static void ll_touch1200_poll(struct k_timer *t)
{
  (void) t;
  uint32_t baud = 0, dtr = 1;
  //! Console flow control follows DTR: with a host attached, output waits for it to read instead of
  //! being discarded when the USB buffer is full; with none, output is dropped and never blocks.  [B1330]
  {
    static int8_t ll_console_fc = -1;
    uint32_t d = 0;
    struct uart_config c;
    if ((uart_line_ctrl_get(ll_console, UART_LINE_CTRL_DTR, &d) == 0) && ((int8_t) (d != 0) != ll_console_fc) &&
        (uart_config_get(ll_console, &c) == 0)) {
      c.flow_ctrl = d ? UART_CFG_FLOW_CTRL_RTS_CTS : UART_CFG_FLOW_CTRL_NONE;
      if (uart_configure(ll_console, &c) == 0) ll_console_fc = (int8_t) (d != 0);
    }
  }
  if (uart_line_ctrl_get(ll_console, UART_LINE_CTRL_BAUD_RATE, &baud) != 0 || baud != 1200) return;
  if (uart_line_ctrl_get(ll_console, UART_LINE_CTRL_DTR, &dtr) != 0 || dtr != 0) return;
  RCC->APB4ENR |= RCC_APB4ENR_RTCAPBEN;          //!< the backup registers sit behind the RTC's APB clock
  PWR->CR1     |= PWR_CR1_DBP;                   //!< backup-domain write access
  while (!(PWR->CR1 & PWR_CR1_DBP)) {}
  ll_lastwords_note("\n::LambPlatform 1200-baud touch: resetting into the bootloader\n");
  RTC->BKP0R = 0xDF59;                            //!< the Arduino bootloader's "stay in DFU" magic
  __DSB();
  NVIC_SystemReset();
}
K_TIMER_DEFINE(ll_touch1200_timer, ll_touch1200_poll, NULL);
#endif

//! A fatal error leaves no console (USB dies with the CPU), so record it where a reset keeps it,
//! reset, and print it after the next boot's port wait.  Zephyr's default handler halts instead.
struct ll_fault_record { uint32_t magic, reason, pc, lr, xpsr, cfsr, hfsr, mmfar, bfar, thread, msp, psp, stack[32]; };
#if LL_LINK_M4
#define LL_SRAM4_OWN 8192   //!< [P343] the M4 Lisp's last words and fault record sit 8 KB below the M7 Lisp's
#else
#define LL_SRAM4_OWN 0
#endif
#if defined(CONFIG_SOC_SERIES_STM32H7X) && DT_NODE_EXISTS(DT_NODELABEL(sram4))
//! just below the console ring at the top of SRAM4: the Arduino bootloader reuses AXI SRAM, so a __noinit record there is gone by the next boot  [P335]
#define ll_fault (*(volatile struct ll_fault_record *) (DT_REG_ADDR(DT_NODELABEL(sram4)) + DT_REG_SIZE(DT_NODELABEL(sram4)) - LL_SRAM4_OWN - 4096 - 256))
#else
static __noinit struct ll_fault_record ll_fault;
#endif
static const uint32_t LL_FAULT_MAGIC = 0x4c4c4654;

extern "C" void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
  ll_fault.reason = reason;
  ll_fault.pc     = esf ? esf->basic.pc   : 0;
  ll_fault.lr     = esf ? esf->basic.lr   : 0;
  ll_fault.xpsr   = esf ? esf->basic.xpsr : 0;
  ll_fault.cfsr   = SCB->CFSR;      //!< usually 0: Zephyr's fault decode clears it first; `reason` is the decoded fault
  ll_fault.hfsr   = SCB->HFSR;
  ll_fault.mmfar  = SCB->MMFAR;
  ll_fault.bfar   = SCB->BFAR;
  ll_fault.thread = (uint32_t) k_current_get();
  ll_fault.msp    = __get_MSP();
  ll_fault.psp    = __get_PSP();
  for (int i = 0; i < 32; i++) ll_fault.stack[i] = esf ? ((const uint32_t *) esf)[8 + i] : 0;   //!< the words above the exception frame: return addresses to decode
  ll_fault.magic  = LL_FAULT_MAGIC;
  sys_cache_data_flush_range((void *) (uintptr_t) &ll_fault, sizeof(ll_fault));
  ll_lastwords_note("\n::LambPlatform FATAL ERROR: resetting\n");
  sys_cache_data_flush_all();
  __DSB();
  NVIC_SystemReset();
}

#if defined(CONFIG_SOC_SERIES_STM32H7X) && DT_NODE_EXISTS(DT_NODELABEL(sram4))
//! Console "last words": every byte the console writes also goes to a ring at the top of SRAM4,
//! which a reset keeps, and the next boot prints the tail.  The CDC-ACM console drops what no host
//! reads, so without this a reset leaves no record of what ran last.  Each byte's cache line is
//! cleaned as it is written, because a hard reset discards dirty lines.  [P335]
struct ll_lastwords { uint32_t magic, head; char buf[4096 - 8]; };
#define LL_LASTWORDS ((volatile struct ll_lastwords *) (DT_REG_ADDR(DT_NODELABEL(sram4)) + DT_REG_SIZE(DT_NODELABEL(sram4)) - LL_SRAM4_OWN - 4096))
static const uint32_t LL_LASTWORDS_MAGIC = 0x4c4c4c57;

extern "C" void __stdout_hook_install(int (*hook)(int c));
#if LL_LINK_M4
static volatile uint32_t ll_link_drops = 0;   //!< console bytes the link had no room for
#endif
static int ll_console_out(int c)
{
  volatile struct ll_lastwords *lw = LL_LASTWORDS;
  uint32_t h = lw->head % sizeof(lw->buf);
  lw->buf[h] = (char) c;
  lw->head = h + 1;
  sys_cache_data_flush_range((void *) &lw->buf[h], 1);
  sys_cache_data_flush_range((void *) &lw->head, sizeof(lw->head));
#if LL_LINK_M4
  uint8_t b[2] = { '\r', (uint8_t) c };                         //!< full ring: dropped and counted, never waited for
  const uint32_t n = ('\n' == c) ? 2 : 1;
  if (ll_link_put(LL_LINK_TO_M7, LL_LINK_RING_BYTES, b + 2 - n, n) < n) ll_link_drops++;
#else
  if ('\n' == c) uart_poll_out(ll_console, '\r');
  uart_poll_out(ll_console, (unsigned char) c);
#endif
  return c;
}

static void ll_lastwords_note(const char *s)
{
  volatile struct ll_lastwords *lw = LL_LASTWORDS;
  if (lw->magic != LL_LASTWORDS_MAGIC) return;
  for (; *s; s++) { uint32_t h = lw->head % sizeof(lw->buf); lw->buf[h] = *s; lw->head = h + 1; }
  sys_cache_data_flush_range((void *) lw, sizeof(*lw));
}

static void ll_lastwords_report_and_start()
{
  volatile struct ll_lastwords *lw = LL_LASTWORDS;
  if ((lw->magic == LL_LASTWORDS_MAGIC) && (lw->head <= sizeof(lw->buf))) {
    printf("\n::LambPlatform the previous boot's last console output:\n");
    uint32_t n = sizeof(lw->buf), start = lw->head;
    for (uint32_t i = 0; i < n; i++) { char c = lw->buf[(start + i) % n]; if (c) putchar(c); }
    printf("\n::LambPlatform end of the previous boot's output\n");
  }
  for (uint32_t i = 0; i < sizeof(lw->buf); i++) lw->buf[i] = 0;
  lw->head  = 0;
  lw->magic = LL_LASTWORDS_MAGIC;
  sys_cache_data_flush_range((void *) lw, sizeof(*lw));
  __stdout_hook_install(ll_console_out);
}
#else
static void ll_lastwords_note(const char *s) { (void) s; }
#endif

static void ll_fault_report()
{
  if (ll_fault.magic != LL_FAULT_MAGIC) return;
  ll_fault.magic = 0;
  printf("\n::LambPlatform previous boot ended in a FATAL ERROR: reason %lu thread 0x%08lx (main 0x%08lx)\n"
         "  pc 0x%08lx lr 0x%08lx xpsr 0x%08lx msp 0x%08lx psp 0x%08lx\n"
         "  cfsr 0x%08lx (cleared by Zephyr's decode; the reason is the fault) hfsr 0x%08lx mmfar 0x%08lx bfar 0x%08lx\n",
         (unsigned long) ll_fault.reason, (unsigned long) ll_fault.thread, (unsigned long) k_current_get(),
         (unsigned long) ll_fault.pc, (unsigned long) ll_fault.lr, (unsigned long) ll_fault.xpsr,
         (unsigned long) ll_fault.msp, (unsigned long) ll_fault.psp,
         (unsigned long) ll_fault.cfsr, (unsigned long) ll_fault.hfsr,
         (unsigned long) ll_fault.mmfar, (unsigned long) ll_fault.bfar);
  printf("  stack");
  for (int i = 0; i < 32; i++) printf(" %08lx", (unsigned long) ll_fault.stack[i]);
  printf("\n");
}

void LambStdioClass::begin(unsigned long baudrate)
{
  (void) baudrate;                     //!< CDC-ACM ignores the line rate
  setvbuf(stdout, NULL, _IONBF, 0);    //!< every byte to the device now; a prompt has no newline
#if !LL_LINK_M4
  if (device_is_ready(ll_console)) {
    uart_irq_callback_user_data_set(ll_console, ll_console_isr, nullptr);
    uart_irq_rx_enable(ll_console);
#if defined(CONFIG_SOC_SERIES_STM32H7X)
    k_timer_start(&ll_touch1200_timer, K_MSEC(100), K_MSEC(100));
#endif
    //! CDC-ACM drops output no host reads, so hold the boot transcript up to 5 s for the port to open  [P335]
    uint32_t dtr = 0;
    for (int i = 0; (i < 50) && (uart_line_ctrl_get(ll_console, UART_LINE_CTRL_DTR, &dtr) == 0) && !dtr; i++) k_msleep(100);
    if (dtr) k_msleep(250);              //!< a host terminal echoes until its opener sets raw mode, and the echo would arrive here as input
  }
#endif
  ll_fault_report();
#if defined(CONFIG_SOC_SERIES_STM32H7X) && DT_NODE_EXISTS(DT_NODELABEL(sram4))
  ll_lastwords_report_and_start();
#endif
}
#if LL_LINK_M4
void LambStdioClass::end()                       {}
#else
void LambStdioClass::end()                       { if (device_is_ready(ll_console)) uart_irq_rx_disable(ll_console); }
#endif
int  LambStdioClass::setTxBufferSize(int n)      { (void) n; return 1; }
int  LambStdioClass::setRxBufferSize(int n)      { (void) n; return 1; }
bool LambStdioClass::set_input_callback(void (*cb)()) { (void) cb; return false; }
int  LambStdioClass::availableForWrite()         { return 1; }
int  LambStdioClass::write(uint8_t c)            { putchar(c); return 1; }
void LambStdioClass::flush(void)                 { fflush(stdout); }

#if LL_LINK_M4
int LambStdioClass::available(void) { return (int) ll_link_avail(LL_LINK_TO_M4); }
int LambStdioClass::read(void)
{
  uint8_t c;
  return ll_link_get(LL_LINK_TO_M4, LL_LINK_RING_BYTES, &c, 1) == 1 ? (int) c : EOF;
}
#else
int LambStdioClass::available(void)
{
  if (ll_console_overrun) {
    ll_console_overrun = false;
    printf("\n[%lu] ::LambStdio RX ring full -- INPUT WAS LOST, the line you sent is incomplete\n", millis());
  }
  return (int) ring_buf_size_get(&ll_console_rx);
}

int LambStdioClass::read(void)
{
  uint8_t c;
  return ring_buf_get(&ll_console_rx, &c, 1) == 1 ? (int) c : EOF;
}
#endif

// ---------------------------------------------------------------------------
// Memory
// ---------------------------------------------------------------------------

#include <malloc.h>
extern "C" void *_sbrk(intptr_t incr);             //!< Zephyr's newlib hook (libc-hooks.c)

//! newlib's malloc asks for its heap granule as `sysconf(8)`, newlib's _SC_PAGESIZE; Zephyr numbers
//! its options differently, so its own callers use the macro form (prj.conf) and this answers newlib.
#undef sysconf
extern "C" long sysconf(int opt)
{
  if (opt == 8) return 1024;                       //!< a power of two
  errno = EINVAL;
  return -1;
}

//! Bytes newlib's heap can still hand out: what it holds free plus what sbrk has not yet claimed.
static LL_int32 ll_zephyr_heap_free()
{
  struct mallinfo mi = mallinfo();
  long arena_left = 0;
#if defined(CONFIG_SRAM_BASE_ADDRESS) && defined(CONFIG_SRAM_SIZE)
  char *top = (char *) CONFIG_SRAM_BASE_ADDRESS + (CONFIG_SRAM_SIZE * 1024L);
  char *brk = (char *) _sbrk(0);
  if (brk != (char *) -1 && brk < top) arena_left = top - brk;
#endif
  return (LL_int32) (mi.fordblks + arena_left);
}

LL_int32 LambPlatform::free_heap()               { return ll_zephyr_heap_free(); }
LL_int32 LambPlatform::free_internal()           { return free_heap(); }
LL_int32 LambPlatform::free_dma()                { return free_heap(); }
LL_int32  LambPlatform::cell_pool_largest()	{ return cell_pool_free(); }   //!<[B1387] no fragmentation story on a host; defers to cell_pool_free() so the sysheap cap is still honoured and a probe stays portable
LL_int32 LambPlatform::largest_free_internal()   { return free_heap(); }
LL_int32 LambPlatform::largest_free_dma()        { return free_heap(); }

LL_int32 LambPlatform::free_stack()
{
  size_t unused = 0;
  if (k_thread_stack_space_get(k_current_get(), &unused) != 0) return -1;
  return (LL_int32) unused;
}

LL_int32 LambPlatform::cpu_mhz()                 { return (LL_int32) (sys_clock_hw_cycles_per_sec() / 1000000); }

#if defined(CONFIG_SOC_SERIES_STM32H7X) && DT_NODE_EXISTS(DT_NODELABEL(sram1)) && DT_NODE_EXISTS(DT_NODELABEL(sram2)) && \
    (DT_NODE_EXISTS(DT_NODELABEL(dtcm)) || defined(CONFIG_CPU_CORTEX_M4))
#define LL_ZEPHYR_CELL_REGIONS 1
//! Cell blocks come first from the on-chip SRAM the linker leaves empty: D2 SRAM1+SRAM2 (contiguous)
//! and DTCM.  Zephyr's heap is AXI SRAM only.  SRAM3 holds USB buffers; SRAM4 is kept for [P343].  [P335]
//! On `portenta-h7-iram-psram` a third heap covers the 8 MB SDRAM (zephyr/sdram.overlay maps it at
//! 0x60000000) and serves the payload heap as well; on-chip regions are still tried first for cells.
//! [P339] The M4 has no DTCM; its board overlay gives the top of AXI SRAM (ll_axi_cells) the same role.
#if DT_NODE_EXISTS(DT_NODELABEL(dtcm))
#define LL_REGION2 DT_NODELABEL(dtcm)
#elif DT_NODE_EXISTS(DT_NODELABEL(ll_axi_cells))
#define LL_REGION2 DT_NODELABEL(ll_axi_cells)
#endif
//! [P343] In the dual build D2 SRAM is the M4 Lisp's RAM, so neither processor makes cells there.
#if LL_DUAL
#define LL_HEAP_D2    (-3)
#define LL_N_D2       0
#else
#define LL_HEAP_D2    0
#define LL_N_D2       1
#endif
#ifdef LL_REGION2
#define LL_HEAP_DTCM  LL_N_D2
#define LL_HEAP_SDRAM (LL_N_D2 + 1)
#else
#define LL_HEAP_DTCM  (-2)
#define LL_HEAP_SDRAM LL_N_D2
#endif
#if LL_ZEPHYR_SDRAM
#define LL_CELL_HEAPS (LL_HEAP_SDRAM + 1)
#define LL_SDRAM_BASE ((uintptr_t) DT_REG_ADDR(DT_NODELABEL(sdram1)))
#define LL_SDRAM_SIZE ((size_t) DT_REG_SIZE(DT_NODELABEL(sdram1)))
#else
#define LL_CELL_HEAPS LL_HEAP_SDRAM
#endif
static struct sys_heap ll_cell_heap[LL_CELL_HEAPS];
static bool ll_cell_heap_ready = false;
static void ll_cell_heap_init()
{
#if !LL_DUAL
  LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_D2SRAM1 | LL_AHB2_GRP1_PERIPH_D2SRAM2);
  sys_heap_init(&ll_cell_heap[LL_HEAP_D2], (void *) DT_REG_ADDR(DT_NODELABEL(sram1)),
                DT_REG_SIZE(DT_NODELABEL(sram1)) + DT_REG_SIZE(DT_NODELABEL(sram2)));
#endif
#ifdef LL_REGION2
  sys_heap_init(&ll_cell_heap[LL_HEAP_DTCM], (void *) DT_REG_ADDR(LL_REGION2), DT_REG_SIZE(LL_REGION2));
#endif
#if LL_ZEPHYR_SDRAM
  sys_heap_init(&ll_cell_heap[LL_HEAP_SDRAM], (void *) LL_SDRAM_BASE, LL_SDRAM_SIZE);
#endif
  ll_cell_heap_ready = true;
}
static int ll_cell_heap_of(void *p)
{
  uintptr_t a = (uintptr_t) p;
#if !LL_DUAL
  if (a >= DT_REG_ADDR(DT_NODELABEL(sram1)) &&
      a <  DT_REG_ADDR(DT_NODELABEL(sram1)) + DT_REG_SIZE(DT_NODELABEL(sram1)) + DT_REG_SIZE(DT_NODELABEL(sram2))) return LL_HEAP_D2;
#endif
#ifdef LL_REGION2
  if (a >= DT_REG_ADDR(LL_REGION2) && a < DT_REG_ADDR(LL_REGION2) + DT_REG_SIZE(LL_REGION2)) return LL_HEAP_DTCM;
#endif
#if LL_ZEPHYR_SDRAM
  if (a >= LL_SDRAM_BASE && a < LL_SDRAM_BASE + LL_SDRAM_SIZE) return LL_HEAP_SDRAM;
#endif
  return -1;
}
#if LL_ZEPHYR_SDRAM
//! The payload heap's bytes, from the SDRAM heap; called by ll_sysheap_alloc_bytes()/ll_sysheap_free().
void *ll_zephyr_sdram_alloc(size_t nbytes)
{
  if (!ll_cell_heap_ready) ll_cell_heap_init();
  return sys_heap_aligned_alloc(&ll_cell_heap[LL_HEAP_SDRAM], 8, nbytes);
}
void ll_zephyr_sdram_free(void *p) { sys_heap_free(&ll_cell_heap[LL_HEAP_SDRAM], p); }
#endif
//! Which RAM region holds `p`, from the device tree: "d2-sram", "dtcm", "sdram", "axi-sram" or
//! "internal".  `ncg-where` reports it for ordinary native code.
const char *ll_zephyr_region_name(const void *p)
{
  const char *res = "internal";
  const int h = ll_cell_heap_of((void *) p);
  if (h == LL_HEAP_D2) res = "d2-sram";
  else if (h == LL_HEAP_DTCM) res = DT_NODE_EXISTS(DT_NODELABEL(dtcm)) ? "dtcm" : "axi-sram";
  else if (h == LL_HEAP_SDRAM) res = "sdram";
#if DT_NODE_EXISTS(DT_NODELABEL(sram0))
  else if ((uintptr_t) p >= DT_REG_ADDR(DT_NODELABEL(sram0)) &&
           (uintptr_t) p <  DT_REG_ADDR(DT_NODELABEL(sram0)) + DT_REG_SIZE(DT_NODELABEL(sram0))) res = "axi-sram";
#endif
  return res;
}
#else
const char *ll_zephyr_region_name(const void *p) { (void) p; return "internal"; }
#endif

//! The SDRAM heap's free bytes on `-iram-psram` (the ESP32 meaning: PSRAM); the system heap elsewhere.
LL_int32 LambPlatform::cell_pool_free()
{
#if LL_ZEPHYR_CELL_REGIONS && LL_ZEPHYR_SDRAM
  struct sys_memory_stats st;
  if (!ll_cell_heap_ready) ll_cell_heap_init();
  if (sys_heap_runtime_stats_get(&ll_cell_heap[LL_HEAP_SDRAM], &st) == 0) return (LL_int32) st.free_bytes;
#endif
  return free_heap();
}

/*! The payload heap's size, and the largest request sure to succeed: the free block at the top of
  newlib's heap plus what sbrk has not claimed.  The SDRAM heap reports no largest block, so 0. */
void ll_zephyr_heap_extent(size_t &size, size_t &largest_free)
{
#if LL_ZEPHYR_CELL_REGIONS && LL_ZEPHYR_SDRAM
  size = LL_SDRAM_SIZE;
  largest_free = 0;
#else
  struct mallinfo mi = mallinfo();
  const size_t unclaimed = (size_t) (ll_zephyr_heap_free() - (LL_int32) mi.fordblks);
  size = (size_t) mi.arena + unclaimed;
  largest_free = (size_t) mi.keepcost + unclaimed;
#endif
}

//! [B593] Raw storage, no constructors; nullptr on exhaustion, never a throw.
void *LambPlatform::cell_block_alloc(unsigned long nbytes)
{
  void *p = nullptr;
#if LL_ZEPHYR_CELL_REGIONS
  if (!ll_cell_heap_ready) ll_cell_heap_init();
  for (int i = 0; (i < LL_CELL_HEAPS) && !p; i++) p = sys_heap_aligned_alloc(&ll_cell_heap[i], 16, (size_t) nbytes);
  //! Never from the system heap here: it holds the payloads, and a cell block taken from it
  //! starves the boot.  A block the regions cannot hold fails, and the caller asks for less.  [B1334]
#else
  p = ::operator new((size_t) nbytes, std::nothrow);
#endif
  return p;
}
void LambPlatform::cell_block_free(void *blk)
{
  if (!blk) return;
#if LL_ZEPHYR_CELL_REGIONS
  int h = ll_cell_heap_of(blk);
  if (h >= 0) { sys_heap_free(&ll_cell_heap[h], blk); return; }
#endif
  ::operator delete(blk);
}

//! On-chip SRAM is "INTERNAL"; the SDRAM heap of `-iram-psram` reports "PSRAM   ".
const char *LambPlatform::mem_placement(void *p)
{
#if LL_ZEPHYR_CELL_REGIONS && LL_ZEPHYR_SDRAM
  if (ll_cell_heap_of(p) == LL_HEAP_SDRAM) return "PSRAM   ";
#else
  (void) p;
#endif
  return "INTERNAL";
}

Bool_t LambPlatform::heap_integrity_check(bool complain) { (void) complain; return 1; }   //!< no heap walker here; 1 as the other hosts, so setup does not report "Heap is invalid"

// ---------------------------------------------------------------------------
// Filesystem, random, reboot, identity
// ---------------------------------------------------------------------------

LL_int64 LambPlatform::fs_total()
{
  struct fs_statvfs st;
  if (fs_statvfs(LL_ZEPHYR_FS_MOUNT, &st) != 0) return 0;
  return (LL_int64) st.f_frsize * (LL_int64) st.f_blocks;
}

LL_int64 LambPlatform::fs_used()
{
  struct fs_statvfs st;
  if (fs_statvfs(LL_ZEPHYR_FS_MOUNT, &st) != 0) return 0;
  return (LL_int64) st.f_frsize * (LL_int64) (st.f_blocks - st.f_bfree);
}

void LambPlatform::rand(byte *buf, LL_int32 len)  { if (len > 0) sys_csrand_get(buf, (size_t) len); }

//! newlib's own functions (strtoll, strtod, ...) set errno in the reentrancy structure; Zephyr's
//! default __errno() returns z_errno(), a different int.  One errno, newlib's, so `errno == ERANGE`
//! after strtoll sees what strtoll wrote.  [B1301]
extern "C" int *__errno(void) { return &_REENT_ERRNO(_REENT); }

void LambPlatform::reboot()                        { ll_lastwords_note("\n::LambPlatform::reboot()\n"); sys_reboot(SYS_REBOOT_COLD); }

// ---------------------------------------------------------------------------
// Files: every path lands under the littlefs mount, because Zephyr has no working directory
// ---------------------------------------------------------------------------

//! "x", "./x", "/x" -> "/lfs/x";  "/" -> "/lfs";  a path already under /lfs is returned as is.
extern "C" const char *ll_zephyr_path(const char *p, char *buf, size_t n)
{
  if (strncmp(p, LL_ZEPHYR_FS_MOUNT, 4) == 0 && (p[4] == '/' || p[4] == '\0')) return p;
  if (p[0] == '.' && p[1] == '/') p += 2;
  if (strcmp(p, "/") == 0) p = "";
  snprintf(buf, n, "%s%s%s", LL_ZEPHYR_FS_MOUNT, (p[0] == '/' || p[0] == '\0') ? "" : "/", p);
  return buf;
}

#if LL_DUAL
//! [P343] The message rings as the port layer sees them (LL_Port::open_link): each side's own pair.
#if LL_LINK_M4
#define LL_LINK_MSG_OUT LL_LINK_MSG_TO_M7
#define LL_LINK_MSG_IN  LL_LINK_MSG_TO_M4
#else
#define LL_LINK_MSG_OUT LL_LINK_MSG_TO_M4
#define LL_LINK_MSG_IN  LL_LINK_MSG_TO_M7
#endif
LL_int32 ll_link_msg_put(const byte *p, LL_int32 n) { return (LL_int32) ll_link_put_whole(LL_LINK_MSG_OUT, LL_LINK_MSG_BYTES, p, (uint32_t) n); }
LL_int32 ll_link_msg_get(byte *p, LL_int32 n)       { return (LL_int32) ll_link_get(LL_LINK_MSG_IN, LL_LINK_MSG_BYTES, p, (uint32_t) n); }
LL_int32 ll_link_msg_avail()                        { return (LL_int32) ll_link_avail(LL_LINK_MSG_IN); }
//! Messages dropped because a ring was full: those this processor sent, or those sent to it.
LL_int32 ll_link_msg_drops(bool sent)
{
  struct ll_link_ring *r = sent ? LL_LINK_MSG_OUT : LL_LINK_MSG_IN;
  if (!sent) LL_LINK_INVD(&r->head, 32);
  return (LL_int32) r->drops;
}
#endif

static int ll_zephyr_errno(int rc) { errno = -rc; return -1; }

#if LL_LINK_M4
/*! [P343] One block of the M7's file `path` from `offset`, left in LL_LINK_FILE->data.  Returns the
    file's size, or -errno: -ETIMEDOUT when the M7 does not answer, -EIO when the block is short or damaged. */
static int ll_link_file_block(const char *path, uint32_t offset, bool data)
{
  struct ll_link_file *f = LL_LINK_FILE;
  int res = -ETIMEDOUT;
  if (strlen(path) >= sizeof(f->path)) return -ENAMETOOLONG;
  strcpy(f->path, path);
  f->offset = data ? offset : UINT32_MAX;      //!< UINT32_MAX asks for the size only
  const uint32_t want = f->req + 1;            //!< never reused, so a reply that comes after the timeout answers nothing
  __DMB();
  f->req = want;
  for (int ms = 0; (ms < 5000) && (f->rep != want); ms++) k_msleep(1);
  __DMB();
  if (f->rep == want) {
    res = f->size;
    if ((res >= 0) && data) {
      const uint32_t expect = MIN((uint32_t) res - offset, LL_LINK_FILE_BLOCK);
      if (((uint32_t) f->n != expect) || (ll_link_sum(f->data, expect) != f->sum)) res = -EIO;
    }
  }
  return res;
}

/*! [P343] fopen for the M4: the whole file is copied from the M7 before this returns, so a file that
    does not arrive whole fails here, by name, and never loads in part.  Read-only. */
FILE *ll_link_fopen(const char *path, const char *mode)
{
  FILE *res = NULL;
  if (mode[0] != 'r' || strchr(mode, '+')) { errno = EROFS; return NULL; }
  int size = ll_link_file_block(path, 0, true);
  if (size < 0) { errno = -size; return NULL; }
  res = fmemopen(NULL, (size_t) size + 1, "w+");
  if (res == NULL) { errno = ENOMEM; return NULL; }
  for (uint32_t at = 0; at < (uint32_t) size; ) {
    const int now = (at == 0) ? size : ll_link_file_block(path, at, true);
    const uint32_t n = MIN((uint32_t) size - at, LL_LINK_FILE_BLOCK);
    if ((now != size) || (fwrite(LL_LINK_FILE->data, 1, n, res) != n)) {
      fclose(res);
      errno = (now < 0) ? -now : EIO;
      return NULL;
    }
    at += n;
  }
  rewind(res);
  return res;
}

bool ll_link_exists(const char *path) { return ll_link_file_block(path, 0, false) >= 0; }
#endif

//! The newlib syscalls neither Zephyr's libc hooks nor its POSIX layer supply (remove() -> _unlink).
extern "C" int _stat(const char *path, struct stat *st)
{
  char b[256];
  struct fs_dirent de;
  int rc = fs_stat(ll_zephyr_path(path, b, sizeof(b)), &de);
  if (rc != 0) return ll_zephyr_errno(rc);
  memset(st, 0, sizeof(*st));
  st->st_size = (off_t) de.size;
  st->st_mode = (de.type == FS_DIR_ENTRY_DIR) ? (S_IFDIR | 0755) : (S_IFREG | 0644);
  return 0;
}
extern "C" int _unlink(const char *path)
{
  char b[256];
  int rc = fs_unlink(ll_zephyr_path(path, b, sizeof(b)));
  return rc ? ll_zephyr_errno(rc) : 0;
}
extern "C" void _fini(void) {}

//! [P335] Native code is written through the D-cache and fetched through the I-cache.
void ll_cortexm_sync_code(void *p, size_t n)
{
  sys_cache_data_flush_range(p, n);
  sys_cache_instr_invd_range(p, n);
  __asm__ volatile ("dsb\n\tisb" ::: "memory");
}

void LambPlatform::identification()
{
  ME("LambPlatform::identification()");
  global_printf("%s This is Zephyr %s on %s, %s MHz\n", me, KERNEL_VERSION_STRING, CONFIG_BOARD,
                AC().dec(cpu_mhz()));
#if defined(CONFIG_SOC_SERIES_STM32H7X) && defined(CONFIG_STM32H7_DUAL_CORE) && defined(CONFIG_CPU_CORTEX_M7)
  //! [B1342] Whether the other core was started: by the BCM4 option bit at reset, or by this image.
  LL_APB4_GRP1_EnableClock(LL_APB4_GRP1_PERIPH_SYSCFG);
  const bool m4_forced = (RCC->GCR & RCC_GCR_BOOT_C2) != 0, m4_optbyte = (SYSCFG->UR1 & SYSCFG_UR1_BCM4) != 0;
  global_printf("%s M4 core %s\n", me, m4_forced ? "released by this image" : m4_optbyte ? "started at reset (BCM4)" : "held in reset");
#endif
}

#if defined(CONFIG_SOC_SERIES_STM32H7X) && defined(CONFIG_CPU_CORTEX_M4) && DT_NODE_EXISTS(DT_NODELABEL(sram4))
//! [P339] Boot progress for the M7 companion, which reports the last stage reached if this image never
//! gets to begin() (zephyr_m7_companion/src/main.cpp reads the same word): LEVEL*1000 + the init
//! priority of the last mark passed, LEVEL 1..4 = PRE_KERNEL_1, PRE_KERNEL_2, POST_KERNEL, APPLICATION.
#define LL_M4_STAGE (*(volatile uint32_t *) (DT_REG_ADDR(DT_NODELABEL(sram4)) + DT_REG_SIZE(DT_NODELABEL(sram4)) - 4096 - 256 - 12))
//! The chip UID, which the M4 cannot read (system memory is the M7's), copied here by the companion in
//! the byte order Zephyr's M7 driver gives -- so the M4's USB serial is the M7's, and the board is found
//! by the same name.  Zephyr compiles its own hwinfo_get_device_id out on this core.
#define LL_M4_UID ((const volatile uint8_t *) (DT_REG_ADDR(DT_NODELABEL(sram4)) + DT_REG_SIZE(DT_NODELABEL(sram4)) - 4096 - 256 - 32))
extern "C" ssize_t z_impl_hwinfo_get_device_id(uint8_t *buffer, size_t length)
{
  uint8_t any = 0;
  if (length > 12) length = 12;
  for (size_t i = 0; i < length; i++) any |= (buffer[i] = LL_M4_UID[i]);
  return any ? (ssize_t) length : -EIO;
}
#define LL_M4_MARK(LEVEL, L, PRIO) \
  static int ll_m4_mark_##L##_##PRIO(void) { LL_M4_STAGE = L * 1000 + PRIO; return 0; } SYS_INIT(ll_m4_mark_##L##_##PRIO, LEVEL, PRIO)
LL_M4_MARK(PRE_KERNEL_1, 1, 0);
LL_M4_MARK(PRE_KERNEL_2, 2, 0);
LL_M4_MARK(POST_KERNEL, 3, 0);
LL_M4_MARK(POST_KERNEL, 3, 45);
LL_M4_MARK(POST_KERNEL, 3, 49);
LL_M4_MARK(POST_KERNEL, 3, 51);
LL_M4_MARK(POST_KERNEL, 3, 55);
LL_M4_MARK(POST_KERNEL, 3, 61);
LL_M4_MARK(POST_KERNEL, 3, 80);
LL_M4_MARK(POST_KERNEL, 3, 98);
LL_M4_MARK(APPLICATION, 4, 0);
LL_M4_MARK(APPLICATION, 4, 91);
#endif

#if LL_LINK_M7
//! [P343] The M7 relays the M4 Lisp's console between the link and a second USB port (ll_link_cdc), and
//! starts the M4.  The relay never holds the M4 up: a byte the link has no room for waits here, on the M7.
#if DT_NODE_EXISTS(DT_NODELABEL(ll_link_cdc))
static const struct device *const ll_link_cdc = DEVICE_DT_GET(DT_NODELABEL(ll_link_cdc));
static void ll_link_pump(void *a, void *b, void *c)
{
  (void) a; (void) b; (void) c;
  uint8_t in[64], out[64];
  uint32_t n = 0, off = 0;
  for (;;) {
    bool moved = false;
    if (off == n) {
      unsigned char ch;
      n = off = 0;
      while ((n < sizeof(in)) && (uart_poll_in(ll_link_cdc, &ch) == 0)) in[n++] = ch;
    }
    if (off < n) { const uint32_t k = ll_link_put(LL_LINK_TO_M4, LL_LINK_RING_BYTES, in + off, n - off); off += k; moved = (k != 0); }
    const uint32_t m = ll_link_get(LL_LINK_TO_M7, LL_LINK_RING_BYTES, out, sizeof(out));
    for (uint32_t i = 0; i < m; i++) uart_poll_out(ll_link_cdc, out[i]);
    k_msleep(1);   //!< it is cooperative, so it must sleep or the Lisp never runs
  }
}
K_THREAD_DEFINE(ll_link_tid, 1024, ll_link_pump, NULL, NULL, NULL, K_PRIO_COOP(8), 0, SYS_FOREVER_MS);   //!< cooperative: the Lisp main thread never yields
#endif

/*! [P343] Answers the M4's file requests from the littlefs (struct ll_link_file).  The file stays open
    between blocks; the next open, or the end of the file, closes it. */
static void ll_link_files(void *a, void *b, void *c)
{
  (void) a; (void) b; (void) c;
  struct ll_link_file *f = LL_LINK_FILE;
  struct fs_file_t file;
  bool is_open = false;
  int32_t size = 0;
  for (;;) {
    LL_LINK_INVD(f, 128);
    const uint32_t req = f->req;
    if (req == f->rep) { k_msleep(1); continue; }
    __DMB();
    LL_LINK_INVD(f, 128);
    const uint32_t offset = f->offset;
    char path[sizeof(f->path)];                  //!< a copy: the request's cache lines are the M4's to write
    memcpy(path, f->path, sizeof(path));
    path[sizeof(path) - 1] = '\0';
    int rc = 0;
    f->n = 0;
    if ((offset == 0) || (offset == UINT32_MAX)) {
      struct fs_dirent de;
      //! /lfs/m4/X, when there is one, is what the M4 gets for X: settings that differ per processor.
      char own[sizeof(path) + 4];
      snprintf(own, sizeof(own), "%s/m4%s", LL_ZEPHYR_FS_MOUNT, path + strlen(LL_ZEPHYR_FS_MOUNT));
      if (fs_stat(own, &de) == 0) strncpy(path, own, sizeof(path) - 1);
      rc = fs_stat(path, &de);
      if ((rc == 0) && (de.type == FS_DIR_ENTRY_DIR)) rc = (offset == 0) ? -EISDIR : 0;
      size = (rc == 0) ? (int32_t) de.size : 0;
      if ((rc == 0) && (offset == 0)) {
        if (is_open) fs_close(&file);
        fs_file_t_init(&file);
        rc = fs_open(&file, path, FS_O_READ);
        is_open = (rc == 0);
      }
    }
    if ((rc == 0) && (offset != UINT32_MAX)) {
      rc = is_open ? fs_seek(&file, offset, FS_SEEK_SET) : -EBADF;
      if (rc == 0) rc = (int) fs_read(&file, f->data, LL_LINK_FILE_BLOCK);
      if (rc >= 0) { f->n = rc; rc = 0; }
      f->sum = ll_link_sum(f->data, f->n);
      if (is_open && ((rc != 0) || ((int32_t) offset + f->n >= size))) { fs_close(&file); is_open = false; }
      LL_LINK_CLEAN(f->data, sizeof(f->data));
    }
    f->size = (rc < 0) ? rc : size;
    LL_LINK_CLEAN(&f->rep, 32);
    __DMB();
    f->rep = req;
    LL_LINK_CLEAN(&f->rep, 32);
  }
}
K_THREAD_DEFINE(ll_link_files_tid, 8192, ll_link_files, NULL, NULL, NULL, K_PRIO_COOP(9), 0, SYS_FOREVER_MS);   //!< cooperative, as the relay

static void ll_dual_start_m4(void *a, void *b, void *c)
{
  (void) a; (void) b; (void) c;
  k_msleep(3000);   //!< after the M7's own console is up, so a failure to start the M4 is reported there
  global_printf("LambPlatform::ll_dual_start_m4() starting the M4 Lisp; its console is the second USB port\n");
  const uintptr_t top = DT_REG_ADDR(DT_NODELABEL(sram4)) + DT_REG_SIZE(DT_NODELABEL(sram4));
  volatile uint32_t *uid = (volatile uint32_t *) (top - 4096 - 256 - 32);   //!< as zephyr_m7_companion/src/main.cpp
  *(volatile uint32_t *) (top - 4096 - 256 - 16) = 0;                       //!< the M4's handshake and stage words
  *(volatile uint32_t *) (top - 4096 - 256 - 12) = 0;
  uid[0] = __builtin_bswap32(LL_GetUID_Word2());
  uid[1] = __builtin_bswap32(LL_GetUID_Word1());
  uid[2] = __builtin_bswap32(LL_GetUID_Word0());
  sys_cache_data_flush_range((void *) (top - 4096 - 256 - 32), 32);
  ll_link_reset();
  LL_AHB2_GRP1_EnableClock(LL_AHB2_GRP1_PERIPH_D2SRAM1 | LL_AHB2_GRP1_PERIPH_D2SRAM2 | LL_AHB2_GRP1_PERIPH_D2SRAM3);   //!< the M4's RAM
  GPV->AXI_INI1_FN_MOD_AHB |= 1u;   //!< ES0445 2.3.14: the M4's byte reads of SDRAM are wrong without it; only the M7 can set it
#if DT_NODE_EXISTS(DT_NODELABEL(ll_link_cdc))
  k_thread_start(ll_link_tid);
#endif
  k_thread_start(ll_link_files_tid);
  if (ll_m4_boot_addr_set() != 0) global_printf("LambPlatform::ll_dual_start_m4() could not set the M4's boot address\n");
  LL_RCC_ForceCM4Boot();
  //! Report whether the M4 reached LambLisp, as zephyr_m7_companion does; repeated while it has not.
  volatile uint32_t *hs = (volatile uint32_t *) (top - 4096 - 256 - 16), *st = hs + 1;
  for (int s = 1; ; s++) {
    k_msleep(1000);
    sys_cache_data_invd_range((void *) hs, 8);
    if (*hs == 0x4D345550u) { global_printf("LambPlatform::ll_dual_start_m4() the M4 reached LambLisp in %s s\n", AC().dec(s)); break; }
    if ((s % 10) == 0)
      global_printf("LambPlatform::ll_dual_start_m4() the M4 has not reached LambLisp in %s s; last init mark %s; handshake 0x%s\n",
                    AC().dec(s), AC().dec((LL_int32) *st), AC().hex((Word_t) *hs));
  }
}
//! Its own thread: global_printf needs ~4 KB of stack (measured), more than the system work queue has.
K_THREAD_DEFINE(ll_dual_start_tid, 8192, ll_dual_start_m4, NULL, NULL, NULL, K_PRIO_COOP(8), 0, SYS_FOREVER_MS);   //!< cooperative: the Lisp main thread never yields
#endif

//! Bare file names resolve under the littlefs mount (posix_find_data_dir); the library there is the
//! firmware's seed, rewritten when it changes -- by Lamb::setup(), before the settings are read.
void LambPlatform::begin()
{
  loop_start_ms = millis();
  loop_start_us = micros();
#if defined(CONFIG_SOC_SERIES_STM32H7X) && defined(CONFIG_CPU_CORTEX_M4) && DT_NODE_EXISTS(DT_NODELABEL(sram4))
  //! [P339] Tell the M7 companion this image reached LambLisp (zephyr_m7_companion/src/main.cpp, same address).
  *(volatile uint32_t *) (DT_REG_ADDR(DT_NODELABEL(sram4)) + DT_REG_SIZE(DT_NODELABEL(sram4)) - 4096 - 256 - 16) = 0x4D345550u;
#endif
#if LL_LINK_M7
  k_thread_start(ll_dual_start_tid);
#endif
  identification();
}

void LambPlatform::end() {}

void LambPlatform::loop(void)
{
  loop_start_ms = millis();
  loop_start_us = micros();
}

#endif // LL_ZEPHYR
