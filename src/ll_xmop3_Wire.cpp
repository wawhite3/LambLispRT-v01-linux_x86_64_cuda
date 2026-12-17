// Copyright 2026 by Frobenius Norm LLC 2026-05-16
// Free for non-commercial use. Commercial use requires a license.
#include "LambLisp.h"
//! @defgroup xmop3_i2c I2C (Wire)
//! @ingroup xmop3
//! @brief LambLisp I2C (Wire) builtins.
//! @{


#if LL_WIRE

TwoWire *LL_Wire = 0;

/*!
  (Wire.setWireTimeout)
  OR
  (Wire.setWireTimeout timeout reset-on-timeout-flag)
  
  With no parameters, some generally useful (but as yet unknown) values are used.
*/

//! Set Wire timeout; no args = 1000 ms default; (timeout reset-on-timeout-flag) form also accepted.
LL_ARGV_PROC(Wire_mop3_setTimeout)
{
  ME("::Wire_mop3_setTimeout()"); LL_ARGV_ARITY(0, 2);
  if (LL_Wire == 0) LL_Wire = &Wire;
  if (nargs == 0) { LL_Wire->setTimeout(1000); /*LL_Wire->setWireTimeout();*/ }	//default 1000 ms according to arduino docs
  else {
    LL_int32 timeout           = argv[0]->mustbe_int32();
    Bool_t reset_on_timeout = (nargs > 1) && argv[1] != HASHF;
    //LL_Wire->setWireTimeout(timeout, reset_on_timeout);	//platform-dependent
    LL_Wire->setTimeout(timeout);
  }
  return OBJ_UNDEF;
}

//! Assign SDA and SCL pins before calling Wire.begin.
LL_ARGV_PROC(Wire_mop3_setPins)
{ ME("::Wire_mop3_setPins()"); LL_ARGV_ARITY(2, 2);
  if (LL_Wire == 0) LL_Wire = &Wire;
  LL_int32 sda = argv[0]->mustbe_int32();
  LL_int32 scl = argv[1]->mustbe_int32();
  LL_int32 res = LL_Wire->setPins(sda, scl);
  return lamb.mk_integer(res, env_exec);
}

/*!(begin [ addr ])
  If address is provided , it is our slave bus address.
  If no address is provided, then we are the bus controller.
 */
LL_ARGV_PROC(Wire_mop3_begin)
{
  ME("::Wire_mop3_begin()"); LL_ARGV_ARITY(0, 1);
  ll_try {
    if (LL_Wire == 0) LL_Wire = &Wire;
    LL_int32 addr = 0;
    if (nargs > 0) addr = argv[0]->mustbe_int32();
    LL_int32 res = 0;
    if (addr) res = LL_Wire->begin(addr);
    else {
      res = LL_Wire->begin();
      LL_Wire->setTimeout(50);	//esp doc says this is default
    }
    return lamb.mk_bool(res, env_exec);
  }
  ll_catch();
}
/*!
  (Wire.requestFrom addr quantity [ release-bus-after ])
  OR
  (Wire.requestFrom addr quantity)

  If not provided, release-bus-after defaults to #t.
*/
LL_ARGV_PROC(Wire_mop3_requestFrom)
{
  ME("Wire_mop3_requestFrom()"); LL_ARGV_ARITY(2, 3);
  ll_try {
    LL_int32 addr = argv[0]->mustbe_int32();
    LL_int32 qty  = argv[1]->mustbe_int32();
    LL_int32 stop = (nargs < 3) ? true : (argv[2] != HASHF);
    LL_int32 res  = LL_Wire->requestFrom(addr, qty, stop);
    
    return lamb.mk_integer(res, env_exec);
  }
  ll_catch();
}

/*! Set the I2C clock frequency in Hz.  Answers `#t` if the bus accepted the new frequency, `#f` if
    it refused.

    TAKE THE BUS DOWN FIRST.  Changing the clock on a RUNNING bus corrupts it: transactions still
    report success and still return the requested number of bytes, but the data is wrong -- often
    all zeros, which reads as a sensor at rest rather than as an error.  The supported sequence is

        (Wire.end) (Wire.setPins sda scl) (Wire.setClock hz) (Wire.begin 0)

  @internal [B1225] @endinternal */
LL_ARGV_PROC(Wire_mop3_setClock)
{ ME("::Wire_mop3_setClock()"); LL_ARGV_ARITY(1, 1); return lamb.mk_bool(LL_Wire->setClock(argv[0]->coerce_int32()), env_exec); }
//! Begin a transmission to the I2C device at the given address.
LL_ARGV_PROC(Wire_mop3_beginTransmission)
{ ME("::Wire_mop3_beginTransmission()"); LL_ARGV_ARITY(1, 1); LL_Wire->beginTransmission(argv[0]->mustbe_int32()); return OBJ_UNDEF; }
//! Return the number of bytes available to read from the I2C buffer.
LL_ARGV_PROC(Wire_mop3_available)
{ ME("::Wire_mop3_available()"); LL_ARGV_ARITY(0, 0); return lamb.mk_integer(LL_Wire->available(), env_exec); }
//! Read one byte from the I2C receive buffer; returns -1 if none available.
LL_ARGV_PROC(Wire_mop3_read)
{ ME("::Wire_mop3_read()"); LL_ARGV_ARITY(0, 0); return lamb.mk_integer(LL_Wire->read(), env_exec); }
//! Release the Wire bus and free resources; returns #t on success.
LL_ARGV_PROC(Wire_mop3_end)
{ ME("::Wire_mop3_end()"); LL_ARGV_ARITY(0, 0); return lamb.mk_bool(LL_Wire->end(), env_exec); }

/*! FOUR NAMES THIS DRIVER DOES NOT DEFINE, AND WHY.  An unbound name reports a missing capability
    at the call; a procedure that accepts its arguments and returns nothing makes an absent one look
    like a working one, so none of these is registered.

    `getWireTimeoutFlag` and `clearWireTimeoutFlag` do not exist on this platform's I2C library at
    all, and the information is available anyway: `endTransmission` returns a timeout as its own
    result, so a caller that checks it already learns what the flags would have said.

    `onReceive` and `onRequest` are I2C SLAVE callbacks.  The library delivers them from interrupt
    context, and a Scheme procedure cannot be called there -- it allocates, and the collector is not
    reentrant.  Supporting them needs a deferral path from the interrupt to the main loop, which is
    a design rather than a binding, so the names stay unbound until that exists.  @internal [B1226] @endinternal
*/

//! End the current transmission; optional stop arg; returns #f on success or error string.
LL_ARGV_PROC(Wire_mop3_endTransmission)
{
  ME("Wire_mop3_endTransmission()"); LL_ARGV_ARITY(0, 1);
  
  Bool_t stop = true;
  if (nargs > 0) stop = argv[0] != HASHF;
  LL_int32 res = LL_Wire->endTransmission(stop);
  Sexpr_t res_sx = OBJ_UNDEF;
  if (res == 0) res_sx = HASHF;
  else if (res == 1) res_sx = lamb.mk_string(env_exec, "%s xmit overfow", me);
  else if (res == 2) res_sx = lamb.mk_string(env_exec, "%s xmit addr NAK", me);
  else if (res == 3) res_sx = lamb.mk_string(env_exec, "%s xmit data NAK", me);
  else if (res == 4) res_sx = lamb.mk_string(env_exec, "%s other error", me);
  else if (res == 5) res_sx = lamb.mk_string(env_exec, "%s timeout", me);
  // `%s` + `ascii.dec()` for an LL_int32: its C type differs by target, so no `%d` is portable.
  else res_sx = lamb.mk_string(env_exec, "%s unknown error %s", me, ascii.dec(res));
  return res_sx;
}

//! Write a byte, character, string, or bytevector to the I2C transmit buffer; returns bytes written.
LL_ARGV_PROC(Wire_mop3_write)
{
  ME("Wire_mop3_write()"); LL_ARGV_ARITY(0, 1);
  auto wiresend = [](LL_int32 n, uint8_t *buf) { return LL_Wire->write(buf, n); };
  
  LL_int32 ires = 0;
  Sexpr_t val = (nargs > 0) ? argv[0] : NIL;
  LL_int32 typ = val->type();
  
  if (val == NIL) {}
  else if (typ == Cell::T_CHAR) ires = LL_Wire->write(val->as_Char_t() & 0xff);
  else if (typ == Cell::T_INT32)  ires = LL_Wire->write(val->as_int32() & 0xff);
  // Write the string as an explicit (bytes, length) pair: Arduino 3.x TwoWire has no
  // write(const char *) overload, so a bare char* would bind to write(uint8_t).
  else if (val->is_any_str_atom()) {
    Charst_t chars = (Charst_t) val->any_str_get_chars();
    ires = (LL_int32) LL_Wire->write((const uint8_t *) chars, strlen(chars));
  }
  else if (val->is_any_bvec_atom()) {
    LL_int32 nelems;
    ByteVec_t elems;
    val->any_bvec_get_info(nelems, elems);
    ires = LL_Wire->write(elems, nelems);
  }
  return lamb.mk_integer(ires, env_exec);
}
#endif

//Install all Wire symbols in base environment.
//
Sexpr_t Wire_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::Wire_install_mop3()");
  ll_try {
    lamb.log("%s installing Mops\n", me);
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
        static const Lamb::Mop3Def base_procs[] = {
          { Wire_install_mop3, nullptr, "Wire.install-mop3", false },
        };
        const int Nbase_procs = sizeof(base_procs)/sizeof(base_procs[0]);
        lamb.mop3_install(env_target, base_procs, Nbase_procs, env_exec);
#if LL_WIRE
    static const Lamb::Mop3Def wire_procs[] = {
      LL_ARGV_DEF(Wire_mop3_begin, "Wire.begin"),
      LL_ARGV_DEF(Wire_mop3_end, "Wire.end"),
      LL_ARGV_DEF(Wire_mop3_requestFrom, "Wire.requestFrom"),
      LL_ARGV_DEF(Wire_mop3_beginTransmission, "Wire.beginTransmission"),
      LL_ARGV_DEF(Wire_mop3_endTransmission, "Wire.endTransmission"),
      LL_ARGV_DEF(Wire_mop3_write, "Wire.write"),
      LL_ARGV_DEF(Wire_mop3_available, "Wire.available"),
      LL_ARGV_DEF(Wire_mop3_read, "Wire.read"),
      LL_ARGV_DEF(Wire_mop3_setClock, "Wire.setClock"),
      LL_ARGV_DEF(Wire_mop3_setPins, "Wire.setPins"),
      LL_ARGV_DEF(Wire_mop3_setTimeout, "Wire.setTimeout"),
    };
        const int Nwire_procs = sizeof(wire_procs)/sizeof(wire_procs[0]);
        lamb.log("%s defining %d Mops\n", me, Nwire_procs);
        lamb.mop3_install(env_target, wire_procs, Nwire_procs, env_exec);
#endif
    });
    return OBJ_UNDEF;
  }
  ll_catch();
}
//! @}
