// Copyright 2026 by Frobenius Norm LLC 2026-05-16
// Free for non-commercial use. Commercial use requires a license.
#include "LambLisp.h"


#if LL_LCD1602

#include "LCD1602_I2C.h"
//! @defgroup xmop3_lcd1602 LCD1602 Character Display
//! @ingroup xmop3
//! @brief LambLisp LCD1602 Character Display builtins.
//! @{

typedef LCD1602_I2C LCD1602;

LCD1602 *lcd1602 = 0;

//! Initialize the LCD1602 at the given I2C address with cols x rows dimensions.
LL_ARGV_PROC(LCD1602_mop3_begin)
{ ME("::LCD1602_mop3_begin()"); LL_ARGV_ARITY(3, 3);
  LL_int32 addr = argv[0]->mustbe_int32();
  LL_int32 cols = argv[1]->mustbe_int32();
  LL_int32 rows = argv[2]->mustbe_int32();
  
  if (lcd1602) { delete lcd1602;  lcd1602 = 0; }
  lcd1602 = new LCD1602_I2C(addr, cols, rows);
  //lcd1602->begin(cols, rows, LCD_5x8DOTS);
  lcd1602->init();
  lcd1602->backlight();
  lcd1602->setCursor(0, 0);
  return OBJ_UNDEF;
}

//! Clear the LCD display and return cursor to home.
LL_ARGV_PROC(LCD1602_mop3_clear)
{ ME("::LCD1602_mop3_clear()"); LL_ARGV_ARITY(0, 0); lcd1602->clear();   return OBJ_UNDEF; }
//! Move cursor to the home position (0, 0).
LL_ARGV_PROC(LCD1602_mop3_home)
{ ME("::LCD1602_mop3_home()"); LL_ARGV_ARITY(0, 0); lcd1602->home();    return OBJ_UNDEF; }

//! Turn the display on or off; optional arg defaults to #t (on).
LL_ARGV_PROC(LCD1602_mop3_display)
{
  ME("::LCD1602_mop3_display()"); LL_ARGV_ARITY(0, 1);
  Bool_t onoff = true;
  if (nargs > 0) onoff = argv[0] != HASHF;
  if (onoff) lcd1602->display(); else lcd1602->noDisplay();
  return OBJ_UNDEF;
}

//! Show or hide the cursor; optional arg defaults to #t (show).
LL_ARGV_PROC(LCD1602_mop3_cursor)
{
  ME("::LCD1602_mop3_cursor()"); LL_ARGV_ARITY(0, 1);
  Bool_t onoff = true;
  if (nargs > 0) onoff = argv[0] != HASHF;
  if (onoff) lcd1602->cursor(); else lcd1602->noCursor();
  return OBJ_UNDEF;
}

//! Turn backlight on or off; optional arg defaults to #t (on).
LL_ARGV_PROC(LCD1602_mop3_backlight)
{
  ME("::LCD1602_mop3_backlight()"); LL_ARGV_ARITY(0, 1);
  Bool_t onoff = true;
  if (nargs > 0) onoff = argv[0] != HASHF;
  if (onoff) lcd1602->backlight(); else lcd1602->noBacklight();
  return OBJ_UNDEF;
}

//! Write a string at the current cursor position.
LL_ARGV_PROC(LCD1602_mop3_write)
{ ME("::LCD1602_mop3_write()"); LL_ARGV_ARITY(1, 1);
  const char *s = argv[0]->mustbe_any_str_t()->any_str_get_chars();
  lcd1602->print(s);
  return OBJ_UNDEF;
}

//! Move cursor to (0,0) then write a string -- convenience for full-line refresh.
LL_ARGV_PROC(LCD1602_mop3_print)
{ ME("::LCD1602_mop3_print()"); LL_ARGV_ARITY(1, 1);
  const char *s = argv[0]->mustbe_any_str_t()->any_str_get_chars();
  lcd1602->setCursor(0, 0);
  lcd1602->print(s);
  return OBJ_UNDEF;
}

//! Move cursor to column col and row row (zero-based).
LL_ARGV_PROC(LCD1602_mop3_setCursor)
{ ME("::LCD1602_mop3_setCursor()"); LL_ARGV_ARITY(2, 2);
  LL_int32 col = argv[0]->mustbe_int32();
  LL_int32 row = argv[1]->mustbe_int32();
  lcd1602->setCursor(col, row);
  return OBJ_UNDEF;
}

#endif

Sexpr_t LCD1602_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::LCD1602_install_mop3()");
  ll_try {
    lamb.log("%s installing Mops\n", me);
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
        static const Lamb::Mop3Def base_procs[] = {
          { LCD1602_install_mop3, nullptr, "LCD1602-install-mop3", false },
        };
        const int Nbase_procs = sizeof(base_procs)/sizeof(base_procs[0]);
        lamb.mop3_install(env_target, base_procs, Nbase_procs, env_exec);
#if LL_LCD1602
    static const Lamb::Mop3Def lcd_procs[] = {
      LL_ARGV_DEF(LCD1602_mop3_begin, "LCD1602.begin"),
      LL_ARGV_DEF(LCD1602_mop3_clear, "LCD1602.clear"),
      LL_ARGV_DEF(LCD1602_mop3_home, "LCD1602.home"),
      LL_ARGV_DEF(LCD1602_mop3_display, "LCD1602.display"),
      LL_ARGV_DEF(LCD1602_mop3_backlight, "LCD1602.backlight"),
      LL_ARGV_DEF(LCD1602_mop3_cursor, "LCD1602.cursor"),
      LL_ARGV_DEF(LCD1602_mop3_setCursor, "LCD1602.setCursor"),
      LL_ARGV_DEF(LCD1602_mop3_write, "LCD1602.write"),
      LL_ARGV_DEF(LCD1602_mop3_print, "LCD1602.print"),
    };
        const int Nlcd_procs = sizeof(lcd_procs)/sizeof(lcd_procs[0]);
        lamb.log("%s defining %d Mops\n", me, Nlcd_procs);
        lamb.mop3_install(env_target, lcd_procs, Nlcd_procs, env_exec);
#endif
    });
    return NIL;
  }
  ll_catch();
}
//! @}
