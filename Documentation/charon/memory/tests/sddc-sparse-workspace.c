// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <errno.h>
#include <string.h>
#include "charon_sddc_delta.h"

int main(void)
{
	u8 base[SDDC_PAGE_SIZE], target[SDDC_PAGE_SIZE], work[SDDC_PAGE_SIZE];
	u8 legacy[SDDC_PAGE_SIZE], output[SDDC_PAGE_SIZE], guard[SDDC_PAGE_SIZE];
	u8 frame[SDDC_MAX_FRAME];
	unsigned int i, len;

	for (i = 0; i < sizeof(base); i++)
		base[i] = (i * 73 + i / 11) & 255;
	memcpy(target, base, sizeof(target));
	target[0] ^= 0x44;
	target[1] ^= 0x51;
	target[97] ^= 0x5c;
	target[sizeof(target) - 1] ^= 0x4e;
	assert(!charon_sddc_encode(base, target, NULL, work, frame, sizeof(frame), &len));
	assert(!charon_sddc_decode(base, NULL, frame, len, work, legacy));
	memcpy(work, base, sizeof(work));
	assert(!charon_sddc_decode_sparse(frame, len, work, output));
	assert(!memcmp(legacy, target, sizeof(target)));
	assert(!memcmp(output, target, sizeof(target)));

	memset(guard, 0xaa, sizeof(guard));
	for (i = 0; i < len; i++) {
		memcpy(work, base, sizeof(work));
		memcpy(output, guard, sizeof(output));
		assert(charon_sddc_decode_sparse(frame, i, work, output) < 0);
		assert(!memcmp(output, guard, sizeof(output)));
	}
	frame[len - 1] ^= 1;
	memcpy(work, base, sizeof(work));
	assert(charon_sddc_decode_sparse(frame, len, work, output) == -EIO);
	assert(!memcmp(output, guard, sizeof(output)));
	assert(!charon_sddc_encode(base, base, NULL, work, frame, sizeof(frame), &len));
	memcpy(work, base, sizeof(work));
	assert(charon_sddc_decode_sparse(frame, len, work, output) == -EOPNOTSUPP);
	assert(!memcmp(output, guard, sizeof(output)));
	return 0;
}
