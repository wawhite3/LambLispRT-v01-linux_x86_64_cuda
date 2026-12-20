// Copyright 2026 by Frobenius Norm LLC 2026-05-16
// Free for non-commercial use. Commercial use requires a license.
#include "LambLisp.h"


#if LL_WS2812

#include "WS2812_ESP32.h"
//! @defgroup xmop3_ws2812 WS2812 / NeoPixel LEDs
//! @ingroup xmop3
//! @brief LambLisp WS2812 / NeoPixel LEDs builtins.
//! @{

//! Write a single NeoPixel directly: (neopixelWrite pin r g b).
LL_MOP3_ARGV(neopixelWrite)
{
  ME("::mop3_neopixelWrite()"); LL_ARGV_ARITY(4, 4);
  ll_try {
    LL_int32 args[4];
    for (int i=0; i<4; i++) args[i] = argv[i]->mustbe_int32();
    neopixelWrite(args[0], args[1], args[2], args[3]);
    return OBJ_VOID;
  }
  ll_catch();
}

WS2812 *ws2812 = 0;

//! Initialize WS2812 strip: (WS2812.begin num-leds pin channel led-type).
LL_ARGV_PROC(WS2812_mop3_begin)
{ ME("::WS2812_mop3_begin()"); LL_ARGV_ARITY(4, 4);
  if (ws2812) { delete ws2812;  ws2812 = 0; }
  ws2812 = new WS2812(argv[0]->mustbe_int32(),			//number of LEDs
		      argv[1]->mustbe_int32(),			//LED pin
		      argv[2]->mustbe_int32(),			//LED channel
		      (LED_TYPE) argv[3]->mustbe_int32()	//LED type
		      );
  LL_int32 success = ws2812->begin();
  return lamb.mk_integer(success, env_exec);
}

//! Set global brightness scale (0--255) applied to all subsequent show() calls.
LL_ARGV_PROC(WS2812_mop3_setBrightness)
{ ME("::WS2812_mop3_setBrightness()"); LL_ARGV_ARITY(1, 1);
  LL_int32 brightness = argv[0]->coerce_int32();
  ws2812->setBrightness(brightness);
  return OBJ_UNDEF;
}

//! Set LED color data: (WS2812.setLedColorData index rgb) or (... index r g b).
LL_ARGV_PROC(WS2812_mop3_setLedColorData)
{
  ME("::WS2812_mop3_setLedColorData()"); LL_ARGV_ARITY(2, 4);
  if (nargs == 3)
    throw lamb.mk_syserror("%s wants 2 or 4 arguments, got %s", me, AC().dec((LL_int32) nargs));
  LL_int32 index = argv[0]->coerce_int32();
  LL_int32 val   = argv[1]->coerce_int32();

  LL_int32 ires = -1;
  if (nargs == 2) ires = ws2812->setLedColorData(index, val);
  else {
    LL_int32 r = val;
    LL_int32 g = argv[2]->coerce_int32();
    LL_int32 b = argv[3]->coerce_int32();
    ires = ws2812->setLedColorData(index, r, g, b);
  }
  return lamb.mk_integer(ires, env_exec);
}

//! Map a wheel position (0--255) to an RGB packed integer cycling through the color wheel.
LL_ARGV_PROC(WS2812_mop3_Wheel)
{ ME("::WS2812_mop3_Wheel()"); LL_ARGV_ARITY(1, 1);
  LL_int32 wh   = argv[0]->mustbe_int32();
  LL_int32 ires = ws2812->Wheel(wh);
  return lamb.mk_integer(ires, env_exec);
}

//! Push the color buffer to the physical LED strip; returns 0 on success.
LL_ARGV_PROC(WS2812_mop3_show)
{ ME("::WS2812_mop3_show()"); LL_ARGV_ARITY(0, 0);
  return lamb.mk_integer(ws2812->show(), env_exec);
}

#endif

Sexpr_t WS2812_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::WS2812_install_mop3()");
  ll_try {
    lamb.log("%s installing Mops\n", me);
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
        static const Lamb::Mop3Def base_procs[] = {
          { WS2812_install_mop3, nullptr, "WS2812-install-mop3", false },
        };
        const int Nbase_procs = sizeof(base_procs)/sizeof(base_procs[0]);
        lamb.mop3_install(env_target, base_procs, Nbase_procs, env_exec);
#if LL_WS2812
    static const Lamb::Mop3Def ws_procs[] = {
      LL_ARGV_DEF(WS2812_mop3_begin, "WS2812.begin"),
      LL_ARGV_DEF(WS2812_mop3_setBrightness, "WS2812.setBrightness"),
      LL_ARGV_DEF(WS2812_mop3_Wheel, "WS2812.Wheel"),
      LL_ARGV_DEF(WS2812_mop3_setLedColorData, "WS2812.setLedColorData"),
      LL_ARGV_DEF(WS2812_mop3_show, "WS2812.show"),
      LL_MOP3_DEF(neopixelWrite, "neopixelWrite"),
    };
        const int Nws_procs = sizeof(ws_procs)/sizeof(ws_procs[0]);
        lamb.log("%s defining %d Mops\n", me, Nws_procs);
        lamb.mop3_install(env_target, ws_procs, Nws_procs, env_exec);
#endif
    });
    return NIL;
  }
  ll_catch();
}
//! @}
