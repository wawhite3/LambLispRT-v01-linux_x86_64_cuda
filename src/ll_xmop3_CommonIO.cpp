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
LL_MOP3_ARGV(cio_digitalRead)
{ ME("::mop3_cio_digitalRead()"); LL_ARGV_ARITY(1, 1);  return lamb.mk_bool(digitalRead(argv[0]->mustbe_int32()) != 0, env_exec); }
//! Write digital pin HIGH/LOW.  Level is Scheme-truthy (only #f is LOW) with one pragmatic
//! extension: a NUMERIC ZERO also drives LOW.  So (digitalWrite p #f) and (digitalWrite p 0)
//! both give LOW; (digitalWrite p #t) and (digitalWrite p 1) give HIGH.
LL_MOP3_ARGV(cio_digitalWrite)
{ ME("::mop3_cio_digitalWrite()"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_UNDEF;
  mop3_gc_frame({
    Sexpr_t v = argv[1];
    bool high = (v != HASHF);                               // Scheme falsiness: only #f is LOW...
    if (v->is_any_int()) {                                  // ...but a numeric 0 is LOW too
      if (v->type() == Cell::T_INT32)      high = (v->as_int32() != 0);
      else if (v->type() == Cell::T_INT64) high = (v->as_int64() != 0);
      // T_BIGNUM is never zero (0 is stored as T_INT32) -> stays HIGH
    }
    else if (v->is_any_real()) {
      high = (v->type() == Cell::T_FLOAT32) ? (v->as_float32() != 0.0f) : (v->as_float64() != 0.0);
    }
    digitalWrite(argv[0]->mustbe_int32(), high);
    res = OBJ_VOID;
  });
  return res;
}
//! Configure a pin as INPUT, INPUT_PULLUP, or OUTPUT.
LL_MOP3_ARGV(cio_pinMode)
{ ME("::mop3_cio_pinMode()"); LL_ARGV_ARITY(2, 2);  pinMode(argv[0]->mustbe_int32(), argv[1]->mustbe_int32());  return OBJ_VOID; }
//! Read analog pin; returns raw ADC integer value.
LL_MOP3_ARGV(cio_analogRead)
{ ME("::mop3_cio_analogRead()"); LL_ARGV_ARITY(1, 1);  return lamb.mk_integer(analogRead(argv[0]->mustbe_int32()), env_exec); }
//! Write analog PWM value to pin.
LL_MOP3_ARGV(cio_analogWrite)
{ ME("::mop3_cio_analogWrite()"); LL_ARGV_ARITY(2, 2);  analogWrite(argv[0]->mustbe_int32(), argv[1]->mustbe_int32());  return OBJ_VOID; }
//! Delay execution by the given number of milliseconds.
LL_MOP3_ARGV(cio_delay_ms)
{ ME("::mop3_cio_delay_ms()"); LL_ARGV_ARITY(1, 1);  delay(argv[0]->mustbe_int32());  return HASHT; }
//! Delay execution by the given number of microseconds.
LL_MOP3_ARGV(cio_delay_us)
{ ME("::mop3_cio_delay_us()"); LL_ARGV_ARITY(1, 1);  delayMicroseconds(argv[0]->mustbe_int32());  return HASHT; }

//! Set the ADC resolution in bits for subsequent `analogRead` calls.
LL_MOP3_ARGV(cio_analogReadResolution)
{ ME("::mop3_cio_analogReadResolution()"); LL_ARGV_ARITY(1, 1);  analogReadResolution(argv[0]->mustbe_int32());  return OBJ_VOID; }
//! Set the PWM resolution in bits for one pin.  NOTE the pin argument: this platform sets the
//! resolution per pin, so both the pin and the bit count are required -- `(analogWriteResolution
//! pin bits)`, not `(analogWriteResolution bits)`.
LL_MOP3_ARGV(cio_analogWriteResolution)
{ ME("::mop3_cio_analogWriteResolution()"); LL_ARGV_ARITY(2, 2);  analogWriteResolution(argv[0]->mustbe_int32(), argv[1]->mustbe_int32());  return OBJ_VOID; }
//! Stop tone generation on a pin.
LL_MOP3_ARGV(cio_noTone)
{ ME("::mop3_cio_noTone()"); LL_ARGV_ARITY(1, 1); noTone(argv[0]->mustbe_int32());  return OBJ_VOID; }
//! Time a pulse on a pin in microseconds: `(pulseIn pin state [timeout-us])`.  Waits for the pin
//! to reach `state`, then times how long it holds it.  Answers 0 if no pulse starts within the
//! timeout, which defaults to one second.
LL_MOP3_ARGV(cio_pulseIn)
{ ME("::mop3_cio_pulseIn()"); LL_ARGV_ARITY(2, 3);
  LL_int32 pin   = argv[0]->mustbe_int32();
  LL_int32 state = argv[1]->mustbe_int32();
  unsigned long tmo = (nargs > 2) ? (unsigned long) argv[2]->mustbe_int32() : 1000000UL;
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
LL_MOP3_ARGV(cio_pulseInLong)
{ ME("::mop3_cio_pulseInLong()"); LL_ARGV_ARITY(2, 3);
  LL_int32 pin   = argv[0]->mustbe_int32();
  LL_int32 state = argv[1]->mustbe_int32();
  unsigned long tmo = (nargs > 2) ? (unsigned long) argv[2]->mustbe_int32() : 1000000UL;
  return lamb.mk_integer((LL_int32) pulseInLong(pin, state, tmo), env_exec);
}
//! Clock one byte in from a pin, most- or least-significant bit first:
//! `(shiftIn data-pin clock-pin bit-order)`, where bit-order is 1 for MSB first and 0 for LSB.
LL_MOP3_ARGV(cio_shiftIn)
{ ME("::mop3_cio_shiftIn()"); LL_ARGV_ARITY(3, 3);
  LL_int32 dpin = argv[0]->mustbe_int32();
  LL_int32 cpin = argv[1]->mustbe_int32();
  LL_int32 ord  = argv[2]->mustbe_int32();
  return lamb.mk_integer((LL_int32) shiftIn(dpin, cpin, ord), env_exec);
}
//! Clock one byte out to a pin: `(shiftOut data-pin clock-pin bit-order value)`, where bit-order
//! is 1 for most-significant bit first and 0 for least.
LL_MOP3_ARGV(cio_shiftOut)
{ ME("::mop3_cio_shiftOut()"); LL_ARGV_ARITY(4, 4);
  LL_int32 dpin = argv[0]->mustbe_int32();
  LL_int32 cpin = argv[1]->mustbe_int32();
  LL_int32 ord  = argv[2]->mustbe_int32();
  LL_int32 val  = argv[3]->mustbe_int32();
  shiftOut(dpin, cpin, ord, val);
  return OBJ_VOID;
}

//! Generate a square wave tone on a pin at the given frequency and optional duration (ms).
LL_MOP3_ARGV(cio_tone)
{
  ME("::mop3_cio_tone()"); LL_ARGV_ARITY(2, 3);
  LL_int32 pin = argv[0]->mustbe_int32();
  LL_int32 freq = argv[1]->coerce_int32();
  if (nargs < 3) tone(pin, freq);
  else           tone(pin, freq, argv[2]->coerce_int32());
  return OBJ_UNDEF;
}

//! Return a bitmask with only bit n set.
//! Divergence from Arduino: Arduino's bitSet/bitClear/bitWrite are macros that mutate their first
//! argument in place.  Scheme has no integer to mutate, so these RETURN the new value and the
//! caller rebinds it; a sketch ported verbatim must assign the result.
LL_MOP3_ARGV(cio_bit)
{ ME("::mop3_cio_bit()"); LL_ARGV_ARITY(1, 1); return lamb.mk_integer(1L << argv[0]->coerce_int32(), env_exec); }
//! Clear a specific bit in an integer; returns the new value.
LL_MOP3_ARGV(cio_bitClear)
{ ME("::mop3_cio_bitClear()"); LL_ARGV_ARITY(2, 2); LL_int32 v = argv[0]->coerce_int32(), n = argv[1]->coerce_int32();  return lamb.mk_integer(v & ~(1L << n), env_exec); }
//! Read a specific bit (0..31) from an integer; returns 0 or 1.
LL_MOP3_ARGV(cio_bitRead)
{ ME("::mop3_cio_bitRead()"); LL_ARGV_ARITY(2, 2); LL_int32 v = argv[0]->coerce_int32(), n = argv[1]->coerce_int32();  if (n < 0 || n > 31) throw lamb.mk_syserror("bitRead: bit number %s is outside 0..31", ascii.dec(n));  return lamb.mk_integer((v >> n) & 1, env_exec); }
//! Set a specific bit in an integer; returns the new value.
LL_MOP3_ARGV(cio_bitSet)
{ ME("::mop3_cio_bitSet()"); LL_ARGV_ARITY(2, 2); LL_int32 v = argv[0]->coerce_int32(), n = argv[1]->coerce_int32();  return lamb.mk_integer(v | (1L << n), env_exec); }
//! Write a specific bit in an integer (#f or 0 clears it); returns the new value.
LL_MOP3_ARGV(cio_bitWrite)
{ ME("::mop3_cio_bitWrite()"); LL_ARGV_ARITY(3, 3); LL_int32 v = argv[0]->coerce_int32(), n = argv[1]->coerce_int32();  Sexpr_t b = argv[2];  bool hi = (b != HASHF) && !(b->is_any_int() && b->coerce_int32() == 0);  return lamb.mk_integer(hi ? (v | (1L << n)) : (v & ~(1L << n)), env_exec); }
//! Return the high byte of a two-byte integer.
LL_MOP3_ARGV(cio_highByte)
{ ME("::mop3_cio_highByte()"); LL_ARGV_ARITY(1, 1); return lamb.mk_integer((argv[0]->coerce_int32() >> 8) & 0xFF, env_exec); }
//! Return the low byte of a two-byte integer.
LL_MOP3_ARGV(cio_lowByte)
{ ME("::mop3_cio_lowByte()"); LL_ARGV_ARITY(1, 1); return lamb.mk_integer(argv[0]->coerce_int32() & 0xFF, env_exec); }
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
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
        rootstack.push(env_target);
        static const Lamb::Mop3Def base_procs[] = {
          { CommonIO_install_mop3, nullptr, "CommonIO-install-mop3", false },
        };
        lamb.mop3_install(env_target, base_procs, sizeof(base_procs)/sizeof(base_procs[0]), env_exec);
#if LL_COMMONIO
        static const Lamb::Mop3Def cio_procs[] = {
          LL_MOP3_DEF(cio_digitalRead,           "digitalRead"),
          LL_MOP3_DEF(cio_digitalWrite,          "digitalWrite"),
          LL_MOP3_DEF(cio_pinMode,               "pinMode"),
          LL_MOP3_DEF(cio_analogRead,            "analogRead"),
          LL_MOP3_DEF(cio_analogReadResolution,  "analogReadResolution"),
          LL_MOP3_DEF(cio_analogWrite,           "analogWrite"),
          LL_MOP3_DEF(cio_analogWriteResolution, "analogWriteResolution"),
          LL_MOP3_DEF(cio_noTone,                "noTone"),
          LL_MOP3_DEF(cio_pulseIn,               "pulseIn"),
          LL_MOP3_DEF(cio_pulseInLong,           "pulseInLong"),
          LL_MOP3_DEF(cio_shiftIn,               "shiftIn"),
          LL_MOP3_DEF(cio_shiftOut,              "shiftOut"),
          LL_MOP3_DEF(cio_tone,                  "tone"),
          LL_MOP3_DEF(cio_delay_ms,              "delay_ms"),
          LL_MOP3_DEF(cio_delay_us,              "delay_us"),
          LL_MOP3_DEF(cio_bit,                   "bit"),
          LL_MOP3_DEF(cio_bitClear,              "bitClear"),
          LL_MOP3_DEF(cio_bitRead,               "bitRead"),
          LL_MOP3_DEF(cio_bitSet,                "bitSet"),
          LL_MOP3_DEF(cio_bitWrite,              "bitWrite"),
          LL_MOP3_DEF(cio_highByte,              "highByte"),
          LL_MOP3_DEF(cio_lowByte,               "lowByte"),
        };
        const int Ncio_procs = sizeof(cio_procs)/sizeof(cio_procs[0]);
        lamb.log("%s defining %d Mops\n", me, Ncio_procs);
        lamb.mop3_install(env_target, cio_procs, Ncio_procs, env_exec);
#endif

#if LL_COMMONIO
        const LL_int32 Nconst = sizeof(INT_constants)/sizeof(INT_constants[0]);
        //! `%s` + `ascii.dec()`, never `%d`, for an LL_int32 -- `int32_t` is `long` on the
        //! xtensa toolchain and `int` on x86-64, so a fixed specifier is UB on one of them.
        lamb.log("%s defining %s constants\n", me, ascii.dec(Nconst));
        for (int i=0; i<Nconst; i++) {
          auto p = INT_constants[i];
          Sexpr_t sym = lamb.mk_symbol(p.name, env_exec);
          Sexpr_t val = lamb.mk_integer(p.val, env_exec);
          lamb.dict_bind_bang(env_target, sym, val, env_exec);
        }
#endif
    });
    
    return NIL;
  }
  
  ll_catch();
}
//! @}
