/* Host test for lib/src/util/img_upload.c. Run: code/scripts/host_tests.py */
#include "a2k/util/img_upload.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t crc32z(uint32_t crc, const uint8_t *d, size_t n)   /* zlib CRC32 continuation, bitwise */
{
	uint32_t c = ~crc;

	while (n--) {
		c ^= *d++;
		for (int k = 0; k < 8; k++) {
			c = c & 1 ? c >> 1 ^ 0xEDB88320u : c >> 1;
		}
	}
	return ~c;
}

int main(void)
{
	struct a2k_img im = { .max = 64 };
	uint8_t d[40];

	for (unsigned int i = 0; i < sizeof(d); i++) {
		d[i] = i * 7 + 1;
	}
	const uint32_t good = crc32z(0, d, sizeof(d));

	CHECK(crc32z(0, (const uint8_t *)"123456789", 9) == 0xCBF43926u, "crc self-test");
	CHECK(crc32z(crc32z(0, d, 25), d + 25, 15) == good, "crc continues across chunks");
	CHECK(a2k_img_begin(&im, 0, 10, 0) == -EINVAL, "kind 0");
	CHECK(a2k_img_begin(&im, 1, 0, 0) == -EINVAL, "len 0");
	CHECK(a2k_img_begin(&im, 1, 65, 0) == -EFBIG, "len > max");
	CHECK(a2k_img_put(&im, d, 1, crc32z) == -EPROTO, "put without begin");
	CHECK(a2k_img_end(&im) == -EPROTO, "end without begin");

	CHECK(a2k_img_begin(&im, 2, sizeof(d), good) == 0, "begin");
	CHECK(a2k_img_put(&im, d, 25, crc32z) == 0 && a2k_img_put(&im, d + 25, 15, crc32z) == 0, "put chunks");
	CHECK(im.got == sizeof(d) && im.crc == good, "running crc and count");
	CHECK(a2k_img_end(&im) == 0, "end ok");
	CHECK(a2k_img_end(&im) == -EPROTO, "end closes the upload");

	CHECK(a2k_img_begin(&im, 1, 10, 0) == 0, "new begin");
	CHECK(a2k_img_put(&im, d, 11, crc32z) == -ENOSPC, "too many bytes");
	CHECK(a2k_img_put(&im, d, 1, crc32z) == -EPROTO, "upload closed after overflow");

	CHECK(a2k_img_begin(&im, 1, sizeof(d), good) == 0 && a2k_img_put(&im, d, 30, crc32z) == 0, "short upload");
	CHECK(a2k_img_end(&im) == -EMSGSIZE, "short end");

	CHECK(a2k_img_begin(&im, 1, sizeof(d), good ^ 1) == 0 && a2k_img_put(&im, d, sizeof(d), crc32z) == 0, "bad crc upload");
	CHECK(a2k_img_end(&im) == -EBADMSG, "bad crc end");

	CHECK(a2k_img_begin(&im, 1, 70, good) == -EFBIG && a2k_img_put(&im, d, 1, crc32z) == -EPROTO, "failed begin leaves nothing open");

	printf(s_fail ? "test_img_upload: %d FAIL\n" : "test_img_upload: PASS\n", s_fail);
	return s_fail != 0;
}
