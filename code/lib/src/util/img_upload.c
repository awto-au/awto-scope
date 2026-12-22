#include "a2k/util/img_upload.h"

#include <errno.h>
#include <string.h>

int a2k_img_begin(struct a2k_img *im, uint8_t kind, uint32_t len, uint32_t crc)
{
	im->open = im->ready = false;
	if (!kind || !len) {
		return -EINVAL;
	}
	if (len > im->cap) {
		return -EFBIG;
	}
	im->kind = kind;
	im->len = len;
	im->crc = crc;
	im->got = 0;
	im->open = true;
	return 0;
}

int a2k_img_put(struct a2k_img *im, const uint8_t *d, size_t n)
{
	if (!im->open) {
		return -EPROTO;
	}
	if (n > im->len - im->got) {
		im->open = false;
		return -ENOSPC;
	}
	memcpy(im->buf + im->got, d, n);
	im->got += (uint32_t)n;
	return 0;
}

int a2k_img_end(struct a2k_img *im, uint32_t (*crc32)(const uint8_t *, size_t))
{
	if (!im->open) {
		return -EPROTO;
	}
	im->open = false;
	if (im->got != im->len) {
		return -EMSGSIZE;
	}
	if (crc32(im->buf, im->len) != im->crc) {
		return -EBADMSG;
	}
	im->ready = true;
	return 0;
}

const uint8_t *a2k_img_get(const struct a2k_img *im, uint8_t kind, uint32_t *len, uint32_t *crc)
{
	if (!im->ready || im->kind != kind) {
		return NULL;
	}
	*len = im->len;
	*crc = im->crc;
	return im->buf;
}
