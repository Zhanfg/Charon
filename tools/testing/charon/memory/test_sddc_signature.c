// SPDX-License-Identifier: GPL-2.0-only
#include "charon_sddc_signature.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static u8 a[SDDC_PAGE_SIZE], b[SDDC_PAGE_SIZE];
static u32 rng=118;
static u8 next(void) { rng ^= rng<<13; rng ^= rng>>17; rng ^= rng<<5; return rng; }
int main(void)
{
	struct charon_sddc_signature sa,sb;
	unsigned int i,k;
	for(k=0;k<1000;k++) {
		for(i=0;i<sizeof(a);i++) a[i]=next();
		memcpy(b,a,sizeof(a));
		charon_sddc_signature(a,&sa);
		charon_sddc_signature(b,&sb);
		assert(charon_sddc_similarity(&sa,&sb)==16);
		b[k%sizeof(b)]^=1;
		charon_sddc_signature(b,&sb);
		assert(charon_sddc_similarity(&sa,&sb)==15);
		for(i=0;i<sizeof(b);i++) b[i]=next();
		charon_sddc_signature(b,&sb);
		assert(charon_sddc_similarity(&sa,&sb)<16);
	}
	puts("PASS: 1000 identical / localized edit / independent page cases");
	return 0;
}
