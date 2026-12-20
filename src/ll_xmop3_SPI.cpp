// Copyright 2026 by Frobenius Norm LLC 2026-06-30
// Free for non-commercial use. Commercial use requires a license.
//
// P133 Tier 1 (7.1): SPI bus binding (hardware xmop3).
// Wraps the Arduino SPI / SPIClass API, mirroring the shape of ll_xmop3_Wire.cpp.
// CS (chip-select) is deliberately NOT owned by the bus -- the caller drives CS
// with digitalWrite (CommonIO), as adafruit_bus_device.SPIDevice does.
//
//   (SPI.begin sck miso mosi)             ;; bind HW SPI pins (or defaults if all -1)
//   (SPI.beginTransaction clock-hz mode)  ;; mode 0..3; sets clock/polarity/phase
//   (SPI.endTransaction)
//   (SPI.transfer byte)            -> byte ;; full-duplex single byte
//   (SPI.transfer-bytevector! bv)         ;; in-place full-duplex block transfer
//   (SPI.write-bytevector bv)             ;; write-only (MOSI), discard MISO
//
// On the linux host (LL_SPI undefined) every proc is a compile-clean no-op so the
// symbols remain bound for load/smoke tests.
//
#include "LambLisp.h"

#if LL_SPI
#include <SPI.h>
//! @defgroup xmop3_spi SPI Bus
//! @ingroup xmop3
//! @brief LambLisp SPI Bus builtins.
//! @{

static bool spi_begun = false;
#endif


//! (SPI.begin [sck miso mosi]) -- start the HW SPI peripheral on the given pins (or defaults).
LL_ARGV_PROC(SPI_mop3_begin)
{
  ME("::SPI_mop3_begin()"); LL_ARGV_ARITY(0, 3);
  if (nargs != 0 && nargs != 3)
    throw lamb.mk_syserror("%s wants 0 or 3 arguments, got %s", me, AC().dec((LL_int32) nargs));
  ll_try {
#if LL_SPI
    if (nargs == 0) {
      SPI.begin();
    }
    else {
      LL_int32 sck  = argv[0]->mustbe_int32();
      LL_int32 miso = argv[1]->mustbe_int32();
      LL_int32 mosi = argv[2]->mustbe_int32();
      SPI.begin(sck, miso, mosi, -1);   // ss = -1: caller manages CS
    }
    spi_begun = true;
#endif
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! (SPI.beginTransaction clock-hz [mode]) -- open a transaction; mode 0..3 (default 0).
LL_ARGV_PROC(SPI_mop3_beginTransaction)
{
  ME("::SPI_mop3_beginTransaction()"); LL_ARGV_ARITY(1, 2);
  ll_try {
#if LL_SPI
    LL_int32 clock = argv[0]->coerce_int32();
    LL_int32 mode  = (nargs > 1) ? argv[1]->coerce_int32() : 0;
    uint8_t dmode;
    switch (mode & 3) {
      case 1:  dmode = SPI_MODE1; break;
      case 2:  dmode = SPI_MODE2; break;
      case 3:  dmode = SPI_MODE3; break;
      default: dmode = SPI_MODE0; break;
    }
    SPI.beginTransaction(SPISettings((uint32_t) clock, MSBFIRST, dmode));
#endif
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! (SPI.endTransaction) -- close the current transaction.
LL_ARGV_PROC(SPI_mop3_endTransaction)
{ ME("::SPI_mop3_endTransaction()"); LL_ARGV_ARITY(0, 0);
#if LL_SPI
  SPI.endTransaction();
#endif
  return OBJ_UNDEF;
}

//! (SPI.transfer byte) -> byte -- full-duplex single-byte exchange.
LL_ARGV_PROC(SPI_mop3_transfer)
{
  ME("::SPI_mop3_transfer()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    LL_int32 out = argv[0]->coerce_int32() & 0xff;
#if LL_SPI
    LL_int32 in = SPI.transfer((uint8_t) out);
    return lamb.mk_integer(in, env_exec);
#else
    return lamb.mk_integer(0, env_exec);
#endif
  }
  ll_catch();
}

//! (SPI.transfer-bytevector! bv) -- in-place full-duplex block transfer; returns bv.
LL_ARGV_PROC(SPI_mop3_transfer_bytevector)
{
  ME("::SPI_mop3_transfer-bytevector!()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t bv = argv[0];
    if (!bv->is_any_bvec_atom()) throw NIL->mk_error("%s: expected bytevector", me);
    LL_int32 nelems; ByteVec_t elems;
    bv->any_bvec_get_info(nelems, elems);
#if LL_SPI
    SPI.transfer(elems, (size_t) nelems);   // reads & writes in place
#endif
    return bv;
  }
  ll_catch();
}

//! (SPI.write-bytevector bv) -- write-only (MOSI), MISO discarded; returns byte count.
LL_ARGV_PROC(SPI_mop3_write_bytevector)
{
  ME("::SPI_mop3_write-bytevector()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t bv = argv[0];
    if (!bv->is_any_bvec_atom()) throw NIL->mk_error("%s: expected bytevector", me);
    LL_int32 nelems; ByteVec_t elems;
    bv->any_bvec_get_info(nelems, elems);
#if LL_SPI
    for (LL_int32 i = 0; i < nelems; i++) SPI.transfer(elems[i]);
#endif
    return lamb.mk_integer(nelems, env_exec);
  }
  ll_catch();
}

//! (SPI.end) -- release the SPI peripheral.
LL_ARGV_PROC(SPI_mop3_end)
{ ME("::SPI_mop3_end()"); LL_ARGV_ARITY(0, 0);
#if LL_SPI
  if (spi_begun) { SPI.end(); spi_begun = false; }
#endif
  return OBJ_UNDEF;
}

//! Install all SPI symbols in base environment.
Sexpr_t SPI_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::SPI_install_mop3()");
  ll_try {
    lamb.log("%s installing Mops\n", me);
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
        static const Lamb::Mop3Def spi_procs[] = {
          { SPI_install_mop3, nullptr, "SPI.install-mop3", false },
          LL_ARGV_DEF(SPI_mop3_begin, "SPI.begin"),
          LL_ARGV_DEF(SPI_mop3_end, "SPI.end"),
          LL_ARGV_DEF(SPI_mop3_beginTransaction, "SPI.beginTransaction"),
          LL_ARGV_DEF(SPI_mop3_endTransaction, "SPI.endTransaction"),
          LL_ARGV_DEF(SPI_mop3_transfer, "SPI.transfer"),
          LL_ARGV_DEF(SPI_mop3_transfer_bytevector, "SPI.transfer-bytevector!"),
          LL_ARGV_DEF(SPI_mop3_write_bytevector, "SPI.write-bytevector"),
        };
        const int Nspi_procs = sizeof(spi_procs)/sizeof(spi_procs[0]);
        lamb.log("%s defining %d Mops\n", me, Nspi_procs);
        lamb.mop3_install(env_target, spi_procs, Nspi_procs, env_exec);
    });
    return OBJ_UNDEF;
  }
  ll_catch();
}
//! @}
