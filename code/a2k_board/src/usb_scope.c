#include <zephyr/kernel.h>

#if defined(CONFIG_AW2_USB)

#include <errno.h>
#include <string.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/usbd.h>
#include "a2k_board/drv.h"
#include "a2k_board/usb_scope.h"

LOG_MODULE_REGISTER(a2k_usb, LOG_LEVEL_INF);

static a2k_drv_t s_status = { .name = "usb_scope" };

int usb_scope_init(void)
{
	s_status.enabled = true;
	s_status.ok = true;
	return 0;
}

const a2k_drv_t *usb_scope_status(void) { return &s_status; }

int usb_scope_poll(void)
{
	return 0; /* no command pending */
}

#if defined(CONFIG_AW2_USB_HANTEK)

#define EP_MPS 64
/* One FS packet takes a frame of bus time and the host's pending IN URB drains one per frame;
 * the limit = host not reading, then the reply is dropped. Same limit as the SCPI port. */
#define TX_STALL_MS 100

/* Order matters: first-free address assignment gives the spare OUT 0x01, so the real bulk
 * OUT lands on 0x02 and IN on 0x81, the endpoints stock host tools hardcode. */
struct ht_desc {
	struct usb_if_descriptor if0;
	struct usb_ep_descriptor spare_out;
	struct usb_ep_descriptor out;
	struct usb_ep_descriptor in;
	struct usb_desc_header nil;
};

#define EP_DESC(addr, mps)                                                                       \
	{                                                                                        \
		.bLength = sizeof(struct usb_ep_descriptor),                                     \
		.bDescriptorType = USB_DESC_ENDPOINT, .bEndpointAddress = (addr),                \
		.bmAttributes = USB_EP_TYPE_BULK, .wMaxPacketSize = sys_cpu_to_le16(mps),        \
	}

static struct ht_desc s_desc = {
	.if0 = {
		.bLength = sizeof(struct usb_if_descriptor),
		.bDescriptorType = USB_DESC_INTERFACE,
		.bNumEndpoints = 3,
		.bInterfaceClass = USB_BCC_VENDOR,
	},
	.spare_out = EP_DESC(0x01, 8),   /* 8 B of packet memory: 64 B does not fit beside the CDC port */
	.out = EP_DESC(0x02, EP_MPS),
	.in = EP_DESC(0x81, EP_MPS),
};

static const struct usb_desc_header *const s_fs_desc[] = {
	(const struct usb_desc_header *)&s_desc.if0,
	(const struct usb_desc_header *)&s_desc.spare_out,
	(const struct usb_desc_header *)&s_desc.out,
	(const struct usb_desc_header *)&s_desc.in,
	(const struct usb_desc_header *)&s_desc.nil,
};

static struct usbd_class_data *s_cd;
static usb_scope_rx_fn s_handler;
static struct usb_scope_stats s_st;
static volatile bool s_ready;
static struct net_buf *s_rx_buf;   /* held until the handler is done: no copy */
static struct k_work s_work;
static K_SEM_DEFINE(s_tx_done, 0, 1);

void usb_scope_set_handler(usb_scope_rx_fn fn) { s_handler = fn; }
const struct usb_scope_stats *usb_scope_stats(void) { return &s_st; }

static int arm_out(void)
{
	struct net_buf *buf = usbd_ep_buf_alloc(s_cd, s_desc.out.bEndpointAddress, EP_MPS);
	int err;

	if (buf == NULL) {
		LOG_ERR("rx buf alloc failed");
		return -ENOMEM;
	}
	err = usbd_ep_enqueue(s_cd, buf);
	if (err) {
		LOG_ERR("rx enqueue failed (%d)", err);
		usbd_ep_buf_free(usbd_class_get_ctx(s_cd), buf);
	}
	return err;
}

static void rx_work(struct k_work *w)
{
	ARG_UNUSED(w);
	if (s_handler != NULL) {
		s_handler(s_rx_buf->data, s_rx_buf->len);
	}
	usbd_ep_buf_free(usbd_class_get_ctx(s_cd), s_rx_buf);
	s_rx_buf = NULL;
	if (s_ready) {
		arm_out();
	}
}

static int tx_pkt(const uint8_t *data, size_t n)
{
	struct net_buf *buf;
	int err;

	if (!s_ready) {
		return -ENODEV;
	}
	buf = usbd_ep_buf_alloc(s_cd, s_desc.in.bEndpointAddress, n);
	if (buf == NULL) {
		return -ENOMEM;
	}
	if (n > 0) {
		net_buf_add_mem(buf, data, n);
	}
	k_sem_reset(&s_tx_done);
	err = usbd_ep_enqueue(s_cd, buf);
	if (err) {
		usbd_ep_buf_free(usbd_class_get_ctx(s_cd), buf);
		return err;
	}
	if (k_sem_take(&s_tx_done, K_MSEC(TX_STALL_MS)) != 0) {
		s_st.tx_timeouts++;
		LOG_ERR("tx stalled: %u B packet not taken in %d ms", (unsigned int)n, TX_STALL_MS);
		usbd_ep_dequeue(usbd_class_get_ctx(s_cd), s_desc.in.bEndpointAddress);
		return -ETIMEDOUT;
	}
	s_st.tx_pkts++;
	return 0;
}

int usb_scope_tx(const uint8_t *data, size_t len)
{
	while (len > 0) {
		const size_t n = MIN(len, (size_t)EP_MPS);
		int err = tx_pkt(data, n);

		if (err) {
			return err;
		}
		data += n;
		len -= n;
	}
	return 0;
}

int usb_scope_tx_zlp(void)
{
	return tx_pkt(NULL, 0);
}

static int ht_request(struct usbd_class_data *const c_data, struct net_buf *buf, int err)
{
	struct udc_buf_info *bi = udc_get_buf_info(buf);

	if (bi->ep == s_desc.out.bEndpointAddress) {
		if (err == 0 && buf->len > 0) {
			s_rx_buf = buf;
			s_st.rx++;
			k_work_submit(&s_work);   /* re-armed when the handler is done: one command in flight */
			return 0;
		} else if (err == 0) {
			arm_out();   /* zero length packet */
		} else if (err != -ECONNABORTED) {
			s_st.rx_dropped++;
			LOG_ERR("rx failed (%d)", err);
		}
	} else if (err == 0) {
		k_sem_give(&s_tx_done);
	}
	return usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
}

static void ht_enable(struct usbd_class_data *const c_data)
{
	s_cd = c_data;
	s_ready = true;
	arm_out();
	LOG_INF("hantek pc protocol: OUT 0x%02x IN 0x%02x", s_desc.out.bEndpointAddress,
		s_desc.in.bEndpointAddress);
}

static void ht_disable(struct usbd_class_data *const c_data)
{
	ARG_UNUSED(c_data);
	s_ready = false;
	k_sem_give(&s_tx_done);   /* release a handler waiting on a dead bus */
}

static int ht_init(struct usbd_class_data *c_data)
{
	s_cd = c_data;
	k_work_init(&s_work, rx_work);
	return 0;
}

static void ht_update(struct usbd_class_data *c_data, uint8_t iface, uint8_t alt)
{
	ARG_UNUSED(c_data);
	ARG_UNUSED(iface);
	ARG_UNUSED(alt);
}

static const void *ht_get_desc(struct usbd_class_data *const c_data, const enum usbd_speed speed)
{
	ARG_UNUSED(c_data);
	ARG_UNUSED(speed);
	return (const void *)s_fs_desc;
}

static const struct usbd_class_api s_api = {
	.request = ht_request,
	.update = ht_update,
	.enable = ht_enable,
	.disable = ht_disable,
	.init = ht_init,
	.get_desc = ht_get_desc,
};

/* Name sorts before cdc_acm_*: this class registers first and takes interface 0 (host tools
 * claim the first interface that opens). */
USBD_DEFINE_CLASS(a2k_hantek, &s_api, NULL, NULL);

#endif /* CONFIG_AW2_USB_HANTEK */
#endif /* CONFIG_AW2_USB */
