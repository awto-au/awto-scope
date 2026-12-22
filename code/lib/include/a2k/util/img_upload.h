#ifndef A2K_UTIL_IMG_UPLOAD_H
#define A2K_UTIL_IMG_UPLOAD_H

/* Host-uploaded FPGA image buffer (awto-2000#391): begin, put chunks, end (length + CRC32 check), then get. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct a2k_img {
	uint8_t *buf;
	uint32_t cap, len, got, crc;
	uint8_t kind;
	bool open, ready;
};

/* A new upload drops the previous image. -EINVAL: len 0 or kind 0; -EFBIG: len > cap. */
int a2k_img_begin(struct a2k_img *im, uint8_t kind, uint32_t len, uint32_t crc);
/* -EPROTO: no upload open; -ENOSPC: more bytes than begun. */
int a2k_img_put(struct a2k_img *im, const uint8_t *d, size_t n);
/* -EMSGSIZE: short; -EBADMSG: CRC mismatch (image dropped). crc32 = zlib CRC32 of (buf, n). */
int a2k_img_end(struct a2k_img *im, uint32_t (*crc32)(const uint8_t *, size_t));
/* The image if one of `kind` is complete, else NULL. */
const uint8_t *a2k_img_get(const struct a2k_img *im, uint8_t kind, uint32_t *len, uint32_t *crc);

#endif
