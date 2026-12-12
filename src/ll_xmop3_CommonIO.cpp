// Copyright 2026 by Frobenius Norm LLC 2026-05-16
// Free for non-commercial use. Commercial use requires a license.
#include "LambLisp.h"
//! @defgroup xmop3 Hardware & Platform Builtins (xmop3)
//! @brief The C++ `ll_xmop3_*` builtins that expose hardware and platform features to Scheme --
//!        GPIO, buses (I2C/SPI/1-Wire), sensors, displays, LEDs, WiFi, camera, GPU, and platform control.
//! @defgroup xmop3_gpio GPIO & Basic I/O
//! @ingroup xmop3
//! @brief LambLisp GPIO & Basic I/O builtins.
//! @{

#if LL_COMMONIO

#if 0
Ethernet Class

Ethernet.begin()
Ethernet.dnsServerIP()
Ethernet.gatewayIP()
Ethernet.hardwareStatus()
Ethernet.init()
Ethernet.linkStatus()
Ethernet.localIP()
Ethernet.MACAddress()
Ethernet.maintain()
Ethernet.setDnsServerIP()
Ethernet.setGatewayIP()
Ethernet.setLocalIP()
Ethernet.setMACAddress()
Ethernet.setRetransmissionCount()
Ethernet.setRetransmissionTimeout()
Ethernet.setSubnetMask()
Ethernet.subnetMask()

IPAddress Class

IPAddress()

Server Class

Server
EthernetServer()
server.begin()
server.accept()
server.available()
server.write()
server.print()
server.println()

Client Class

Client
EthernetClient()
client.connected()
client.connect()
client.localPort()
client.remoteIP()
client.remotePort()
client.setConnectionTimeout()
client.write()
print()
client.println()
client.available()
client.read()
client.flush()
client.stop()

EthernetUDP Class

EthernetUDP.begin()
EthernetUDP.read()
EthernetUDP.write()
EthernetUDP.beginPacket()
EthernetUDP.endPacket()
EthernetUDP.parsePacket()
EthernetUDP.available()

UDP class

UDP.stop()
UDP.remoteIP()
UDP.remotePort()
      

#endif
//
//Hardware Abstraction Layer
//

//! Read digital pin state; returns #t if HIGH, #f if LOW.
Sexpr_t mop3_cio_digitalRead(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)	{  return lamb.mk_bool(digitalRead(lamb.car_mustbe_int32(sexpr)) != 0, env_exec); }
//! Write digital pin HIGH/LOW.  Level is Scheme-truthy (only #f is LOW) with one pragmatic
//! extension: a NUMERIC ZERO also drives LOW.  So (digitalWrite p #f) and (digitalWrite p 0)
//! both give LOW; (digitalWrite p #t) and (digitalWrite p 1) give HIGH.
Sexpr_t mop3_cio_digitalWrite(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  Sexpr_t res = OBJ_UNDEF;
  mop3_gc_frame({
    Sexpr_t v = lamb.cadr(sexpr);
    bool high = (v != HASHF);                               // Scheme falsiness: only #f is LOW...
    if (v->is_any_int()) {                                  // ...but a numeric 0 is LOW too
      if (v->type() == Cell::T_INT32)      high = (v->as_int32() != 0);
      else if (v->type() == Cell::T_INT64) high = (v->as_int64() != 0);
      // T_BIGNUM is never zero (0 is stored as T_INT32) -> stays HIGH
    }
    else if (v->is_any_real()) {
      high = (v->type() == Cell::T_FLOAT32) ? (v->as_float32() != 0.0f) : (v->as_float64() != 0.0);
    }
    digitalWrite(lamb.car_mustbe_int32(sexpr), high);
    res = OBJ_VOID;
  });
  return res;
}
//! Configure a pin as INPUT, INPUT_PULLUP, or OUTPUT.
Sexpr_t mop3_cio_pinMode(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)		{  pinMode(lamb.car_mustbe_int32(sexpr), lamb.car_mustbe_int32(lamb.cdr(sexpr)));  return OBJ_VOID; }
//! Read analog pin; returns raw ADC integer value.
Sexpr_t mop3_cio_analogRead(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)	{  return lamb.mk_integer(analogRead(lamb.car_mustbe_int32(sexpr)), env_exec); }
//! Write analog PWM value to pin.
Sexpr_t mop3_cio_analogWrite(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)	{  analogWrite(lamb.car_mustbe_int32(sexpr), lamb.car_mustbe_int32(lamb.cdr(sexpr)));  return OBJ_VOID; }
//! Delay execution by the given number of milliseconds.
Sexpr_t mop3_cio_delay_ms(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)		{  delay(lamb.car_mustbe_int32(sexpr));  return HASHT; }
//! Delay execution by the given number of microseconds.
Sexpr_t mop3_cio_delay_us(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)		{  delayMicroseconds(lamb.car_mustbe_int32(sexpr));  return HASHT; }

//! Set the ADC resolution in bits for subsequent `analogRead` calls.
Sexpr_t mop3_cio_analogReadResolution(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)	{  analogReadResolution(lamb.car_mustbe_int32(sexpr));  return OBJ_VOID; }
//! Set the PWM resolution in bits for one pin.  NOTE the pin argument: this platform sets the
//! resolution per pin, so both the pin and the bit count are required -- `(analogWriteResolution
//! pin bits)`, not `(analogWriteResolution bits)`.
Sexpr_t mop3_cio_analogWriteResolution(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)	{  analogWriteResolution(lamb.car_mustbe_int32(sexpr), lamb.car_mustbe_int32(lamb.cdr(sexpr)));  return OBJ_VOID; }
//! Stop tone generation on a pin.
Sexpr_t mop3_cio_noTone(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ noTone(lamb.car_mustbe_int32(sexpr));  return OBJ_VOID; }
//! Time a pulse on a pin in microseconds: `(pulseIn pin state [timeout-us])`.  Waits for the pin
//! to reach `state`, then times how long it holds it.  Answers 0 if no pulse starts within the
//! timeout, which defaults to one second.
Sexpr_t mop3_cio_pulseIn(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  LL_int32 pin   = lamb.car_mustbe_int32(sexpr);
  LL_int32 state = lamb.car_mustbe_int32(lamb.cdr(sexpr));
  Sexpr_t  rest  = lamb.cdr(lamb.cdr(sexpr));
  unsigned long tmo = (rest != NIL) ? (unsigned long) lamb.car_mustbe_int32(rest) : 1000000UL;
  return lamb.mk_integer((LL_int32) pulseIn(pin, state, tmo), env_exec);
}
//! Time a pulse on a pin in microseconds: `(pulseInLong pin state [timeout-us])`.  Waits for the pin
//! to reach `state`, then times how long it holds it.  Answers 0 if no pulse starts within the
//! timeout, which defaults to one second.
//! On ESP32 this is the SAME measurement as `pulseIn`: the Arduino core implements `pulseInLong`
//! by calling `pulseIn`, which polls the pin and times it with the CPU cycle counter.  So it offers
//! no extra accuracy while interrupts fire, and a pulse that is missed or mistimed under interrupt
//! load will be missed or mistimed identically by both.  The name is provided so that a sketch
//! written for a board where the two differ ports without change.
Sexpr_t mop3_cio_pulseInLong(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  LL_int32 pin   = lamb.car_mustbe_int32(sexpr);
  LL_int32 state = lamb.car_mustbe_int32(lamb.cdr(sexpr));
  Sexpr_t  rest  = lamb.cdr(lamb.cdr(sexpr));
  unsigned long tmo = (rest != NIL) ? (unsigned long) lamb.car_mustbe_int32(rest) : 1000000UL;
  return lamb.mk_integer((LL_int32) pulseInLong(pin, state, tmo), env_exec);
}
//! Clock one byte in from a pin, most- or least-significant bit first:
//! `(shiftIn data-pin clock-pin bit-order)`, where bit-order is 1 for MSB first and 0 for LSB.
Sexpr_t mop3_cio_shiftIn(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  LL_int32 dpin = lamb.car_mustbe_int32(sexpr);
  LL_int32 cpin = lamb.car_mustbe_int32(lamb.cdr(sexpr));
  LL_int32 ord  = lamb.car_mustbe_int32(lamb.cdr(lamb.cdr(sexpr)));
  return lamb.mk_integer((LL_int32) shiftIn(dpin, cpin, ord), env_exec);
}
//! Clock one byte out to a pin: `(shiftOut data-pin clock-pin bit-order value)`, where bit-order
//! is 1 for most-significant bit first and 0 for least.
Sexpr_t mop3_cio_shiftOut(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  LL_int32 dpin = lamb.car_mustbe_int32(sexpr);
  LL_int32 cpin = lamb.car_mustbe_int32(lamb.cdr(sexpr));
  LL_int32 ord  = lamb.car_mustbe_int32(lamb.cdr(lamb.cdr(sexpr)));
  LL_int32 val  = lamb.car_mustbe_int32(lamb.cdr(lamb.cdr(lamb.cdr(sexpr))));
  shiftOut(dpin, cpin, ord, val);
  return OBJ_VOID;
}

//! Generate a square wave tone on a pin at the given frequency and optional duration (ms).
Sexpr_t mop3_cio_tone(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  Sexpr_t res = OBJ_UNDEF;
  mop3_gc_frame({
    LL_int32 pin = lamb.car_mustbe_int32(sexpr);
    LL_int32 freq = lamb.car_coerce_int32(lamb.cdr(sexpr));
    if (lamb.cddr(sexpr) == NIL) tone(pin, freq);
    else {
      LL_int32 dur = lamb.car_coerce_int32(lamb.cddr(sexpr));
      tone(pin, freq, dur);
    }
    res = OBJ_UNDEF;
  });
  return res;
}

//! Return a bitmask with only bit n set.
//! Divergence from Arduino: Arduino's bitSet/bitClear/bitWrite are macros that mutate their first
//! argument in place.  Scheme has no integer to mutate, so these RETURN the new value and the
//! caller rebinds it; a sketch ported verbatim must assign the result.
Sexpr_t mop3_cio_bit(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ return lamb.mk_integer(1L << lamb.car_coerce_int32(sexpr), env_exec); }
//! Clear a specific bit in an integer; returns the new value.
Sexpr_t mop3_cio_bitClear(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ LL_int32 v = lamb.car_coerce_int32(sexpr), n = lamb.car_coerce_int32(lamb.cdr(sexpr));  return lamb.mk_integer(v & ~(1L << n), env_exec); }
//! Read a specific bit (0..31) from an integer; returns 0 or 1.
Sexpr_t mop3_cio_bitRead(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ LL_int32 v = lamb.car_coerce_int32(sexpr), n = lamb.car_coerce_int32(lamb.cdr(sexpr));  if (n < 0 || n > 31) throw lamb.mk_syserror("bitRead: bit number %s is outside 0..31", ascii.dec(n));  return lamb.mk_integer((v >> n) & 1, env_exec); }
//! Set a specific bit in an integer; returns the new value.
Sexpr_t mop3_cio_bitSet(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ LL_int32 v = lamb.car_coerce_int32(sexpr), n = lamb.car_coerce_int32(lamb.cdr(sexpr));  return lamb.mk_integer(v | (1L << n), env_exec); }
//! Write a specific bit in an integer (#f or 0 clears it); returns the new value.
Sexpr_t mop3_cio_bitWrite(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ LL_int32 v = lamb.car_coerce_int32(sexpr), n = lamb.car_coerce_int32(lamb.cdr(sexpr));  Sexpr_t b = lamb.caddr(sexpr);  bool hi = (b != HASHF) && !(b->is_any_int() && b->coerce_int32() == 0);  return lamb.mk_integer(hi ? (v | (1L << n)) : (v & ~(1L << n)), env_exec); }
//! Return the high byte of a two-byte integer.
Sexpr_t mop3_cio_highByte(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ return lamb.mk_integer((lamb.car_coerce_int32(sexpr) >> 8) & 0xFF, env_exec); }
//! Return the low byte of a two-byte integer.
Sexpr_t mop3_cio_lowByte(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			{ return lamb.mk_integer(lamb.car_coerce_int32(sexpr) & 0xFF, env_exec); }
/*! FIVE INTERRUPT NAMES THIS DRIVER DOES NOT DEFINE, AND WHY.  An unbound name reports a missing
    capability at the call; a procedure that accepts its arguments and does nothing makes an absent
    one look like a working one, so none of these is registered.

    `attachInterrupt` and `detachInterrupt` would run a Scheme procedure from interrupt context.
    That cannot be done directly: a Scheme call allocates, and the collector is not reentrant, so a
    handler that interrupted one could corrupt the heap.  Supporting them needs a deferral path
    that records the event in the handler and runs the Scheme procedure from the main loop -- a
    design rather than a binding.  `digitalPinToInterrupt` is withheld with them, having no use on
    its own.

    `interrupts` and `noInterrupts` are withheld deliberately rather than pending work.  Disabling
    interrupts from Scheme would let a program hold them off across an allocation or a collector
    quantum, which is exactly what this runtime's timing guarantees depend on being able to do.  A
    critical section belongs in a C++ procedure that owns both of its ends.  @internal [B1226] @endinternal
*/

#endif

Sexpr_t CommonIO_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::CommonIO_install_mop3()");

  ll_try {
    lamb.log("%s installing Mops\n", me);
    // Kept outside the gc_frame below: a `#define` inside a frame body never takes effect. [P275]
#if LL_COMMONIO
    static const struct { int val; const char *name; }
      INT_constants[] = {

#define _make_intbinding_(_sym_) { _sym_, #_sym_ }
      _make_intbinding_(HIGH),
      _make_intbinding_(LOW),
      _make_intbinding_(INPUT),
      _make_intbinding_(INPUT_PULLUP),
      _make_intbinding_(OUTPUT)
#undef _make_intbinding_

    };
#endif
    // `env_target` is held across allocations in all three loops, so it is rooted for their span. [P275]
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr);
        static const struct { Lamb::Mop3st_t func; const char *name; bool syntax; } base_procs[] = {
          { CommonIO_install_mop3, "CommonIO-install-mop3", false },
        };
        const int Nbase_procs = sizeof(base_procs)/sizeof(base_procs[0]);
        for (int i = 0; i < Nbase_procs; i++) {
          const auto &p = base_procs[i];
          mop3_gc_frame({
              mop3_gcroot_Sexpr_t(proc, lamb.mk_Mop3_procst_t(p.func, env_exec));
              Sexpr_t sym = lamb.mk_symbol(p.name, env_exec);
              lamb.dict_bind_bang(env_target, sym, proc, env_exec);
          });
        }
#if LL_COMMONIO
        static const struct { Lamb::Mop3st_t func; const char *name; bool syntax; } cio_procs[] = {
          { mop3_cio_digitalRead,              "digitalRead",              false },
          { mop3_cio_digitalWrite,             "digitalWrite",             false },
          { mop3_cio_pinMode,                  "pinMode",                  false },
          { mop3_cio_analogRead,               "analogRead",               false },
          { mop3_cio_analogReadResolution,     "analogReadResolution",     false },
          { mop3_cio_analogWrite,              "analogWrite",              false },
          { mop3_cio_analogWriteResolution,    "analogWriteResolution",    false },
          { mop3_cio_noTone,                   "noTone",                   false },
          { mop3_cio_pulseIn,                  "pulseIn",                  false },
          { mop3_cio_pulseInLong,              "pulseInLong",              false },
          { mop3_cio_shiftIn,                  "shiftIn",                  false },
          { mop3_cio_shiftOut,                 "shiftOut",                 false },
          { mop3_cio_tone,                     "tone",                     false },
          { mop3_cio_delay_ms,                 "delay_ms",                 false },
          { mop3_cio_delay_us,                 "delay_us",                 false },
          { mop3_cio_bit,                      "bit",                      false },
          { mop3_cio_bitClear,                 "bitClear",                 false },
          { mop3_cio_bitRead,                  "bitRead",                  false },
          { mop3_cio_bitSet,                   "bitSet",                   false },
          { mop3_cio_bitWrite,                 "bitWrite",                 false },
          { mop3_cio_highByte,                 "highByte",                 false },
          { mop3_cio_lowByte,                  "lowByte",                  false },
        };
        const int Ncio_procs = sizeof(cio_procs)/sizeof(cio_procs[0]);
        lamb.log("%s defining %d Mops\n", me, Ncio_procs);
        for (int i = 0; i < Ncio_procs; i++) {
          const auto &p = cio_procs[i];
          mop3_gc_frame({
              mop3_gcroot_Sexpr_t(proc, lamb.mk_Mop3_procst_t(p.func, env_exec));
              Sexpr_t sym = lamb.mk_symbol(p.name, env_exec);
              lamb.dict_bind_bang(env_target, sym, proc, env_exec);
          });
        }
#endif

#if LL_COMMONIO
        const LL_int32 Nconst = sizeof(INT_constants)/sizeof(INT_constants[0]);
        //! `%s` + `ascii.dec()`, never `%d`, for an LL_int32 -- `int32_t` is `long` on the
        //! xtensa toolchain and `int` on x86-64, so a fixed specifier is UB on one of them.
        lamb.log("%s defining %s constants\n", me, ascii.dec(Nconst));
        // Nothing to root: `sym` is mk_integer's env_exec argument, and `val` is consumed at once. [P275]
        for (int i=0; i<Nconst; i++) {
          auto p = INT_constants[i];
          Sexpr_t sym = lamb.mk_symbol(p.name, NIL);
          Sexpr_t val = lamb.mk_integer(p.val, sym);
          lamb.dict_bind_bang(env_target, sym, val, env_exec);
        }
#endif
    });
    
    return NIL;
  }
  
  ll_catch();
}
//! @}
