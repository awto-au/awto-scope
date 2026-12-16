/* USB device (device_next): one device, both CDC ACM instances, serial from unit identity. */
#include "a2k_board/usbd_dev.h"
#include "a2k_board/unit_id.h"
#include "a2k_board/calibration.h"

#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/usb/usbd.h>

LOG_MODULE_REGISTER(a2k_usbd, LOG_LEVEL_INF);

#define A2K_USB_VID 0x2FE3   /* unchanged from the legacy stack so host rules keep matching */
#define A2K_USB_PID 0x0100
#define HANTEK_VID  0x0483   /* stock Hantek 2D42 ids: the PC app and hanteker match on them */
#define HANTEK_PID  0x2D42
#define A2K_USB_MAX_POWER 50 /* 2 mA units, as the legacy CONFIG_USB_MAX_POWER */

USBD_DEVICE_DEFINE(s_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), A2K_USB_VID, A2K_USB_PID);
USBD_DESC_LANG_DEFINE(s_lang);
USBD_DESC_MANUFACTURER_DEFINE(s_mfr, "ZEPHYR");
USBD_DESC_PRODUCT_DEFINE(s_product, "USB-DEV");
USBD_DESC_CONFIG_DEFINE(s_fs_cfg_desc, "FS Configuration");
USBD_CONFIGURATION_DEFINE(s_fs_config, USB_SCD_SELF_POWERED, A2K_USB_MAX_POWER, &s_fs_cfg_desc);

/* Serial text lives in unit_id.c, space padded to a fixed length; read at request time. */
static struct usbd_desc_node s_sn = {
	.str = { .utype = USBD_DUT_STRING_SERIAL_NUMBER, .ascii7 = true },
	.ptr = unit_id_usb_sn,
	.bLength = (UNIT_SERIAL_LEN + 1) * 2,
	.bDescriptorType = USB_DESC_STRING,
};

static bool s_ready;
static bool s_hantek;

/* Class instance names (USBD_DEFINE_CLASS): left out of the personality that does not use them. */
static const char *const s_bl_default[] = { "a2k_hantek", NULL };
static const char *const s_bl_hantek[] = { "cdc_acm_1", NULL };   /* console port: no packet memory left */

bool a2k_usbd_hantek_mode(void)
{
	return s_hantek;
}

static int usbd_setup(void)
{
	int err;

	err = usbd_add_descriptor(&s_usbd, &s_lang);
	if (!err) {
		err = usbd_add_descriptor(&s_usbd, &s_mfr);
	}
	if (!err) {
		err = usbd_add_descriptor(&s_usbd, &s_product);
	}
	if (!err) {
		err = usbd_add_descriptor(&s_usbd, &s_sn);
	}
	if (!err) {
		err = usbd_add_configuration(&s_usbd, USBD_SPEED_FS, &s_fs_config);
	}
	if (!err) {
		err = usbd_register_all_classes(&s_usbd, USBD_SPEED_FS, 1,
						IS_ENABLED(CONFIG_AW2_USB_HANTEK) ?
						(s_hantek ? s_bl_hantek : s_bl_default) : NULL);
	}
	if (err) {
		return err;
	}
	/* Interface Association Descriptors: composite device class triple */
	usbd_device_set_code_triple(&s_usbd, USBD_SPEED_FS, USB_BCC_MISCELLANEOUS, 0x02, 0x01);
	usbd_self_powered(&s_usbd, true);
	err = usbd_init(&s_usbd);
	if (!err && s_hantek) {
		err = usbd_device_set_vid(&s_usbd, HANTEK_VID);
		if (!err) {
			err = usbd_device_set_pid(&s_usbd, HANTEK_PID);
		}
	}
	return err;
}

int a2k_usbd_enable(void)
{
	int err;

	if (s_ready) {
		return 0;
	}
	if (IS_ENABLED(CONFIG_AW2_USB_HANTEK) && IS_ENABLED(CONFIG_AW2_SETTINGS_PERSIST)) {
		uint8_t m = 0;

		s_hantek = calibration_kv_get(CALIBRATION_KV_USB_MODE, &m, 1) == 0 && m == 1;
	}
	err = usbd_setup();
	if (err) {
		LOG_ERR("usbd setup failed (%d)", err);
		return err;
	}
	err = usbd_enable(&s_usbd);
	if (err) {
		LOG_ERR("usbd_enable failed (%d)", err);
		return err;
	}
	s_ready = true;
	return 0;
}

#if defined(CONFIG_AW2_USB_HANTEK) && defined(CONFIG_SHELL) && defined(CONFIG_AW2_SETTINGS_PERSIST)
/* Saved, applied at the next boot: the descriptor set is fixed once the host has enumerated. */
static int cmd_usbmode(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t m;

	if (argc < 2) {
		shell_print(sh, "usb mode: %s (usbmode hantek|default saves and reboots)",
			    s_hantek ? "hantek" : "default");
		return 0;
	}
	if (strcmp(argv[1], "hantek") == 0) {
		m = 1;
	} else if (strcmp(argv[1], "default") == 0) {
		m = 0;
	} else {
		shell_error(sh, "usage: usbmode [hantek|default]");
		return -EINVAL;
	}
	if (calibration_kv_set(CALIBRATION_KV_USB_MODE, &m, 1)) {
		shell_error(sh, "save failed (no NVS)");
		return -EIO;
	}
	shell_print(sh, "saved, rebooting");
	k_msleep(100);   /* shell TX ring drains at 115200 baud: 40 B = 3.5 ms, 100 ms is ample */
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

SHELL_CMD_ARG_REGISTER(usbmode, NULL, "usbmode [hantek|default]: USB personality, saved, reboots", cmd_usbmode, 1, 1);
#endif
