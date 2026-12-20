// Copyright 2026 by Frobenius Norm LLC 2026-12-14 12:40:00
//! @file ll_zephyr_link.h
//! [P343] The link between the M7 and M4 Lisps on a dual-processor STM32H7: two single-producer,
//! single-consumer byte rings at the bottom of SRAM4, one each way.  A byte stream, so LLIP runs over
//! it unchanged.  Neither side waits on the other: a put returns how much fit, a get how much was
//! there.  The M7 keeps SRAM4 cacheable, so its side cleans what it wrote and invalidates what it is
//! about to read; the M4 has no D-cache.  Each index has its own cache line, written by one side only.
#pragma once
#include <stdint.h>
#include <string.h>
#include <zephyr/cache.h>

struct ll_link_ring {
  volatile uint32_t head, drops;  uint32_t pad_h[6];   //!< written by the producer only; `drops` counts messages that did not fit
  volatile uint32_t tail;  uint32_t pad_t[7];   //!< written by the consumer only
  uint8_t data[];
};

#define LL_LINK_RING_BYTES 16384u                                   //!< a power of two
#define LL_LINK_MSG_BYTES  4096u                                    //!< the message rings; a power of two
#define LL_LINK_TO_M4 ((struct ll_link_ring *) 0x38000000u)
#define LL_LINK_TO_M7 ((struct ll_link_ring *) (0x38000000u + 64u + LL_LINK_RING_BYTES))

/*! The file service: the M4 has no filesystem, so it asks the M7 for a file one block at a time.  The
    M4 fills in the request and advances `req`; the M7 fills in the reply and sets `rep` to match.
    One request at a time, because one Lisp asks. */
struct ll_link_file {
  volatile uint32_t req;  uint32_t offset;  char path[120];        //!< written by the M4; an offset of 0 opens the file
  volatile uint32_t rep;  int32_t size, n;  uint32_t sum, pad[4];  //!< written by the M7; a negative size is -errno
  uint8_t data[4096];
};
#define LL_LINK_FILE_BLOCK 4096u
#define LL_LINK_FILE ((struct ll_link_file *) (0x38000000u + 2u * (64u + LL_LINK_RING_BYTES)))

//! The message rings, Lisp to Lisp (open-link-port), after the file block.  They end at +0xB1A0; the
//! M4's fault record starts at +0xCF00 (LL_SRAM4_OWN).
#define LL_LINK_MSG_TO_M4 ((struct ll_link_ring *) (LL_LINK_FILE + 1))
#define LL_LINK_MSG_TO_M7 ((struct ll_link_ring *) ((uint8_t *) LL_LINK_MSG_TO_M4 + 64u + LL_LINK_MSG_BYTES))

//! FNV-1a over one block, so a reply read before it is complete is caught.
static inline uint32_t ll_link_sum(const uint8_t *p, uint32_t n)
{
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
  return h;
}

#if defined(CONFIG_DCACHE) && !defined(LL_LINK_NO_CACHE_OPS)
#define LL_LINK_CLEAN(p, n) sys_cache_data_flush_range((void *) (p), (size_t) (n))
#define LL_LINK_INVD(p, n)  sys_cache_data_invd_range((void *) (p), (size_t) (n))
#else
#define LL_LINK_CLEAN(p, n) ((void) 0)
#define LL_LINK_INVD(p, n)  ((void) 0)
#endif

//! All rings empty and no file request outstanding.  The M7 calls it before it starts the M4.
static inline void ll_link_reset(void)
{
  struct ll_link_ring *r[4] = { LL_LINK_TO_M4, LL_LINK_TO_M7, LL_LINK_MSG_TO_M4, LL_LINK_MSG_TO_M7 };
  for (int i = 0; i < 4; i++) { r[i]->head = r[i]->drops = 0; r[i]->tail = 0; LL_LINK_CLEAN(r[i], 64); }
  LL_LINK_FILE->req = LL_LINK_FILE->rep = 0;
  LL_LINK_CLEAN(LL_LINK_FILE, 160);
}

//! Bytes waiting in `r`, as its consumer sees them.
static inline uint32_t ll_link_avail(struct ll_link_ring *r)
{
  LL_LINK_INVD(&r->head, 32);
  return r->head - r->tail;
}

//! Puts up to `n` bytes in a ring of `cap`; returns how many fit.  Never waits.
static inline uint32_t ll_link_put(struct ll_link_ring *r, uint32_t cap, const uint8_t *p, uint32_t n)
{
  LL_LINK_INVD(&r->tail, 32);
  const uint32_t head = r->head, room = cap - (head - r->tail);
  if (n > room) n = room;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t at = (head + i) & (cap - 1);
    r->data[at] = p[i];
    if ((i + 1 == n) || (((at + 1) & 31) == 0)) LL_LINK_CLEAN(&r->data[at & ~31u], 32);
  }
  __asm__ volatile ("dmb" ::: "memory");
  r->head = head + n;
  LL_LINK_CLEAN(&r->head, 32);
  return n;
}

//! Puts all `n` bytes, or none: a message that does not fit is dropped and counted.  Never waits.
static inline uint32_t ll_link_put_whole(struct ll_link_ring *r, uint32_t cap, const uint8_t *p, uint32_t n)
{
  LL_LINK_INVD(&r->tail, 32);
  if (n > cap - (r->head - r->tail)) {
    r->drops = r->drops + 1;
    LL_LINK_CLEAN(&r->head, 32);
    return 0;
  }
  return ll_link_put(r, cap, p, n);
}

//! Takes up to `n` bytes; returns how many there were.  Never waits.
static inline uint32_t ll_link_get(struct ll_link_ring *r, uint32_t cap, uint8_t *p, uint32_t n)
{
  const uint32_t tail = r->tail, have = ll_link_avail(r);
  if (n > have) n = have;
  __asm__ volatile ("dmb" ::: "memory");
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t at = (tail + i) & (cap - 1);
    if ((i == 0) || ((at & 31) == 0)) LL_LINK_INVD(&r->data[at & ~31u], 32);
    p[i] = r->data[at];
  }
  r->tail = tail + n;
  LL_LINK_CLEAN(&r->tail, 32);
  return n;
}

//! Where every M4 image is linked and the M4 boots: 896 KB for each core above the bootloader.  The
//! M4 builds link here by CONFIG_FLASH_LOAD_OFFSET (zephyr/boards/arduino_portenta_h7_stm32h747xx_m4.conf)
//! and `w3 make m4_flash` writes here; keep the three equal.
#define LL_M4_BOOT_ADDR 0x08120000u

#if defined(CONFIG_CPU_CORTEX_M7) && defined(CONFIG_SOC_SERIES_STM32H7X)
#include <soc.h>
//! Sets the M4's boot address (option byte BOOT_CM4_ADD0) to LL_M4_BOOT_ADDR, if it is not already;
//! the M7 calls it before it releases the M4.  Returns 0, or -1 if the option-byte write failed.
static inline int ll_m4_boot_addr_set(void)
{
  int res = 0;
  const uint32_t want = LL_M4_BOOT_ADDR >> 16;
  if ((FLASH->BOOT4_CUR & FLASH_BOOT4_BCM4_ADD0_Msk) != want) {
    if (FLASH->OPTCR & FLASH_OPTCR_OPTLOCK) { FLASH->OPTKEYR = 0x08192A3Bu; FLASH->OPTKEYR = 0x4C5D6E7Fu; }
    FLASH->BOOT4_PRG = (FLASH->BOOT4_CUR & ~FLASH_BOOT4_BCM4_ADD0_Msk) | want;
    FLASH->OPTCR |= FLASH_OPTCR_OPTSTART;
    while (FLASH->OPTSR_CUR & FLASH_OPTSR_OPT_BUSY) {}
    if ((FLASH->OPTSR_CUR & FLASH_OPTSR_OPTCHANGEERR) || ((FLASH->BOOT4_CUR & FLASH_BOOT4_BCM4_ADD0_Msk) != want)) res = -1;
    FLASH->OPTCR |= FLASH_OPTCR_OPTLOCK;
  }
  return res;
}
#endif
