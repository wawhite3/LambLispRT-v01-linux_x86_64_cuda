// Copyright 2026 by Frobenius Norm LLC 2026-05-16
// Free for non-commercial use. Commercial use requires a license.
#include "LambLisp.h"
// [P211]
//! @defgroup xmop3_wifi WiFi
//! @ingroup xmop3
//! @brief LambLisp WiFi builtins.
//! @{


#if LL_WIFI

//! The Arduino WiFi object every `LL_WiFi->` call goes through.  Constant-initialised: `&WiFi` is
//! a link-time address, so this does not depend on WiFi's constructor having run.
WiFiClass *LL_WiFi = &WiFi;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/*! Parse a Scheme string like "192.168.1.1" into an Arduino IPAddress.
    Returns IPAddress(0) (INADDR_ANY) if the arg is #f or NIL. */
static IPAddress parse_ip(Sexpr_t sx)
{
  IPAddress addr((uint32_t) 0);
  if (sx != NIL && sx != HASHF) addr.fromString(sx->any_str_get_chars());
  return addr;
}

// ---------------------------------------------------------------------------
// STA -- connection management
// ---------------------------------------------------------------------------

//! Connect to an access point with SSID and optional password; returns wl_status_t.
LL_ARGV_PROC(WiFi_mop3_begin)
{
  ME("::WiFi_mop3_begin()"); LL_ARGV_ARITY(1, 2);
  ll_try {
    Charst_t id = argv[0]->any_str_get_chars();
    Charst_t pw = (nargs > 1) ? argv[1]->any_str_get_chars() : nullptr;
    // [P211]
    //! HAND THE RESERVATION BACK IMMEDIATELY BEFORE THE RADIO CLAIMS, so the stack lands in
    //! the hole taken at install time rather than in whatever the .scm load chain has left.  Same
    //! shape as EyeCam's camera hole.  Nothing allocates internal DRAM between here and begin().
    ll_fastram_release("wifi");
    return lamb.mk_integer(LL_WiFi->begin(id, pw), env_exec);
  }
  ll_catch();
}

//! Disconnect from WiFi; optional args wifioff and eraseap.
LL_ARGV_PROC(WiFi_mop3_disconnect)
{
  ME("::WiFi_mop3_disconnect()"); LL_ARGV_ARITY(0, 2);
  bool wifioff = false, eraseap = false;
  if (nargs > 0) wifioff = (argv[0] != HASHF);
  if (nargs > 1) eraseap = (argv[1] != HASHF);
  return lamb.mk_bool(LL_WiFi->disconnect(wifioff, eraseap), env_exec);
}

//! Reconnect to the last access point; returns #t on success.
LL_ARGV_PROC(WiFi_mop3_reconnect)
{ ME("::WiFi_mop3_reconnect()"); LL_ARGV_ARITY(0, 0);
  return lamb.mk_bool(LL_WiFi->reconnect(), env_exec);
}

//! Set static IP configuration; all args are IP strings or #f for INADDR_ANY.
LL_ARGV_PROC(WiFi_mop3_config)
{
  ME("::WiFi_mop3_config()"); LL_ARGV_ARITY(1, 5);
  ll_try {
    IPAddress ip      = parse_ip(argv[0]);
    IPAddress gw      = (nargs > 1) ? parse_ip(argv[1]) : IPAddress((uint32_t) 0);
    IPAddress subnet  = (nargs > 2) ? parse_ip(argv[2]) : IPAddress((uint32_t) 0);
    IPAddress dns1    = (nargs > 3) ? parse_ip(argv[3]) : IPAddress((uint32_t) 0);
    IPAddress dns2    = (nargs > 4) ? parse_ip(argv[4]) : IPAddress((uint32_t) 0);
    return lamb.mk_bool(LL_WiFi->config(ip, gw, subnet, dns1, dns2), env_exec);
  }
  ll_catch();
}

//! Reconfigure DNS servers without changing IP/GW/subnet.
LL_ARGV_PROC(WiFi_mop3_setDNS)
{
  ME("::WiFi_mop3_setDNS()"); LL_ARGV_ARITY(1, 2);
  ll_try {
    IPAddress dns1 = parse_ip(argv[0]);
    IPAddress dns2 = (nargs > 1) ? parse_ip(argv[1]) : IPAddress((uint32_t) 0);
    bool ok = LL_WiFi->config(LL_WiFi->localIP(), LL_WiFi->gatewayIP(),
                              LL_WiFi->subnetMask(), dns1, dns2);
    return lamb.mk_bool(ok, env_exec);
  }
  ll_catch();
}

//! Block until connected or timeout (default 60000 ms); returns wl_status_t integer.
LL_ARGV_PROC(WiFi_mop3_waitForConnectResult)
{
  ME("::WiFi_mop3_waitForConnectResult()"); LL_ARGV_ARITY(0, 1);
  unsigned long ms = (nargs > 0) ? (unsigned long) argv[0]->mustbe_int32() : 60000UL;
  return lamb.mk_integer(LL_WiFi->waitForConnectResult(ms), env_exec);
}

//! True when the STA interface is started and can be asked for status.  getMode() is the safe
//! probe: it answers WIFI_MODE_NULL before init rather than walking a network interface.
static bool ll_wifi_sta_ready()
{
#if LL_ESP32
  const wifi_mode_t m = LL_WiFi->getMode();
  return (m == WIFI_MODE_STA || m == WIFI_MODE_APSTA);
#else
  return true;                                  //!< host/LLArduino build: nothing to panic on
#endif
}

//! Return #t if currently connected to an access point; #f if the interface is not started.
LL_ARGV_PROC(WiFi_mop3_isConnected)
{ ME("::WiFi_mop3_isConnected()"); LL_ARGV_ARITY(0, 0);
  //! NOT STARTED IS NOT CONNECTED.  A predicate named `isConnected` must answer the question,
  //! never abort the VM -- returning #f here is both correct and what any caller expects.
  if (!ll_wifi_sta_ready()) return HASHF;
  return lamb.mk_bool(LL_WiFi->isConnected(), env_exec);
}

//! Enable or disable automatic reconnection; optional arg defaults to #t (enable).
LL_ARGV_PROC(WiFi_mop3_setAutoReconnect)
{
  ME("::WiFi_mop3_setAutoReconnect()"); LL_ARGV_ARITY(0, 1);
  bool en = (nargs == 0) || (argv[0] != HASHF);
  return lamb.mk_bool(LL_WiFi->setAutoReconnect(en), env_exec);
}

// ---------------------------------------------------------------------------
// STA -- network info
// ---------------------------------------------------------------------------

/*! (WiFi.SSID)   -> the CONNECTED access point's SSID.
    (WiFi.SSID i)  -> the SSID of scan result i, after (WiFi.scanNetworks). */
LL_ARGV_PROC(WiFi_mop3_SSID)
{
  ME("::WiFi_mop3_SSID()"); LL_ARGV_ARITY(0, 1);
  if (nargs > 0 && argv[0] != NIL)
    return lamb.mk_string(env_exec, LL_WiFi->SSID(argv[0]->mustbe_int32()).c_str());
  return lamb.mk_string(env_exec, LL_WiFi->SSID().c_str());
}

//! Return the BSSID (AP MAC address) as a colon-separated hex string.
LL_ARGV_PROC(WiFi_mop3_BSSID)
{ ME("::WiFi_mop3_BSSID()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->BSSIDstr().c_str()); }

/*! (WiFi.RSSI) -> the connected AP's signal in dBm; (WiFi.RSSI i) -> scan result i. */
LL_ARGV_PROC(WiFi_mop3_RSSI)
{
  ME("::WiFi_mop3_RSSI()"); LL_ARGV_ARITY(0, 1);
  if (nargs > 0 && argv[0] != NIL)
    return lamb.mk_integer(LL_WiFi->RSSI(argv[0]->mustbe_int32()), env_exec);
  return lamb.mk_integer(LL_WiFi->RSSI(), env_exec);
}

//! Return the local IP address as a dotted-decimal string.
LL_ARGV_PROC(WiFi_mop3_localIP)
{ ME("::WiFi_mop3_localIP()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->localIP().toString().c_str()); }

//! Return the subnet mask as a dotted-decimal string.
LL_ARGV_PROC(WiFi_mop3_subnetMask)
{ ME("::WiFi_mop3_subnetMask()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->subnetMask().toString().c_str()); }

//! Return the gateway IP address as a dotted-decimal string.
LL_ARGV_PROC(WiFi_mop3_gatewayIP)
{ ME("::WiFi_mop3_gatewayIP()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->gatewayIP().toString().c_str()); }

//! Return the broadcast IP address as a dotted-decimal string.
LL_ARGV_PROC(WiFi_mop3_broadcastIP)
{ ME("::WiFi_mop3_broadcastIP()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->broadcastIP().toString().c_str()); }

//! Return the network base address as a dotted-decimal string.
LL_ARGV_PROC(WiFi_mop3_networkID)
{ ME("::WiFi_mop3_networkID()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->networkID().toString().c_str()); }

//! Return the DNS server IP string; optional arg n selects primary (0) or secondary (1).
LL_ARGV_PROC(WiFi_mop3_dnsIP)
{
  ME("::WiFi_mop3_dnsIP()"); LL_ARGV_ARITY(0, 1);
  uint8_t n = (nargs > 0) ? (uint8_t) argv[0]->mustbe_int32() : 0;
  return lamb.mk_string(env_exec, LL_WiFi->dnsIP(n).toString().c_str());
}

//! Return the subnet prefix length as an integer (CIDR notation).
LL_ARGV_PROC(WiFi_mop3_subnetCIDR)
{ ME("::WiFi_mop3_subnetCIDR()"); LL_ARGV_ARITY(0, 0); return lamb.mk_integer(LL_WiFi->subnetCIDR(), env_exec); }

//! Return the WPA/WPA2 pre-shared key as a string.
LL_ARGV_PROC(WiFi_mop3_psk)
{ ME("::WiFi_mop3_psk()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->psk().c_str()); }

//! Return the station MAC address as a colon-separated hex string.
LL_ARGV_PROC(WiFi_mop3_macAddress)
{ ME("::WiFi_mop3_macAddress()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->macAddress().c_str()); }

//! Return the encryption type of the connected network as an integer.
LL_ARGV_PROC(WiFi_mop3_encryptionType)
{
  ME("::WiFi_mop3_encryptionType()"); LL_ARGV_ARITY(0, 1);
  ll_try {
    byte ifc = (nargs > 0) ? (byte) argv[0]->mustbe_int32() : 0;
    return lamb.mk_integer(LL_WiFi->encryptionType(ifc), env_exec);
  }
  ll_catch();
}

// ---------------------------------------------------------------------------
// STA -- status
// ---------------------------------------------------------------------------

//! Return a list (status-int status-string) describing the current WiFi connection state.
LL_ARGV_PROC(WiFi_mop3_status)
{ ME("::WiFi_mop3_status()"); LL_ARGV_ARITY(0, 0);
  //! status() reads the same NetworkInterface state isConnected() does, so it is the direct
  //! equivalent and gets the same guard.  WL_NO_SHIELD is the honest answer for "no interface".
  if (!ll_wifi_sta_ready())
    return lamb.cons(lamb.mk_integer(WL_NO_SHIELD, env_exec),
                     lamb.cons(lamb.mk_string("WL_NO_SHIELD", env_exec), NIL, env_exec), env_exec);
  LL_int32     stat = LL_WiFi->status();
  Charst_t  msg  = "WL_UNKNOWN";
  switch (stat) {
  case WL_NO_SHIELD:      msg = "WL_NO_SHIELD";      break;
  case WL_IDLE_STATUS:    msg = "WL_IDLE_STATUS";     break;
  case WL_NO_SSID_AVAIL:  msg = "WL_NO_SSID_AVAIL";  break;
  case WL_SCAN_COMPLETED: msg = "WL_SCAN_COMPLETED";  break;
  case WL_CONNECTED:      msg = "WL_CONNECTED";       break;
  case WL_CONNECT_FAILED: msg = "WL_CONNECT_FAILED";  break;
  case WL_CONNECTION_LOST:msg = "WL_CONNECTION_LOST"; break;
  case WL_DISCONNECTED:   msg = "WL_DISCONNECTED";    break;
  }
  Sexpr_t res    = NIL;
  Sexpr_t sx_msg = lamb.mk_string(env_exec, "%s", msg);   //!< "%s" even though every `msg`
  //!< above is a literal with no `%` in it: this overload is PRINTF, so the safety is a
  //!< property of the TABLE rather than of the call, and the next case added would not
  //!< announce the difference.
  res = lamb.cons(sx_msg, res, env_exec);
  Sexpr_t sx_stat = NIL;
  mop3_gc_frame({ rootstack.push(res);
      sx_stat = lamb.mk_integer(stat, env_exec);
  });
  return lamb.cons(sx_stat, res, env_exec);
}

//! The reason code of the most recent station disconnect, as the 802.11 stack reported it, and how
//! many disconnects have been seen since boot.  The radio says WHY an association failed (wrong
//! passphrase, AP not found, handshake timeout, ...); without this the only evidence is a status of
//! WL_DISCONNECTED, which every one of those causes produces alike.
#if LL_ESP32
static volatile LL_int32 ll_wifi_last_reason = 0;
static volatile LL_int32 ll_wifi_ndisconnects = 0;
static volatile LL_int32 ll_wifi_last_remote = 0;   //!< last reason that was NOT our own leave
static void ll_wifi_on_disconnect(arduino_event_id_t, arduino_event_info_t info)
{
  ll_wifi_last_reason = (LL_int32) info.wifi_sta_disconnected.reason;
  if (ll_wifi_last_reason != WIFI_REASON_ASSOC_LEAVE) ll_wifi_last_remote = ll_wifi_last_reason;
  ll_wifi_ndisconnects = ll_wifi_ndisconnects + 1;
}

//! (WiFi.disconnectReason) -> (CODE "NAME" COUNT RCODE "RNAME"): the last station disconnect since
//! boot, the count of them, and the last one that was not this station leaving (ASSOC_LEAVE is what a
//! disconnect or a radio cycle of our own reports, and it would otherwise hide the AP's reason).
//! Codes are 0 and names "NONE" when there has been none.
LL_ARGV_PROC(WiFi_mop3_disconnectReason)
{ ME("::WiFi_mop3_disconnectReason()"); LL_ARGV_ARITY(0, 0);
  const LL_int32 code = ll_wifi_last_reason, n = ll_wifi_ndisconnects, rcode = ll_wifi_last_remote;
  const char *name  = code  ? WiFi.STA.disconnectReasonName((wifi_err_reason_t) code)  : "NONE";
  const char *rname = rcode ? WiFi.STA.disconnectReasonName((wifi_err_reason_t) rcode) : "NONE";
  Sexpr_t res = NIL;
  mop3_gc_frame({
      res = lamb.cons(lamb.mk_string(env_exec, "%s", rname ? rname : "UNKNOWN"), NIL, env_exec);
      rootstack.push(res);
      res = lamb.cons(lamb.mk_integer(rcode, env_exec), res, env_exec);
      rootstack.push(res);
      res = lamb.cons(lamb.mk_integer(n, env_exec), res, env_exec);
      rootstack.push(res);
      res = lamb.cons(lamb.mk_string(env_exec, "%s", name ? name : "UNKNOWN"), res, env_exec);
      rootstack.push(res);
      res = lamb.cons(lamb.mk_integer(code, env_exec), res, env_exec);
  });
  return res;
}
#endif

// ---------------------------------------------------------------------------
// Generic -- mode, hostname, sleep, scan
// ---------------------------------------------------------------------------

//! Set WiFi mode: 0=NULL 1=STA 2=AP 3=APSTA; returns #t on success.
LL_ARGV_PROC(WiFi_mop3_mode)
{
  ME("::WiFi_mop3_mode()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    wifi_mode_t m = (wifi_mode_t) argv[0]->mustbe_int32();
    return lamb.mk_bool(LL_WiFi->mode(m), env_exec);
  }
  ll_catch();
}

//! Return the mDNS hostname as a string.
LL_ARGV_PROC(WiFi_mop3_getHostname)
{ ME("::WiFi_mop3_getHostname()"); LL_ARGV_ARITY(0, 0);
  const char *h = LL_WiFi->getHostname();
  return lamb.mk_string(env_exec, h ? h : "");
}

//! Set the mDNS hostname; returns #t on success.
LL_ARGV_PROC(WiFi_mop3_setHostname)
{
  ME("::WiFi_mop3_setHostname()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Charst_t name = argv[0]->any_str_get_chars();
    return lamb.mk_bool(LL_WiFi->setHostname(name), env_exec);
  }
  ll_catch();
}

//! Set power-save sleep mode: #t/#f or integer 0=none 1=modem 2=light.
LL_ARGV_PROC(WiFi_mop3_setSleep)
{
  ME("::WiFi_mop3_setSleep()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t arg = argv[0];
    bool ok;
    if (arg->type() == Cell::T_INT32) {
      ok = LL_WiFi->setSleep((wifi_ps_type_t) arg->as_int32());
    }
    else {
      ok = LL_WiFi->setSleep(arg != HASHF);
    }
    return lamb.mk_bool(ok, env_exec);
  }
  ll_catch();
}

//! Return the current WiFi channel number.
//! (WiFi.channel) is the current channel; (WiFi.channel i) is the channel of scan result i.
//! The channel tells a 2.4 GHz access point (1-14) from a 5 GHz one (36 and up).  An ESP32-S3 is
//! 2.4 GHz only, so it can never join a network on channel 36, however strong the signal.
LL_ARGV_PROC(WiFi_mop3_channel)
{ ME("::WiFi_mop3_channel()"); LL_ARGV_ARITY(0, 1);
  return lamb.mk_integer((nargs == 0) ? LL_WiFi->channel() : LL_WiFi->channel(argv[0]->mustbe_int32()), env_exec); }

//! Scan for nearby networks and return the count found.
LL_ARGV_PROC(WiFi_mop3_scanNetworks)
{ ME("::WiFi_mop3_scanNetworks()"); LL_ARGV_ARITY(0, 0); return lamb.mk_integer(LL_WiFi->scanNetworks(), env_exec); }

//! Resolve a hostname to an IP string; returns #f on failure.
LL_ARGV_PROC(WiFi_mop3_hostByName)
{
  ME("::WiFi_mop3_hostByName()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Charst_t host = argv[0]->any_str_get_chars();
    IPAddress addr;
    if (WiFiGenericClass::hostByName(host, addr))
      return lamb.mk_string(env_exec, "%s", addr.toString().c_str());   //!< printf overload -- the
                                                 //!< literal format keeps data out of it.
    return HASHF;
  }
  ll_catch();
}

// ---------------------------------------------------------------------------
// Soft-AP
// ---------------------------------------------------------------------------

//! Start a soft access point with SSID and optional password/channel/hidden/max-conn.
LL_ARGV_PROC(WiFi_mop3_softAP)
{
  ME("::WiFi_mop3_softAP()"); LL_ARGV_ARITY(1, 5);
  ll_try {
    Charst_t ssid    = argv[0]->any_str_get_chars();
    Charst_t pass    = (nargs > 1) ? argv[1]->any_str_get_chars() : nullptr;
    int channel      = (nargs > 2) ? (int) argv[2]->mustbe_int32() : 1;
    int hidden       = (nargs > 3) ? (int) argv[3]->mustbe_int32() : 0;
    int max_conn     = (nargs > 4) ? (int) argv[4]->mustbe_int32() : 4;
    return lamb.mk_bool(LL_WiFi->softAP(ssid, pass, channel, hidden, max_conn), env_exec);
  }
  ll_catch();
}

//! Set soft-AP IP configuration; ip, gateway, subnet are dotted-decimal strings.
LL_ARGV_PROC(WiFi_mop3_softAPConfig)
{
  ME("::WiFi_mop3_softAPConfig()"); LL_ARGV_ARITY(3, 3);
  ll_try {
    IPAddress ip     = parse_ip(argv[0]);
    IPAddress gw     = parse_ip(argv[1]);
    IPAddress subnet = parse_ip(argv[2]);
    return lamb.mk_bool(LL_WiFi->softAPConfig(ip, gw, subnet), env_exec);
  }
  ll_catch();
}

//! Shut down the soft-AP; optional arg wifioff also disables the radio.
LL_ARGV_PROC(WiFi_mop3_softAPdisconnect)
{
  ME("::WiFi_mop3_softAPdisconnect()"); LL_ARGV_ARITY(0, 1);
  bool wifioff = (nargs > 0) && (argv[0] != HASHF);
  return lamb.mk_bool(LL_WiFi->softAPdisconnect(wifioff), env_exec);
}

//! Return the number of stations currently connected to the soft-AP.
LL_ARGV_PROC(WiFi_mop3_softAPgetStationNum)
{ ME("::WiFi_mop3_softAPgetStationNum()"); LL_ARGV_ARITY(0, 0); return lamb.mk_integer(LL_WiFi->softAPgetStationNum(), env_exec); }

//! Return the soft-AP IP address as a dotted-decimal string.
LL_ARGV_PROC(WiFi_mop3_softAPIP)
{ ME("::WiFi_mop3_softAPIP()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->softAPIP().toString().c_str()); }

//! Return the soft-AP broadcast IP address as a dotted-decimal string.
LL_ARGV_PROC(WiFi_mop3_softAPBroadcastIP)
{ ME("::WiFi_mop3_softAPBroadcastIP()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->softAPBroadcastIP().toString().c_str()); }

//! Return the soft-AP SSID as a string.
LL_ARGV_PROC(WiFi_mop3_softAPSSID)
{ ME("::WiFi_mop3_softAPSSID()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->softAPSSID().c_str()); }

//! Return the soft-AP MAC address as a colon-separated hex string.
LL_ARGV_PROC(WiFi_mop3_softAPmacAddress)
{ ME("::WiFi_mop3_softAPmacAddress()"); LL_ARGV_ARITY(0, 0); return lamb.mk_string(env_exec, LL_WiFi->softAPmacAddress().c_str()); }

//! Return the soft-AP mDNS hostname as a string.
LL_ARGV_PROC(WiFi_mop3_softAPgetHostname)
{ ME("::WiFi_mop3_softAPgetHostname()"); LL_ARGV_ARITY(0, 0);
  const char *h = LL_WiFi->softAPgetHostname();
  return lamb.mk_string(env_exec, h ? h : "");
}

//! Set the soft-AP mDNS hostname; returns #t on success.
LL_ARGV_PROC(WiFi_mop3_softAPsetHostname)
{
  ME("::WiFi_mop3_softAPsetHostname()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Charst_t name = argv[0]->any_str_get_chars();
    return lamb.mk_bool(LL_WiFi->softAPsetHostname(name), env_exec);
  }
  ll_catch();
}

#endif  // LL_WIFI

// ---------------------------------------------------------------------------
// Installer
// ---------------------------------------------------------------------------


#if LL_WIFI && LL_ESP32
// [P211]
//! WILL THIS BOARD ACTUALLY RAISE A RADIO?  Answered HERE, in the installer, because the
//! reservation is made here and a speculative reservation is not free.
//!
//! It evaluates nothing: it scans the settings files for the one key `(wifi . N)` that
//! `(setting 'wifi 0)` will later read.
//!
//! IT FAILS SAFE.  Cannot open the file, find the key or parse the value -> no reservation, and
//! the radio allocates as it would with no reservation mechanism.  Reserving ~48 KB for a radio
//! that never starts can leave too little internal DRAM for the native-code pool.
//!
//! KEEP IN STEP WITH scm/core/WiFi.scm, the authoritative reader of the same key:
//!     (when (positive? (setting 'wifi 0)) (WiFi.begin ...))
// [B583]
//! TRI-STATE, BECAUSE "NO KEY" AND "KEY SAYS 0" ARE DIFFERENT FACTS: an unreadable setting and a
//! deliberate `(wifi . 0)` must be reported differently.
enum LL_WifiPref { LL_WIFI_PREF_ABSENT = 0, LL_WIFI_PREF_OFF, LL_WIFI_PREF_ON };

//! `which_file` receives the settings file the answer came from, or is left alone when the key
//! was found nowhere -- so the caller can NAME ITS EVIDENCE instead of stating a verdict.
static LL_WifiPref ll_wifi_wanted_at_boot(const char **which_file)
{
  //! Paths are mount-relative and go through `ll_file_system`, which also performs the lazy mount.
  //! THREE LAYERS, NARROWEST FIRST -- the same precedence setup.scm uses (Settings-env.scm, then
  //! Settings-local.scm, then Settings.scm; first match wins).  If setup.scm gains a layer, add it
  //! here too.
  const char *files[] = { "Settings-env.scm", "Settings-local.scm", "Settings.scm" };
  //! THE FILE IS SCANNED IN CHUNKS, NOT READ INTO A FIXED BUFFER.
  //!
  //! A sliding window over a substring search for one key, so a file of any length is read in
  //! full -- the Scheme reader has no size limit either.
  //!
  //! CARRY MUST EXCEED THE LONGEST `(wifi ... )` SPAN, or a key straddling a chunk boundary is
  //! missed.  @internal [B617] @endinternal
  const int  CARRY = 128;                                        //!< bytes retained across chunks
  const int  CHUNK = 512;
  bool found = false;                                            //!< a digit was actually seen
  bool res   = false;
  for (unsigned f = 0; f < sizeof(files)/sizeof(files[0]) && !found; f++) {
    if (!ll_file_system.exists(files[f])) continue;
    LL_File *fh = ll_file_system.open(files[f], "r");
    if (!fh) continue;
    char buf[CARRY + CHUNK + 1];
    int  carry = 0;
    //! SINGLE EXIT while `fh` is open: an early return here would skip the close/delete below.
    for (;;) {
      int n = fh->read(buf + carry, CHUNK);
      if (n <= 0) break;
      int len = carry + n;
      buf[len] = 0;
      //! Look for `(wifi` then the first digit after it.  `(wifi_ssid . "...")` must NOT match, so
      //! require the next char after the key to be space or dot -- wifi_ssid fails on the underscore.
      for (char *p = buf; !found && (p = strstr(p, "(wifi")) != nullptr; p += 5) {
        char c = p[5];
        if (c != ' ' && c != '\t' && c != '.') continue;        //!< (wifi_ssid ... -> skip
        for (char *q = p + 5; *q && *q != ')'; q++)
          if (*q >= '0' && *q <= '9') {
            res = (*q != '0'); found = true;
            if (which_file) *which_file = files[f];
            break;                                               //!< first digit decides
          }
      }
      if (found) break;
      carry = (len < CARRY) ? len : CARRY;
      memmove(buf, buf + len - carry, (size_t) carry);
    }
    fh->close();
    delete fh;
  }
  //! ABSENT is NOT the same as OFF, and the caller must be able to say which.  Both still lead to
  //! "do not reserve" -- the conservative action is unchanged -- but only one of them is a
  //! decision the operator made.
  return found ? (res ? LL_WIFI_PREF_ON : LL_WIFI_PREF_OFF) : LL_WIFI_PREF_ABSENT;
}

/*! Reserve the radio's fast RAM at boot, BEFORE the VM claims internal DRAM.

    ORDER IS THE WHOLE POINT OF THIS FUNCTION EXISTING SEPARATELY.  The radio needs one CONTIGUOUS
    block, and the reservation has to be made while a block that size still exists.  Installer
    time is too late: the VM's internal-DRAM residents are claimed when the interpreter is
    constructed, before any installer runs.

    A refused reservation is a DEGRADATION, not an error: the radio then allocates unordered and
    still works.

    RELEASED TWO WAYS: to WiFi.begin() if the radio starts, and by the unclaimed sweep after
    setup.scm if it does not.  A reserve that could not be met is not held at all.
 */
void ll_wifi_boot_reserve()
{
    const char *cfg = nullptr;
    const LL_WifiPref pref = ll_wifi_wanted_at_boot(&cfg);
    if (pref == LL_WIFI_PREF_ON) {
      ll_fastram_reserve("wifi", LL_WIFI_RESERVE_BYTES);
    }
    else if (pref == LL_WIFI_PREF_OFF) {
      global_printf("[fastram] wifi NOT reserved -- %s says (wifi . 0)\n", cfg ? cfg : "settings");
    }
    else {
      global_printf("[fastram] wifi NOT reserved -- no (wifi . N) key found in "
                    "Settings-local.scm or Settings.scm; if this board SHOULD auto-connect, "
                    "its settings were not read rather than saying no\n");
    }
}
#endif

#if !(LL_WIFI && LL_ESP32)
void ll_wifi_boot_reserve() { }   //!< no radio, or not an ESP32: nothing to reserve.
#endif

Sexpr_t WiFi_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::WiFi_install_mop3()");
  ll_try {
    lamb.log("%s installing Mops\n", me);
#if LL_WIFI
    // [P211]
#if LL_ESP32
    // The radio reserve is taken at BOOT, before the VM claims internal DRAM: see
    // ll_wifi_boot_reserve() and its call site in Lamb::setup().
#endif
#endif
    mop3_gc_frame({
        Sexpr_t env_target = lamb.car(sexpr, env_exec);
        static const Lamb::Mop3Def base_procs[] = {
          { WiFi_install_mop3, nullptr, "WiFi.install-mop3", false },
        };
        const int Nbase_procs = sizeof(base_procs)/sizeof(base_procs[0]);
        lamb.mop3_install(env_target, base_procs, Nbase_procs, env_exec);
#if LL_WIFI
        static const Lamb::Mop3Def wifi_procs[] = {
// STA -- connection
          LL_ARGV_DEF(WiFi_mop3_begin, "WiFi.begin"),
          LL_ARGV_DEF(WiFi_mop3_disconnect, "WiFi.disconnect"),
          LL_ARGV_DEF(WiFi_mop3_reconnect, "WiFi.reconnect"),
          LL_ARGV_DEF(WiFi_mop3_config, "WiFi.config"),
          LL_ARGV_DEF(WiFi_mop3_setDNS, "WiFi.setDNS"),
          LL_ARGV_DEF(WiFi_mop3_waitForConnectResult, "WiFi.waitForConnectResult"),
          LL_ARGV_DEF(WiFi_mop3_isConnected, "WiFi.isConnected"),
          LL_ARGV_DEF(WiFi_mop3_setAutoReconnect, "WiFi.setAutoReconnect"),
// STA -- network info
          LL_ARGV_DEF(WiFi_mop3_SSID, "WiFi.SSID"),
          LL_ARGV_DEF(WiFi_mop3_BSSID, "WiFi.BSSID"),
          LL_ARGV_DEF(WiFi_mop3_RSSI, "WiFi.RSSI"),
          LL_ARGV_DEF(WiFi_mop3_localIP, "WiFi.localIP"),
          LL_ARGV_DEF(WiFi_mop3_subnetMask, "WiFi.subnetMask"),
          LL_ARGV_DEF(WiFi_mop3_gatewayIP, "WiFi.gatewayIP"),
          LL_ARGV_DEF(WiFi_mop3_broadcastIP, "WiFi.broadcastIP"),
          LL_ARGV_DEF(WiFi_mop3_networkID, "WiFi.networkID"),
          LL_ARGV_DEF(WiFi_mop3_dnsIP, "WiFi.dnsIP"),
          LL_ARGV_DEF(WiFi_mop3_subnetCIDR, "WiFi.subnetCIDR"),
          LL_ARGV_DEF(WiFi_mop3_psk, "WiFi.psk"),
          LL_ARGV_DEF(WiFi_mop3_macAddress, "WiFi.macAddress"),
          LL_ARGV_DEF(WiFi_mop3_encryptionType, "WiFi.encryptionType"),
          LL_ARGV_DEF(WiFi_mop3_status, "WiFi.status"),
#if LL_ESP32
          LL_ARGV_DEF(WiFi_mop3_disconnectReason, "WiFi.disconnectReason"),
#endif
// Generic
          LL_ARGV_DEF(WiFi_mop3_mode, "WiFi.mode"),
          LL_ARGV_DEF(WiFi_mop3_getHostname, "WiFi.getHostname"),
          LL_ARGV_DEF(WiFi_mop3_setHostname, "WiFi.setHostname"),
          LL_ARGV_DEF(WiFi_mop3_setSleep, "WiFi.setSleep"),
          LL_ARGV_DEF(WiFi_mop3_channel, "WiFi.channel"),
          LL_ARGV_DEF(WiFi_mop3_scanNetworks, "WiFi.scanNetworks"),
          LL_ARGV_DEF(WiFi_mop3_hostByName, "WiFi.hostByName"),
// Soft-AP
          LL_ARGV_DEF(WiFi_mop3_softAP, "WiFi.softAP"),
          LL_ARGV_DEF(WiFi_mop3_softAPConfig, "WiFi.softAPConfig"),
          LL_ARGV_DEF(WiFi_mop3_softAPdisconnect, "WiFi.softAPdisconnect"),
          LL_ARGV_DEF(WiFi_mop3_softAPgetStationNum, "WiFi.softAPgetStationNum"),
          LL_ARGV_DEF(WiFi_mop3_softAPIP, "WiFi.softAPIP"),
          LL_ARGV_DEF(WiFi_mop3_softAPBroadcastIP, "WiFi.softAPBroadcastIP"),
          LL_ARGV_DEF(WiFi_mop3_softAPSSID, "WiFi.softAPSSID"),
          LL_ARGV_DEF(WiFi_mop3_softAPmacAddress, "WiFi.softAPmacAddress"),
          LL_ARGV_DEF(WiFi_mop3_softAPgetHostname, "WiFi.softAPgetHostname"),
          LL_ARGV_DEF(WiFi_mop3_softAPsetHostname, "WiFi.softAPsetHostname"),
        };
        const int Nwifi_procs = sizeof(wifi_procs)/sizeof(wifi_procs[0]);
#if LL_ESP32
        LL_WiFi->onEvent(ll_wifi_on_disconnect, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
#endif
        lamb.log("%s defining %d Mops\n", me, Nwifi_procs);
        lamb.mop3_install(env_target, wifi_procs, Nwifi_procs, env_exec);
#endif
    });
    return NIL;
  }
  ll_catch();
}
//! @}
