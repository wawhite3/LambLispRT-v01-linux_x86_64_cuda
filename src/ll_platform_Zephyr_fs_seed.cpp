// Copyright 2026 by Frobenius Norm LLC 2026-12-10
// Free for non-commercial use. Commercial use requires a license.
/*! @file ll_platform_Zephyr_fs_seed.cpp
  The Scheme library carried inside the firmware, written to /lfs at boot when the seed id stored on
  the device differs from the one built in.  This is how a Zephyr board gets its files: the
  platform has no `uploadfs`, so reflashing the firmware is what refreshes the library.

  Files the seed does not name are left alone.  zephyr/generated/ll_fs_seed.inc is written by
  the build (fs_seed_pack.py); without it the seed is empty and nothing is written.
*/
#ifndef LL_FS_SEED_STANDALONE                    //!< [P339] the M7 companion compiles this file alone
#include "ll_platform_generic.h"
#endif
#if LL_ZEPHYR
#include <zephyr/kernel.h>
#include <zephyr/fs/fs.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#if __has_include("../zephyr/generated/ll_fs_seed.inc") && !LL_FS_SEED_ELSEWHERE   //!< [P339] the M4 image: its companion writes /lfs
#include "../zephyr/generated/ll_fs_seed.inc"
#else
#define LL_FS_SEED_ID    ""
#define LL_FS_SEED_FILES 0
static const unsigned char ll_fs_seed[] = { 0, 0, 0, 0 };
static const unsigned int  ll_fs_seed_len = 4;
#endif

static const char *const SEED_ID_PATH = "/lfs/.fs-seed-id";

static uint32_t rd32(const unsigned char *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24); }
static uint16_t rd16(const unsigned char *p) { return (uint16_t) (p[0] | (p[1] << 8)); }

//! Write `n` bytes to `path`, replacing it.  0 on success.
static int write_file(const char *path, const void *data, size_t n)
{
  struct fs_file_t f;
  fs_file_t_init(&f);
  fs_unlink(path);                                  //!< truncate: littlefs keeps a longer old tail otherwise
  int rc = fs_open(&f, path, FS_O_CREATE | FS_O_WRITE);
  if (rc < 0) return rc;
  ssize_t w = fs_write(&f, data, n);
  int rc2 = fs_close(&f);
  return (w < 0) ? (int) w : ((size_t) w != n) ? -EIO : rc2;
}

//! mkdir -p for the directories above `path` ("/lfs/a/b/c.scm" makes /lfs/a and /lfs/a/b).
static void make_parents(char *path)
{
  for (char *s = strchr(path + 5, '/'); s; s = strchr(s + 1, '/')) {
    *s = '\0';
    fs_mkdir(path);                                 //!< -EEXIST is the normal case
    *s = '/';
  }
}

//! Returns the number of files written, 0 when the device already holds this seed, <0 on failure.
extern "C" int ll_zephyr_fs_seed(void)
{
  if (LL_FS_SEED_FILES == 0) return 0;
  char have[40] = {};
  {
    struct fs_file_t f;
    fs_file_t_init(&f);
    if (fs_open(&f, SEED_ID_PATH, FS_O_READ) == 0) {
      ssize_t n = fs_read(&f, have, sizeof(have) - 1);
      fs_close(&f);
      if (n > 0) have[n] = '\0';
    }
  }
  if (strcmp(have, LL_FS_SEED_ID) == 0) return 0;

  printf("fs-seed: writing %d files (seed %s, device had '%s')\n", LL_FS_SEED_FILES, LL_FS_SEED_ID, have);
  const unsigned char *p = ll_fs_seed, *end = ll_fs_seed + ll_fs_seed_len;
  uint32_t count = rd32(p); p += 4;
  int written = 0, failed = 0;
  char path[256];
  for (uint32_t i = 0; i < count && p + 2 <= end; i++) {
    uint16_t plen = rd16(p); p += 2;
    if (p + plen + 4 > end || plen + 6 > sizeof(path)) { failed++; break; }
    memcpy(path, "/lfs/", 5);
    memcpy(path + 5, p, plen); path[5 + plen] = '\0'; p += plen;
    uint32_t size = rd32(p); p += 4;
    if (p + size > end) { failed++; break; }
    make_parents(path);
    int rc = write_file(path, p, size);
    p += size;
    if (rc == 0) written++;
    else { failed++; printf("fs-seed: %s FAILED (%d)\n", path, rc); }
  }
  if (failed == 0) write_file(SEED_ID_PATH, LL_FS_SEED_ID, strlen(LL_FS_SEED_ID));   //!< only a complete seed is recorded
  printf("fs-seed: %d written, %d failed\n", written, failed);
  return failed ? -failed : written;
}

#endif // LL_ZEPHYR
