/* Host test for lib/src/util/img_upload.c. Run: code/scripts/host_tests.py */
#include "a2k/util/img_upload.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t crc32z(const uint8_t *d, size_t n)   /* zlib CRC32, bitwise */
{
	uint32_t c = 0xFFFFFFFFu;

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
	static uint8_t store[64];
	struct a2k_img im = { .buf = store, .cap = sizeof(store) };
	uint8_t d[40];
	uint32_t len, crc;

	for (unsigned int i = 0; i < sizeof(d); i++) {
		d[i] = i * 7 + 1;
	}
	const uint32_t good = crc32z(d, sizeof(d));

	CHECK(crc32z((const uint8_t *)"123456789", 9) == 0xCBF43926u, "crc self-test");
	CHECK(!a2k_img_get(&im, 1, &len, &crc), "empty has no image");
	CHECK(a2k_img_begin(&im, 0, 10, 0) == -EINVAL, "kind 0");
	CHECK(a2k_img_begin(&im, 1, 0, 0) == -EINVAL, "len 0");
	CHECK(a2k_img_begin(&im, 1, 65, 0) == -EFBIG, "len > cap");
	CHECK(a2k_img_put(&im, d, 1) == -EPROTO, "put without begin");
	CHECK(a2k_img_end(&im, crc32z) == -EPROTO, "end without begin");

	CHECK(a2k_img_begin(&im, 2, sizeof(d), good) == 0, "begin");
	CHECK(a2k_img_put(&im, d, 25) == 0 && a2k_img_put(&im, d + 25, 15) == 0, "put chunks");
	CHECK(a2k_img_end(&im, crc32z) == 0, "end ok");
	const uint8_t *p = a2k_img_get(&im, 2, &len, &crc);

	CHECK(p == store && len == sizeof(d) && crc == good && !memcmp(p, d, len), "get kind 2");
	CHECK(!a2k_img_get(&im, 1, &len, &crc), "other kind not served");

	CHECK(a2k_img_begin(&im, 1, 10, 0) == 0, "new begin");
	CHECK(!a2k_img_get(&im, 2, &len, &crc), "begin drops the old image");
	CHECK(a2k_img_put(&im, d, 11) == -ENOSPC, "too many bytes");
	CHECK(a2k_img_put(&im, d, 1) == -EPROTO, "upload closed after overflow");

	CHECK(a2k_img_begin(&im, 1, sizeof(d), good) == 0 && a2k_img_put(&im, d, 30) == 0, "short upload");
	CHECK(a2k_img_end(&im, crc32z) == -EMSGSIZE, "short end");
	CHECK(!a2k_img_get(&im, 1, &len, &crc), "short not served");

	CHECK(a2k_img_begin(&im, 1, sizeof(d), good ^ 1) == 0 && a2k_img_put(&im, d, sizeof(d)) == 0, "bad crc upload");
	CHECK(a2k_img_end(&im, crc32z) == -EBADMSG, "bad crc end");
	CHECK(!a2k_img_get(&im, 1, &len, &crc), "bad crc not served");

	printf(s_fail ? "test_img_upload: %d FAIL\n" : "test_img_upload: PASS\n", s_fail);
	return s_fail != 0;
}
