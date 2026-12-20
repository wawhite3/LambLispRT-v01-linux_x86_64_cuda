// Copyright 2026 by Frobenius Norm LLC 2026-12-15 18:20:00
//! [P343] The M7 Lisp of portenta-h7-dual exposes TWO USB serial ports: its own console, and the M4's
//! relayed over the SRAM4 link.  Zephyr's boot-time CDC ACM helper registers only the first instance,
//! so dual_m7.conf turns it off and this registers every instance in its place.
#if LL_ZEPHYR
#include <zephyr/devicetree.h>
#if DT_NODE_EXISTS(DT_NODELABEL(ll_link_cdc)) && !defined(CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT)
#include <zephyr/init.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usb_ch9.h>

//! The identity zephyr/prj.conf gives the single-port envs; its CONFIG_CDC_ACM_SERIAL_* exist only with the helper on.
#define LL_USBD_VID 0x2341
#define LL_USBD_PID 0x025B
#define LL_USBD_MFR "Frobenius Norm LLC"
#define LL_USBD_PRODUCT "LambLisp Portenta H7"
#define LL_USBD_MAX_POWER 125

USBD_DEVICE_DEFINE(ll_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   LL_USBD_VID, LL_USBD_PID);
USBD_DESC_LANG_DEFINE(ll_usbd_lang);
USBD_DESC_MANUFACTURER_DEFINE(ll_usbd_mfr, LL_USBD_MFR);
USBD_DESC_PRODUCT_DEFINE(ll_usbd_product, LL_USBD_PRODUCT);
USBD_DESC_SERIAL_NUMBER_DEFINE(ll_usbd_sn);
USBD_DESC_CONFIG_DEFINE(ll_usbd_fs_desc, "FS Configuration");
USBD_DESC_CONFIG_DEFINE(ll_usbd_hs_desc, "HS Configuration");
USBD_CONFIGURATION_DEFINE(ll_usbd_fs_config, 0, LL_USBD_MAX_POWER, &ll_usbd_fs_desc);
USBD_CONFIGURATION_DEFINE(ll_usbd_hs_config, 0, LL_USBD_MAX_POWER, &ll_usbd_hs_desc);

static int ll_usbd_speed(const enum usbd_speed speed)
{
	int err = usbd_add_configuration(&ll_usbd, speed,
					 (speed == USBD_SPEED_HS) ? &ll_usbd_hs_config : &ll_usbd_fs_config);
	if (!err) err = usbd_register_all_classes(&ll_usbd, speed, 1, NULL);
	if (!err) err = usbd_device_set_code_triple(&ll_usbd, speed, USB_BCC_MISCELLANEOUS, 0x02, 0x01);
	return err;
}

static int ll_usbd_init(void)
{
	int err = usbd_add_descriptor(&ll_usbd, &ll_usbd_lang);
	if (!err) err = usbd_add_descriptor(&ll_usbd, &ll_usbd_mfr);
	if (!err) err = usbd_add_descriptor(&ll_usbd, &ll_usbd_product);
	if (!err) err = usbd_add_descriptor(&ll_usbd, &ll_usbd_sn);
	if (!err && USBD_SUPPORTS_HIGH_SPEED && (usbd_caps_speed(&ll_usbd) == USBD_SPEED_HS)) err = ll_usbd_speed(USBD_SPEED_HS);
	if (!err) err = ll_usbd_speed(USBD_SPEED_FS);
	if (!err) err = usbd_init(&ll_usbd);
	if (!err) err = usbd_enable(&ll_usbd);
	return err;
}

SYS_INIT(ll_usbd_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
#endif
#endif
