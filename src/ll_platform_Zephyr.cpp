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
#endif
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/random/random.h>
#include <zephyr/fs/fs.h>
#include <zephyr/version.h>
#include <zephyr/cache.h>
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

static const struct device *const ll_console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
RING_BUF_DECLARE(ll_console_rx, 1024);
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

#if defined(CONFIG_SOC_SERIES_STM32H7X)
//! The Arduino bootloader's "1200-baud touch": a host that opens the console at 1200 baud and drops
//! DTR asks for DFU.  Write the bootloader's magic to RTC backup register 0 and reset, as Arduino's
//! core does (`_ontouch1200bps_`), so `pio upload` reflashes without a double-tap of reset.
//! Polled from a kernel timer, so it works while the interpreter is busy.
static void ll_touch1200_poll(struct k_timer *t)
{
  (void) t;
  uint32_t baud = 0, dtr = 1;
  if (uart_line_ctrl_get(ll_console, UART_LINE_CTRL_BAUD_RATE, &baud) != 0 || baud != 1200) return;
  if (uart_line_ctrl_get(ll_console, UART_LINE_CTRL_DTR, &dtr) != 0 || dtr != 0) return;
  RCC->APB4ENR |= RCC_APB4ENR_RTCAPBEN;          //!< the backup registers sit behind the RTC's APB clock
  PWR->CR1     |= PWR_CR1_DBP;                   //!< backup-domain write access
  while (!(PWR->CR1 & PWR_CR1_DBP)) {}
  RTC->BKP0R = 0xDF59;                            //!< the Arduino bootloader's "stay in DFU" magic
  __DSB();
  NVIC_SystemReset();
}
K_TIMER_DEFINE(ll_touch1200_timer, ll_touch1200_poll, NULL);
#endif

void LambStdioClass::begin(unsigned long baudrate)
{
  (void) baudrate;                     //!< CDC-ACM ignores the line rate
  setvbuf(stdout, NULL, _IONBF, 0);    //!< every byte to the device now; a prompt has no newline
  if (device_is_ready(ll_console)) {
    uart_irq_callback_user_data_set(ll_console, ll_console_isr, nullptr);
    uart_irq_rx_enable(ll_console);
#if defined(CONFIG_SOC_SERIES_STM32H7X)
    k_timer_start(&ll_touch1200_timer, K_MSEC(100), K_MSEC(100));
#endif
  }
}
void LambStdioClass::end()                       { if (device_is_ready(ll_console)) uart_irq_rx_disable(ll_console); }
int  LambStdioClass::setTxBufferSize(int n)      { (void) n; return 1; }
int  LambStdioClass::setRxBufferSize(int n)      { (void) n; return 1; }
bool LambStdioClass::set_input_callback(void (*cb)()) { (void) cb; return false; }
int  LambStdioClass::availableForWrite()         { return 1; }
int  LambStdioClass::write(uint8_t c)            { putchar(c); return 1; }
void LambStdioClass::flush(void)                 { fflush(stdout); }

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

// ---------------------------------------------------------------------------
// Memory
// ---------------------------------------------------------------------------

#include <malloc.h>
extern "C" void *_sbrk(intptr_t incr);             //!< Zephyr's newlib hook (libc-hooks.c)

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
LL_int32 LambPlatform::cell_pool_free()          { return free_heap(); }
LL_int32 LambPlatform::free_internal()           { return free_heap(); }
LL_int32 LambPlatform::free_dma()                { return free_heap(); }
LL_int32 LambPlatform::largest_free_internal()   { return free_heap(); }
LL_int32 LambPlatform::largest_free_dma()        { return free_heap(); }

LL_int32 LambPlatform::free_stack()
{
  size_t unused = 0;
  if (k_thread_stack_space_get(k_current_get(), &unused) != 0) return -1;
  return (LL_int32) unused;
}

LL_int32 LambPlatform::cpu_mhz()                 { return (LL_int32) (sys_clock_hw_cycles_per_sec() / 1000000); }

//! [B593] Raw storage, no constructors; nullptr on exhaustion, never a throw.
void *LambPlatform::cell_block_alloc(unsigned long nbytes) { return ::operator new((size_t) nbytes, std::nothrow); }
void  LambPlatform::cell_block_free(void *blk)             { if (blk) ::operator delete(blk); }

//! One on-chip heap on `portenta-h7-iram`.  The SDRAM heap of `-iram-psram` reports "PSRAM   ".
const char *LambPlatform::mem_placement(void *p)
{
  uintptr_t a = (uintptr_t) p;
  if (a >= 0xC0000000u && a < 0xC0800000u) return "PSRAM   ";
  return "INTERNAL";
}

Bool_t LambPlatform::heap_integrity_check(bool complain) { (void) complain; return 0; }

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

void LambPlatform::reboot()                        { sys_reboot(SYS_REBOOT_COLD); }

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

static int ll_zephyr_errno(int rc) { errno = -rc; return -1; }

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
}

extern "C" int ll_zephyr_fs_seed(void);            //!< zephyr/fs_seed.cpp

//! Bare file names resolve under the littlefs mount (posix_find_data_dir); the library there is the
//! firmware's seed, rewritten when it changes.
void LambPlatform::begin()
{
  loop_start_ms = millis();
  loop_start_us = micros();
  identification();
  ll_zephyr_fs_seed();
}

void LambPlatform::end() {}

void LambPlatform::loop(void)
{
  loop_start_ms = millis();
  loop_start_us = micros();
}

#endif // LL_ZEPHYR
