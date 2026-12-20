// Copyright 2026 by Frobenius Norm LLC 2026-05-16
// Free for non-commercial use. Commercial use requires a license.
#include "ll_platform_generic.h"

#include <stdio.h>
#include <string.h>

AsciiConverter ascii;

#include <stdlib.h>
#if LL_ESP32
#include "esp_heap_caps.h"
#include "multi_heap.h"
#include "freertos/FreeRTOS.h"
#endif

/*! Allocate a bulk VM payload, preferring PSRAM (see ll_platform_generic.h).  [B95]
  The PSRAM probe is done ONCE and cached: on a part without PSRAM every payload would otherwise
  pay a failing heap_caps_malloc before falling back.
*/
#if LL_ESP32
static bool ll_payload_have_psram()
{
  static int psram_ok = -1;
  if (psram_ok < 0) {
    void *probe = heap_caps_malloc(8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    psram_ok = probe ? 1 : 0;
    if (probe) heap_caps_free(probe);
  }
  return psram_ok;
}
#endif

//! [P319] THE PAYLOAD HEAP.  On an ESP32 it is a region of its own with its own allocator (the
//! IDF's multi_heap, TLSF), taken from PSRAM where the part has it.  On a host it is the C heap
//! with a byte budget: each block carries a 16-byte size header, so the budget and the high-water
//! mark are exact and the exhaustion behaviour matches the board's.
/*! [P319] ONE HEAP, SO THERE IS NOTHING HERE TO TRACK IT WITH ON AN ESP32: the IDF's heap_caps
  accounting already knows the whole heap, and a second set of counters beside it would be a
  hand-maintained copy that can disagree.  A host has no allocator to ask, so it keeps its own --
  each block carries a size header, which makes `used` and the high-water mark exact. */
#if !LL_ESP32
static const size_t LL_PH_HDR = 16;         //!< keeps every block max-aligned
static size_t ll_ph_used = 0, ll_ph_hw = 0;
/*! THE HEAP CEILING: how many bytes this host is allowed to hand out at once, 0 for no limit.
  It makes a host behave like a part with that much memory -- the cell pool and payloads draw from
  one heap here exactly as they do on a board, so taking cells away really does leave payloads more
  room, and asking for too much really does fail.  Without it a host cannot refuse an allocation at
  all, so the parameter search that asks "at what pool size do payload collections stop?" has no
  signal to find. */
static size_t ll_sysheap_cap = 0;
#endif

static uint64_t ll_ph_alloc_total = 0;
uint64_t ll_payload_alloc_total() { return ll_ph_alloc_total; }

/*! Read and set the heap ceiling.  `ll_sysheap_cap_set` returns false where there is no ceiling to
  set -- on an ESP32 the part itself is the limit and this layer keeps no running total to test a
  cap against, so a caller is told rather than left believing one is in force.
  `ll_sysheap_cap_remaining` is what is still available under it, or 0 when none is set; a caller
  wanting "how much is left" must therefore check `ll_sysheap_cap_bytes()` first. */
size_t ll_sysheap_cap_bytes()
{
#if LL_ESP32
  return 0;
#else
  return ll_sysheap_cap;
#endif
}

bool ll_sysheap_cap_set(size_t nbytes)
{
#if LL_ESP32
  (void) nbytes;
  return false;
#else
  ll_sysheap_cap = nbytes;
  return true;
#endif
}

size_t ll_sysheap_cap_remaining()
{
#if LL_ESP32
  return 0;
#else
  if (!ll_sysheap_cap) return 0;
  return (ll_ph_used >= ll_sysheap_cap) ? 0 : (ll_sysheap_cap - ll_ph_used);
#endif
}

/*! FALSE ON AN ESP32, AND THAT IS NOT A STUB.  The IDF exposes its minimum-free figure
  (`heap_caps_get_minimum_free_size`) and no public way to restart it, so on a board `high_water`
  is always SINCE BOOT.  Returning false says so to the caller; a silent no-op would let a reader
  believe a window had been opened and then read a figure covering the whole run. */
bool ll_sysheap_high_water_reset()
{
#if LL_ESP32
  return false;
#else
  ll_ph_hw = ll_ph_used;
  return true;
#endif
}

/*! THE WHOLE 8-BIT-ADDRESSABLE HEAP, internal and PSRAM together, because that is what a cell
  block, a slab and a payload all draw on.  Reported from the IDF rather than from counters of our
  own: these figures include every other allocation in the system, which is the point -- the VM is
  not the only claimant. */
#if LL_ZEPHYR
void ll_zephyr_heap_extent(size_t &size, size_t &largest_free);   //!< ll_platform_Zephyr.cpp
#endif
void ll_sysheap_info(LLSysHeapInfo &info)
{
#if LL_ESP32
  const uint32_t caps = MALLOC_CAP_8BIT;
  info.size         = heap_caps_get_total_size(caps);
  info.used         = info.size - heap_caps_get_free_size(caps);
  info.high_water   = info.size - heap_caps_get_minimum_free_size(caps);   //!< since BOOT; see the reset
  //! [B1393] READ IT WITH THE CAPABILITY THE ALLOCATOR ASKS FOR.  `ll_sysheap_alloc_bytes()` below
  //! takes MALLOC_CAP_SPIRAM on a part that has PSRAM and never falls back to internal DRAM, so the
  //! 8-bit aggregate answers a question nothing asked: it reported a 114,676-byte largest block --
  //! internal DRAM -- beside a refused 2,000-byte payload request.  `size`, `used` and `high_water`
  //! stay the whole-8-bit-heap figures their callers document.
  info.largest_free = heap_caps_get_largest_free_block(
                        ll_payload_have_psram() ? (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : caps);
#else
  info.size         = 0;                    //!< a host heap has no fixed size to report
  info.used         = ll_ph_used;
  info.high_water   = ll_ph_hw;
  info.largest_free = 0;                    //!< malloc exposes no such figure
#if LL_ZEPHYR
  ll_zephyr_heap_extent(info.size, info.largest_free);
#endif
#endif
}

/*! PSRAM ONLY on a part that has it: NULL when the payload heap is full, NEVER internal DRAM and
  never the general heap once the payload heap exists.  A miss is the caller's to handle:
  `Lamb::payload_alloc()` collects and retries, then raises.  [B1041] [P319] */
/*! Bytes from the one system heap.  PSRAM-first on a part that has it, and NEVER a fall back to
  internal DRAM -- a full PSRAM returns NULL and the caller decides, because internal DRAM is the
  only memory a flash read can bounce through and draining it breaks the filesystem.  [B1041] */
#if LL_ZEPHYR_SDRAM
void *ll_zephyr_sdram_alloc(size_t nbytes);   //!< ll_platform_Zephyr.cpp
void  ll_zephyr_sdram_free(void *p);
#endif
void *ll_sysheap_alloc_bytes(size_t nbytes)
{
  if (nbytes == 0) nbytes = 1;      //!< new T[0] yields a unique non-null pointer; match that
#if LL_ESP32
  if (ll_payload_have_psram()) return heap_caps_malloc(nbytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return malloc(nbytes);
#else
  const size_t total = nbytes + LL_PH_HDR;
  if (ll_sysheap_cap && ll_ph_used + total > ll_sysheap_cap) return nullptr;   //!< the ceiling
#if LL_ZEPHYR_SDRAM
  char *raw = (char *) ll_zephyr_sdram_alloc(total);   //!< the SDRAM heap, never newlib's [P335]
#else
  char *raw = (char *) malloc(total);
#endif
  if (!raw) return nullptr;
  *(size_t *) raw = total;
  ll_ph_used += total;
  if (ll_ph_used > ll_ph_hw) ll_ph_hw = ll_ph_used;
  return raw + LL_PH_HDR;
#endif
}

void ll_sysheap_free(void *p)
{
  if (!p) return;
#if LL_ESP32
  free(p);                          //!< free() handles heap_caps blocks on the IDF
#else
  char *raw = (char *) p - LL_PH_HDR;
  ll_ph_used -= *(size_t *) raw;
#if LL_ZEPHYR_SDRAM
  ll_zephyr_sdram_free(raw);
#else
  free(raw);
#endif
#endif
}

/*! THE PAYLOAD LAYER, and it is thin on purpose: the bytes come from the system heap above, and
  what this pair adds is the payload byte count and the device hook.  Both belong to payloads
  ALONE -- the hook unregisters memory a driver handed to a device, which a cell block or a slab
  never did, so it must not fire for them. */
void *ll_payload_alloc_bytes(size_t nbytes)
{
  void *p = ll_sysheap_alloc_bytes(nbytes);
  if (p) ll_ph_alloc_total += (nbytes == 0 ? 1 : nbytes);
  return p;
}

void (*ll_payload_free_hook)(void *p) = nullptr;

void ll_payload_free(void *p)
{
  if (!p) return;
  if (ll_payload_free_hook) ll_payload_free_hook(p);
  ll_sysheap_free(p);
}

/*! [P254] Allocate a HOT, LONG-LIVED, SMALL VM structure, preferring INTERNAL DRAM.  The mirror of
  ll_payload_alloc_bytes() above -- read the header block beside its declaration for which
  structures qualify and why, and for why uPy's speed on small integers is NOT this mechanism.

  NO PER-PART GUARD, deliberately.  Every ESP32 env takes this path -- S3, classic WROVER, RISC-V
  C5 -- exactly as
  `heap_caps_malloc_extmem_enable()` in identification() has no per-part guard either.  The parts
  differ in how much internal SRAM they have, not in whether a hot structure belongs there, and the
  fallback below is what handles the difference.

  FALLS BACK TO PSRAM AND THEN TO malloc, AND THE ORDER MATTERS.  Internal first (the point);
  PSRAM next, so a part that cannot spare 72 KB of internal still BOOTS with the cache merely slow
  rather than absent; malloc last for the hosts and any non-PSRAM part.  Returning null here would
  make a performance preference into a boot failure, which is the opposite of the trade P254 makes.

  The PSRAM probe is NOT cached the way ll_payload_alloc_bytes caches its own: this runs a handful
  of times per process (two structures, plus a rootstack upsize now and then), so a cache would add
  a static to save nothing measurable.
*/
void *ll_fastram_alloc_bytes(size_t nbytes)
{
  if (nbytes == 0) nbytes = 1;      //!< new T[0] yields a unique non-null pointer; match that
#if LL_ESP32
  void *p = heap_caps_malloc(nbytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (p) return p;                  //!< the intended placement
  p = heap_caps_malloc(nbytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p) return p;                  //!< internal is full -- slow is better than dead (see above)
#endif
  return malloc(nbytes);
}

void ll_fastram_free(void *p)
{
  free(p);                          //!< free() handles heap_caps_malloc blocks on the IDF
}

//! Definitions for the two globals declared beside `LambPreSettings` -- see the header for why each
//! exists.  `ll_va_list_max` MUST hold a usable value from static init: `va_list_expand()` formats
//! log lines long before `load()` is reachable (there is no filesystem yet), so a zero here would
//! cap every early message at nothing.
LambPreSettings ll_pre_settings;
LL_int32        ll_va_list_max = (LL_int32) toString_MAX_LENGTH;
LL_int32        ll_cell_block_size_effective = 0;   //!< [B859] 0 = the request was honoured

//! Inclusive bounds for `va_list_max`.  The FLOOR is the start size -- a cap below the buffer the
//! function begins with would make the very first message a truncation.  The CEILING is
//! `autobuf_t`'s own `_max_`: past it `upsize()` raises [B175], and raising inside the formatter
//! means throwing while building the message the throw needs formatted.
#define LL_VA_LIST_MAX_FLOOR   1024
#define LL_VA_LIST_MAX_CEILING 65536

//! THE KEY TABLE: ONE LIST FOR THE READER AND THE WRITER.  `apply_key` accepts exactly these and
//! `ll_pre_settings_emit` writes exactly these, in this order, so a key cannot be readable and then
//! erased by the next rewrite.  `boot_pending` is the one key outside it: the writer emits the
//! value it is given, not the field.  [P285] [B417] [B888]
struct LambPreSettingsKey { const char *name; LL_int32 LambPreSettings::*field; };
static const LambPreSettingsKey ll_pre_settings_keys[] = {
  { "cell_block_size",      &LambPreSettings::cell_block_size      },
  { "gc_pool_target",       &LambPreSettings::gc_pool_target       },   //!< B610
  { "extension_block_size", &LambPreSettings::extension_block_size },
  { "max_cell_blocks",      &LambPreSettings::max_cell_blocks      },   //!< [B1127] [B1131]
  { "ncg_frame_pool_size",  &LambPreSettings::ncg_frame_pool_size  },
  { "gc_persist",           &LambPreSettings::gc_persist           },   //!< [P311] 4.1
  { "va_list_max",          &LambPreSettings::va_list_max          },
  { "gc_total_marked",      &LambPreSettings::gc_total_marked      },   //!< B247
  { "sint_in_iram",         &LambPreSettings::sint_in_iram         },   //!< P285
  { "rootstack_in_iram",    &LambPreSettings::rootstack_in_iram    },   //!< P285
  { "markstack_in_iram",    &LambPreSettings::markstack_in_iram    },   //!< P285
  { "rootstack_max",        &LambPreSettings::rootstack_max        },   //!< P298
  { "rootstack_init",       &LambPreSettings::rootstack_init       },   //!< P298
  { "markstack_init",       &LambPreSettings::markstack_init       },   //!< P298
};
static const int ll_pre_settings_nkeys = sizeof(ll_pre_settings_keys) / sizeof(ll_pre_settings_keys[0]);

//! One `key . value` pair -> one field.  Returns false when the key is none of ours, so the caller
//! can SAY SO rather than let an unrecognised key fall off the end of the chain.  [B888]
bool LambPreSettings::apply_key(const char *key, long val)
{
  bool res = false;
  if (strcmp(key, "boot_pending") == 0) { boot_pending = (LL_int32) val; res = true; }   //!< B441
  for (int i = 0; !res && i < ll_pre_settings_nkeys; i++)
    if (strcmp(key, ll_pre_settings_keys[i].name) == 0) {
      this->*(ll_pre_settings_keys[i].field) = (LL_int32) val;
      res = true;
    }
  return res;
}

//! Largest settings file the writer can emit, named ONCE for all three users: the writer renders
//! into this many bytes, the comparator reads one more, and `load()` reads the file in one call of
//! this size -- so they cannot drift apart, and adding a key moves all three together.  [B1237]
static const size_t LL_SETTINGS_RENDER_MAX = 2560;

void LambPreSettings::load()
{
  LL_File *f = ll_file_system.open(LAMB_SETTINGS_PATH, "r");
  if (!f || !f->isOpen()) { delete f; return; }
  char line[256], key[64];
  long val;
  int len = 0, c;
  bool overflow = false;
  //! ONE BLOCK READ PER BUFFER, NOT ONE FILESYSTEM CALL PER BYTE.  The parse below is unchanged
  //! and still consumes ONE character at a time; only where the character comes from has changed.
  //! Refilling on exhaustion keeps any file size correct, so no key can be lost to a buffer smaller
  //! than the file.  The `open` cannot be skipped here -- at boot the file is the only source of the
  //! geometry -- so it remains the larger half of what this costs.
  //!
  //! SIZED TO READ THE WHOLE FILE IN ONE CALL.  The file the writer emits is ~626 bytes for the
  //! current key set, so a 512-byte buffer took two reads; one read is worth ~260 us of boot, which
  //! is SMALL -- a block read is ~85 us and what remains after the `open` is the sscanf parse, not
  //! the I/O.  Matching `LL_SETTINGS_RENDER_MAX` keeps one read the normal case as keys are added.
  //! [B1237]
  char fbuf[LL_SETTINGS_RENDER_MAX];
  int  fgot = 0, fix = 0;
  while (true) {
    if (fix >= fgot) { fgot = f->read(fbuf, (int) sizeof(fbuf)); fix = 0; }
    c = (fix < fgot) ? (int) (unsigned char) fbuf[fix++] : EOF;
    if (c == '\n' || c == EOF) {
      line[len] = '\0';
      if (len > 0) {
        const char *p = line;
        //! PARSE EVERY PAIR ON THE LINE, NOT THE FIRST ONE ONLY.  A hand-written
        //!     ((cell_block_size . 32768) (gc_pool_target . 32768) (va_list_max . 8301))
        //! is a correct s-expression, and a single `sscanf` would take `cell_block_size` and
        //! SILENTLY DISCARD the rest.  [B888]
        //!
        //! THE ADVANCE IS THE PART THAT IS EASY TO GET WRONG, so it is spelt out.  After matching
        //! `a . 1` in `a . 1) (b . 2))` the remaining text starts `) (` -- so stepping past the
        //! matched characters is not enough; the skip must tolerate the closing paren, the next
        //! opening paren and the whitespace between them.  `%n` (which does NOT count toward
        //! sscanf's return, so the `== 2` test is unaffected) reports how far the match reached.
        //!
        //! `;` IS DELIBERATELY NOT IN THE SKIP SET.  A comment must STOP the line's parse, not be
        //! stepped over, or `; 8192 = default block 1` in the shipped file's own prose would be
        //! mined for keys.  That is also what keeps [B859]'s effective-size line a comment rather
        //! than a value (see `ll_cell_block_size_effective`).
        int npairs = 0;
        while (true) {
          while (*p == '(' || *p == ')' || *p == ' ' || *p == '\t' || *p == '\r') p++;
          int consumed = -1;
          if (sscanf(p, "%63[a-zA-Z0-9_] . %ld%n", key, &val, &consumed) != 2) break;
          if (consumed <= 0) break;         //!< cannot happen (%63[...] needs >=1 char); never loop forever on it
          if (!apply_key(key, val))
            global_printf("[settings] unknown key '%s' (value %s) in " LAMB_SETTINGS_PATH
                          " -- IGNORED, and dropped from the file on the next rewrite\n",
                          key, ascii.dec((LL_int64) val));
          npairs++;
          p += consumed;
        }
        //! AND SAY SO WHEN SOMETHING ON THE LINE WAS NOT UNDERSTOOD.  Parsing the whole line
        //! handles the alist layout; this catches the rest -- a mistyped separator, a non-integer
        //! value, a stray word -- which the loop above would otherwise discard in silence.
        //! Trailing `)`/whitespace is consumed above and a `;` comment is accepted, so
        //! this is silent on every file the VM writes and on both shipped defaults.  [B888]
        while (*p == '(' || *p == ')' || *p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p != '\0' && *p != ';')
          global_printf("[settings] " LAMB_SETTINGS_PATH ": %s pair(s) read from this line, then "
                        "unparsed text IGNORED: '%s'\n", ascii.dec((LL_int32) npairs), p);
        //! A LINE LONGER THAN THE BUFFER IS TRUNCATED, AND EVERY PAIR ON IT COUNTS.  The character
        //! loop below drops bytes past `sizeof(line)-1`, so a 256-byte cut can lose later keys --
        //! and if it lands mid-number, `%ld` happily reads the surviving digits and stores a value
        //! that is in the file NOWHERE.  That is the same silently-wrong-input failure one layer
        //! down, so it is reported rather than absorbed.
        //! Comment lines are exempt: prose is allowed to be long and nothing reads it.  [B888]
        const char *q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (overflow && *q != ';')
          global_printf("[settings] " LAMB_SETTINGS_PATH ": a line longer than %s bytes was "
                        "TRUNCATED -- keys past the cut are LOST and a value cut mid-digit reads "
                        "WRONG.  Put one key per line.\n",
                        ascii.dec((LL_int32) (sizeof(line) - 1)));
      }
      len = 0;
      overflow = false;
      if (c == EOF) break;
    }
    else if (len < (int) sizeof(line) - 1) line[len++] = (char) c;
    else overflow = true;   //!< [B888] see the report above; never drop bytes in silence
  }
  f->close();
  delete f;

  //! CLAMP, THEN PUBLISH -- in that order, and never publish the raw value.  An out-of-range
  //! `va_list_max` is not a user error worth refusing a boot over, but it IS unrepresentable
  //! downstream: below the start size every message truncates, above `autobuf_t::_max_` the
  //! formatter raises while formatting.  Clamping here means no consumer has to re-check.
  if (va_list_max < LL_VA_LIST_MAX_FLOOR)   va_list_max = LL_VA_LIST_MAX_FLOOR;
  if (va_list_max > LL_VA_LIST_MAX_CEILING) va_list_max = LL_VA_LIST_MAX_CEILING;
  ll_va_list_max  = va_list_max;

  //! NORMALISE TO 0/1 so every consumer can test it as a boolean and a typo cannot mean "maybe".
  //! Any non-zero value is ON, which is the safe direction: a garbled key leaves persistence
  //! WORKING rather than silently disabling the shipping default.  [P311] 4.1
  if (gc_persist != 0) gc_persist = 1;
  //! [P298] Clamp the GC-stack sizes here so neither consumer re-checks; 0 is the
  //! "use the compiled default" sentinel and must survive.
  if (rootstack_max  < 0) rootstack_max  = 0;
  if (rootstack_init < 0) rootstack_init = 0;
  if (markstack_init < 0) markstack_init = 0;
  //! A deep-recursion floor for rootstack_max, NOT a boot requirement -- do not lower it to a
  //! boot minimum.  [P298] [P335] M0
  if (rootstack_max  > 0 && rootstack_max < 1024) rootstack_max = 1024;
  if (rootstack_init > 0 && rootstack_max > 0 && rootstack_init > rootstack_max) rootstack_init = rootstack_max;

  //! SELF-RESET A SETTING THAT DID NOT SURVIVE ITS OWN BOOT.  [B441]
  //! `gc_total_marked` is a persisted LIVE SET and the heap is sized at 2x it (ll_vm_mem.cpp).  A
  //! run that drove the live set above what this board can hold therefore writes a number the NEXT
  //! boot cannot satisfy, and `setup()` then throws std::bad_alloc on every reset.  TWO THINGS MAKE
  //! THAT HARD TO ATTRIBUTE: the run that wrote the number SUCCEEDED, and a firmware-only reflash
  //! does not clear the file.
  //! The sentinel makes that self-correcting: if the previous boot set `boot_pending` and never
  //! cleared it, the values it was using did not survive, so drop the risky one and carry on with
  //! the built-in default.  A boot that ignores a bad hint is recoverable; a boot that dies on one
  //! is not, and it dies identically every time.
  //! ONLY `gc_total_marked` IS DISCARDED.  The others are operator intent -- a hand-set
  //! cell_block_size or va_list_max should survive a crash it probably did not cause -- whereas
  //! this one is a machine-written hint whose only defence is that it is cheap to recompute.
  if (boot_pending) {
    if (gc_total_marked > 0) {
      global_printf("[settings] previous boot did not complete with gc_total_marked=%s -- "
                    "discarding it and using the default heap size\n",
                    ascii.dec(gc_total_marked));
      gc_total_marked = 0;
      gc_pool_target  = 0;   //!< [B610] same reasoning: a boot that did not complete proves nothing
    }
  }
  ll_pre_settings = *this;     //!< B417: the GC's rewrite reads this to preserve keys it does not own
  //! ARM THE SENTINEL BEFORE THE RISKY VALUE IS USED, not after.  Written here because everything
  //! downstream -- the heap sizing, the exec pool, setup.scm -- happens after load() returns, and a
  //! sentinel armed after the dangerous step would never see the failure it exists to catch.
  ll_pre_settings_write(1);
}

//! [B1085] Counters for the changed-check below.  `skipped` is the one worth reading: it is how
//! many flash writes the comparison removed, and a run where it stays 0 while `done` climbs means
//! something really is changing every cycle and the stall is back by another route.
LL_int32 _ll_settings_writes_done    = 0;
LL_int32 _ll_settings_writes_skipped = 0;

//! WHAT WE LAST PUT ON DISK, SO AN UNCHANGED RENDER COSTS NO FILESYSTEM CALL AT ALL.  Opening the
//! file is ~3.2 ms on LittleFS, measured on its own, and that is what not opening it saves;
//! `gc_total_marked` and `gc_pool_target` are SATURATING monotonic high-waters, so on a board past
//! its first heavy workload every call renders the same bytes.  COLD OR DISAGREEING FALLS THROUGH
//! TO THE FILE, which stays authoritative for the first decision of each boot.  [B1237]
static char   _ll_settings_last[LL_SETTINGS_RENDER_MAX];
static size_t _ll_settings_last_len = 0;
static bool   _ll_settings_last_valid = false;

static void ll_settings_remember(const char *buf, size_t len)
{
  if (len > sizeof(_ll_settings_last)) { _ll_settings_last_valid = false; return; }
  memcpy(_ll_settings_last, buf, len);
  _ll_settings_last_len   = len;
  _ll_settings_last_valid = true;
}

//! [B1085] Does the file on disk already hold exactly these bytes?  A read is far cheaper than a
//! flash rewrite -- which measures 76-352 ms -- and it is the only way to answer the question
//! across a reboot.  FALSE ON ANY DOUBT -- no file, a short file, a long file, or a read that
//! disagrees anywhere.  The expensive direction is skipping a write that was needed, so every
//! uncertain case writes.
//!
//! ONE BLOCK READ, NOT ONE FILESYSTEM CALL PER BYTE: at 14.3 us/byte a 626-byte settings file
//! cost 8,953 us to compare.  Reading len+1 bytes makes a SHORT and a LONGER file both fail the
//! count test, so no trailing EOF probe is needed.  [B1237]
static bool ll_settings_file_matches(const char *buf, size_t len)
{
  char rd[LL_SETTINGS_RENDER_MAX + 1];
  if (len >= sizeof(rd)) return false;
  LL_File *f = ll_file_system.open(LAMB_SETTINGS_PATH, "r");
  if (!f || !f->isOpen()) { delete f; return false; }
  const int got = f->read(rd, (int) (len + 1));
  f->close();
  delete f;
  return (got == (int) len) && (memcmp(rd, buf, len) == 0);
}

//! One writer for the settings file, so a key added to LambPreSettings cannot be silently dropped
//! by a caller that does not know about it.  Best-effort: a board with no writable FS simply keeps
//! whatever it had, which is safe.  [B441]
void ll_pre_settings_write(LL_int32 boot_pending)
{
  //! `gc_persist 0` MAKES THIS FILE READ-ONLY.  Every write goes through here -- the geometry
  //! persist from `persist_geometry()`, and the two `boot_pending` writes that bracket startup --
  //! so one gate is the whole switch, and a write added later is covered without being told.
  //! Gating `persist_geometry()` instead would leave `boot_pending` toggling and the file would
  //! still change on every boot.  [P311] 4.1
  if (ll_pre_settings.gc_persist == 0) {
    //! ONCE PER BOOT, not per call: this is reached from the idle task, so a per-call line would
    //! flood the transcript a measurement is trying to read.
    static bool _said = false;
    if (!_said) {
      _said = true;
      global_printf("[settings] gc_persist 0 -- " LAMB_SETTINGS_PATH " NOT written.  The geometry "
                    "will not adapt across boots, and boot_pending is not maintained, so a failed "
                    "startup is not detected.  This is a MEASUREMENT configuration.\n");
    }
    return;
  }
  ll_pre_settings_emit(boot_pending);
}

void ll_pre_settings_emit(LL_int32 boot_pending)
{
  //! [B1085] RENDER FIRST, THEN WRITE ONLY IF THE CONTENT CHANGED.  The GC calls this on every pool
  //! expansion and every new live-set peak, and a flash write costs far more than comparing ~1 KB.
  //!
  //! THE COMPARISON IS AGAINST THE FILE, NOT AGAINST THE LAST WRITE THIS BOOT.  A remembered
  //! buffer would make the first write of every boot unconditional, which is precisely the case
  //! that matters once the geometry has converged -- the steady state is "nothing has changed
  //! since last time the board ran", and that is a cross-boot statement.
  //!
  //! IT GATES THE ONE WRITER, so every caller and every key added later is covered without being
  //! told -- the same reason `gc_persist` gates here rather than at `persist_geometry()`.
  //! The `boot_pending` bracket writes are NOT suppressed by this and must not be: those two
  //! genuinely differ in content, which is the whole point of the sentinel.
  char   _buf[LL_SETTINGS_RENDER_MAX];
  size_t _len = 0;
  bool   _ovf = false;
  auto put = [&](const char *t) {
    const size_t n = strlen(t);
    if (_len + n >= sizeof(_buf)) { _ovf = true; return; }   //!< never silently truncate
    memcpy(_buf + _len, t, n); _len += n;
  };
  put("; Settings-Lamb.scm -- auto-written by the VM.  Reboot required.\n");
  put("; boot_pending 1 means a boot was attempted with these values and did not finish.\n");
  //! SAY SO IN THE FILE WHEN THE FILE IS NOT WHAT RAN.  `cell_block_size` below the boot pool
  //! target is REPLACED BY THE TARGET, so the file records the effective size beside the request.
  //! [B859] [B761] [B858]
  //!
  //! A COMMENT, NOT THE KEY -- see `ll_cell_block_size_effective` for why writing it back as a
  //! value would be [B248]/[B441] and would latch.  The line is informational, is regenerated from
  //! scratch on every write, and is absent whenever the request was honoured, so its PRESENCE is
  //! the signal.
  if (ll_cell_block_size_effective > 0
      && ll_cell_block_size_effective != ll_pre_settings.cell_block_size) {
    AsciiConverter a1, a2;
    put("; cell_block_size override: requested "); put(a1.dec(ll_pre_settings.cell_block_size));
    put(", EFFECTIVE ");                                put(a2.dec(ll_cell_block_size_effective));
    put(" -- the value below is the REQUEST and is not what the heap was built with.\n");
    put("; The knob that binds the initial block below the pool target is gc_pool_target, not this one.\n");
  }
  //! EVERY KEY THE READER ACCEPTS, FROM THE SAME TABLE.  This writer REPLACES the file, so a key it
  //! did not emit would be ERASED on the first heap expansion.  [B417] [B1030] [P285]
  for (int i = 0; i < ll_pre_settings_nkeys; i++) {
    put(i == 0 ? "((" : " (");
    put(ll_pre_settings_keys[i].name);
    put(" . ");
    put(AC().dec(ll_pre_settings.*(ll_pre_settings_keys[i].field)));
    put(")\n");
  }
  put(" (boot_pending . ");         put(ascii.dec(boot_pending));                         put("))\n");

  //! OVERFLOW FAILS TOWARDS WRITING.  If the content outgrew the buffer we cannot say whether it
  //! changed, and a skipped write loses an operator's setting silently where a redundant write
  //! only costs time.  Say so, once, rather than letting the buffer size become a silent cap.
  if (_ovf) {
    //! ONCE PER BOOT, like the `gc_persist 0` notice above: this is reached from the idle task,
    //! so a per-call line would flood the transcript a measurement is trying to read.
    static bool _said_ovf = false;
    if (!_said_ovf) {
      _said_ovf = true;
      global_printf("[settings] rendered settings exceeded the render buffer -- writing "
                    "unconditionally and skipping the changed-check; raise _buf in "
                    "ll_pre_settings_write()\n");
    }
  }
  else if (_ll_settings_last_valid && _ll_settings_last_len == _len
           && memcmp(_ll_settings_last, _buf, _len) == 0) {
    _ll_settings_writes_skipped++;
    return;                       //!< we wrote these bytes ourselves; no filesystem call needed
  }
  else if (ll_settings_file_matches(_buf, _len)) {
    ll_settings_remember(_buf, _len);
    _ll_settings_writes_skipped++;
    return;                       //!< identical on disk: nothing to record, so nothing to write
  }

  //! [B1092] WRITE A TEMPORARY FILE, THEN RENAME IT OVER THE REAL ONE.  Opening the real file "w"
  //! truncates it on the spot, so a reset landing before the data is committed would leave it
  //! EMPTY, and the next boot would size the pool at the default and persist that over the file.
  //! The deferred write ([B1085]) fires about 1 s after a new live-set peak.  A rename
  //! is atomic in LittleFS: a reset leaves the old file or the new one, never neither.
  //! A short write is refused rather than renamed in.
  static const char *const _tmp = LAMB_SETTINGS_PATH ".tmp";
  LL_File *f = ll_file_system.open(_tmp, "w");
  if (!f || !f->isOpen()) { delete f; return; }
  //! ONE BLOCK WRITE.  `LL_File::write(buf, n)` RETURNS THE COUNT WRITTEN, so the short-write
  //! refusal below still holds.  [B1237]
  const int _wrote = f->write(_buf, (int) _len);
  size_t _put = (_wrote > 0) ? (size_t) _wrote : 0;
  f->close();
  delete f;
  if (_put != _len) {
    global_printf("[settings] short write of %s (%s of %s bytes) -- " LAMB_SETTINGS_PATH
                  " left as it was\n", _tmp, ascii.dec((LL_int64) _put), ascii.dec((LL_int64) _len));
    ll_file_system.rm(_tmp);
    return;
  }
  if (ll_file_system.mv(_tmp, LAMB_SETTINGS_PATH) != 0) {
    global_printf("[settings] rename %s -> " LAMB_SETTINGS_PATH " failed -- file left as it was\n", _tmp);
    return;
  }
  ll_settings_remember(_buf, _len);
  _ll_settings_writes_done++;
}

//! The VM is up, so whatever it read was survivable.  Clearing the sentinel is what makes the next
//! boot TRUST the stored values rather than discard them -- without this the mechanism would reset
//! `gc_total_marked` on every single boot and the persistence would be pointless.  [B441]
void ll_settings_boot_ok(void)
{
  if (!ll_pre_settings.boot_pending && ll_pre_settings.gc_total_marked == 0) return;  //!< nothing armed
  ll_pre_settings.boot_pending = 0;
  ll_pre_settings_write(0);
}

//! State for ll_catch()'s one-line-per-ERROR logging (see the macro in ll_platform_generic.h).  [B70]
//! Not thread-local and not reset anywhere: it only ever needs to answer "is this the same error I
//! just logged?", and a stale value from a previous unwind can at worst suppress one duplicate line
//! before the counter resets on the next distinct object.
const void *ll_catch_last_err = 0;
int         ll_catch_repeats  = 0;
