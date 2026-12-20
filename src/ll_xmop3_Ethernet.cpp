// Copyright 2026 by Frobenius Norm LLC 2026-12-16 18:20:00
// Free for non-commercial use. Commercial use requires a license.
#include "LambLisp.h"
//! @defgroup xmop3_ethernet Ethernet
//! @ingroup xmop3
//! @brief Wired Ethernet through a W5500 chip on SPI.
//!
//! Once `(Ethernet.begin ...)` has obtained an address, every network operation -- TCP and UDP
//! ports, TLS, the network REPL -- works over the cable exactly as it does over WiFi.  When both are
//! up, outgoing traffic uses the cable.  `(net-up?)` asks about either.
//! @{

#if LL_ETHERNET
#include <ETH.h>

//! Is there a wired link with an address?
bool ll_eth_is_up() { return ETH.hasIP() && (((uint32_t) ETH.localIP()) != 0); }

static bool ll_wifi_has_ip()
{
#if LL_WIFI
  return (WiFi.status() == WL_CONNECTED) && (((uint32_t) WiFi.localIP()) != 0);
#else
  return false;
#endif
}

//! (Ethernet.begin cs int rst sclk miso mosi) -> #t if the chip answered.  Returns without waiting
//! for a link or an address: poll `(Ethernet.isConnected)`.  INT -1 polls the chip every 10 ms.
LL_ARGV_PROC(Ethernet_mop3_begin)
{
  ME("::Ethernet_mop3_begin()"); LL_ARGV_ARITY(6, 6);
  ll_try {
    int pin[6];
    for (int i = 0; i < 6; i++) pin[i] = (int) argv[i]->mustbe_int32();
    bool ok = ETH.begin(ETH_PHY_W5500, 1, pin[0], pin[1], pin[2], SPI2_HOST, pin[3], pin[4], pin[5]);
    //! The default route goes to the interface with the highest priority; WiFi's is 100.
    if (ok) ETH.setRoutePrio(110);
    return lamb.mk_bool(ok, env_exec);
  }
  ll_catch();
}

//! (Ethernet.config ip gateway subnet [dns]) -> #t.  Strings; call it after `Ethernet.begin` for a
//! fixed address in place of DHCP.
LL_ARGV_PROC(Ethernet_mop3_config)
{
  ME("::Ethernet_mop3_config()"); LL_ARGV_ARITY(3, 4);
  ll_try {
    IPAddress a[4];
    for (int i = 0; i < nargs; i++)
      if (!a[i].fromString(argv[i]->mustbe_any_str_t()->any_str_get_chars()))
        throw lamb.mk_error(env_exec, NIL, "%s not an IP address: argument %s", me, AC().dec((LL_int32) (i + 1)));
    return lamb.mk_bool(ETH.config(a[0], a[1], a[2], a[3]), env_exec);
  }
  ll_catch();
}

//! (Ethernet.end) stops the interface and releases its pins.
LL_ARGV_PROC(Ethernet_mop3_end)
{ ME("::Ethernet_mop3_end()"); LL_ARGV_ARITY(0, 0); ETH.end(); return HASHT; }

//! (Ethernet.linkUp) -> #t when a cable is connected to a live port, with or without an address.
LL_ARGV_PROC(Ethernet_mop3_linkUp)
{ ME("::Ethernet_mop3_linkUp()"); LL_ARGV_ARITY(0, 0); return lamb.mk_bool(ETH.linkUp(), env_exec); }

//! (Ethernet.isConnected) -> #t when the link is up and has an address.
LL_ARGV_PROC(Ethernet_mop3_isConnected)
{ ME("::Ethernet_mop3_isConnected()"); LL_ARGV_ARITY(0, 0); return lamb.mk_bool(ll_eth_is_up(), env_exec); }

//! (Ethernet.localIP) -> the address as a string, "0.0.0.0" when there is none.
LL_ARGV_PROC(Ethernet_mop3_localIP)
{ ME("::Ethernet_mop3_localIP()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, "%s", ETH.localIP().toString().c_str()); }

//! (Ethernet.macAddress) -> the interface's hardware address as a string.
LL_ARGV_PROC(Ethernet_mop3_macAddress)
{ ME("::Ethernet_mop3_macAddress()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, "%s", ETH.macAddress().c_str()); }

//! (Ethernet.linkSpeed) -> 10 or 100, in Mbit/s.
LL_ARGV_PROC(Ethernet_mop3_linkSpeed)
{ ME("::Ethernet_mop3_linkSpeed()"); LL_ARGV_ARITY(0, 0); return lamb.mk_integer((LL_int32) ETH.linkSpeed(), env_exec); }

//! (net-up?) -> #t when the board has an address on any interface, wired or wireless.
LL_ARGV_PROC(Ethernet_mop3_net_up_q)
{ ME("::Ethernet_mop3_net_up_q()"); LL_ARGV_ARITY(0, 0); return lamb.mk_bool(ll_eth_is_up() || ll_wifi_has_ip(), env_exec); }

#endif

Sexpr_t Ethernet_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::Ethernet_install_mop3()");
  ll_try {
#if LL_ETHERNET
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
        static const Lamb::Mop3Def eth_procs[] = {
          LL_ARGV_DEF(Ethernet_mop3_begin, "Ethernet.begin"),
          LL_ARGV_DEF(Ethernet_mop3_config, "Ethernet.config"),
          LL_ARGV_DEF(Ethernet_mop3_end, "Ethernet.end"),
          LL_ARGV_DEF(Ethernet_mop3_linkUp, "Ethernet.linkUp"),
          LL_ARGV_DEF(Ethernet_mop3_isConnected, "Ethernet.isConnected"),
          LL_ARGV_DEF(Ethernet_mop3_localIP, "Ethernet.localIP"),
          LL_ARGV_DEF(Ethernet_mop3_macAddress, "Ethernet.macAddress"),
          LL_ARGV_DEF(Ethernet_mop3_linkSpeed, "Ethernet.linkSpeed"),
          LL_ARGV_DEF(Ethernet_mop3_net_up_q, "net-up?"),
        };
        lamb.mop3_install(env_target, eth_procs, (int) (sizeof(eth_procs) / sizeof(eth_procs[0])), env_exec);
      });
#endif
    return NIL;
  }
  ll_catch();
}
//! @}

