#ifndef A2K_UTIL_IMG_UPLOAD_H
#define A2K_UTIL_IMG_UPLOAD_H

/* Host-streamed FPGA image bookkeeping (awto-2000#391): length and running CRC32 only, no image is held. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct a2k_img {
	uint32_t max, len, got, crc, want;
	uint8_t kind;
	bool open;
};

/* Running CRC32 as zlib: crc32(crc, d, n) continues a CRC, start 0. */
typedef uint32_t (*a2k_crc_fn)(uint32_t crc, const uint8_t *d, size_t n);

/* -EINVAL: len 0 or kind 0; -EFBIG: len > im->max. Any failure leaves no upload open. */
int a2k_img_begin(struct a2k_img *im, uint8_t kind, uint32_t len, uint32_t want_crc);
/* -EPROTO: no upload open; -ENOSPC: more bytes than begun (upload closed). */
int a2k_img_put(struct a2k_img *im, const uint8_t *d, size_t n, a2k_crc_fn crc);
/* Closes the upload. -EPROTO: none open; -EMSGSIZE: short; -EBADMSG: CRC mismatch. */
int a2k_img_end(struct a2k_img *im);

#endif
