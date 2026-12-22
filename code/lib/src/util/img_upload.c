#include "a2k/util/img_upload.h"

#include <errno.h>

int a2k_img_begin(struct a2k_img *im, uint8_t kind, uint32_t len, uint32_t want_crc)
{
	im->open = false;
	if (!kind || !len) {
		return -EINVAL;
	}
	if (len > im->max) {
		return -EFBIG;
	}
	im->kind = kind;
	im->len = len;
	im->want = want_crc;
	im->got = 0;
	im->crc = 0;
	im->open = true;
	return 0;
}

int a2k_img_put(struct a2k_img *im, const uint8_t *d, size_t n, a2k_crc_fn crc)
{
	if (!im->open) {
		return -EPROTO;
	}
	if (n > im->len - im->got) {
		im->open = false;
		return -ENOSPC;
	}
	im->crc = crc(im->crc, d, n);
	im->got += (uint32_t)n;
	return 0;
}

int a2k_img_end(struct a2k_img *im)
{
	if (!im->open) {
		return -EPROTO;
	}
	im->open = false;
	if (im->got != im->len) {
		return -EMSGSIZE;
	}
	return im->crc == im->want ? 0 : -EBADMSG;
}
