// SPDX-License-Identifier: GPL-2.0-only
#include "charon_sddc_delta.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
static u8 base[SDDC_PAGE_SIZE], page[SDDC_PAGE_SIZE], scratch[SDDC_PAGE_SIZE];
static u8 out[SDDC_PAGE_SIZE], frame[SDDC_MAX_FRAME], saved[SDDC_MAX_FRAME];
static u32 state = 118;
static u8 randbyte(void) { state ^= state<<13; state ^= state>>17; state ^= state<<5; return state; }

/* A test-only RLE callback exercises the codec dispatch contract.
 * Real LZ4KD must be tested on the kernel target, not inferred here. */
static int comp(void *ctx, const u8 *src, u8 *dst, unsigned int *len)
{
	unsigned int i=0,n=0;
	(void)ctx;
	while(i<SDDC_PAGE_SIZE) {
		unsigned int k=1;
		while(k<255 && i+k<SDDC_PAGE_SIZE && src[i+k]==src[i]) k++;
		if(*len-n<2) return -ENOSPC;
		dst[n++]=k;dst[n++]=src[i];i+=k;
	}
	*len=n;return 0;
}
static int decomp(void *ctx,const u8 *src,unsigned int len,u8 *dst)
{
	unsigned int i,n=0;
	(void)ctx;
	if(len%2) return -EINVAL;
	for(i=0;i<len;i+=2) {
		if(!src[i] || src[i]>SDDC_PAGE_SIZE-n) return -EINVAL;
		memset(dst+n,src[i+1],src[i]);n+=src[i];
	}
	return n==SDDC_PAGE_SIZE ? 0 : -EINVAL;
}
static const struct sddc_codec codec={NULL,comp,decomp};
static void intact_failure(unsigned int n) {
	unsigned int i;
	memset(out,0x5a,sizeof(out));
	assert(charon_sddc_decode(base,&codec,frame,n,scratch,out)<0);
	for(i=0;i<sizeof(out);i++) assert(out[i]==0x5a);
}
int main(void)
{
	unsigned int n,i,j,k;
	for(i=0;i<sizeof(base);i++) base[i]=randbyte();
	memcpy(page,base,sizeof(page));
	assert(!charon_sddc_encode(base,page,&codec,scratch,frame,sizeof(frame),&n));
	assert(n==SDDC_HEADER_SIZE);
	assert(!charon_sddc_decode(base,&codec,frame,n,scratch,out));
	assert(!memcmp(page,out,sizeof(page)));
	page[4095]^=0xff;
	assert(!charon_sddc_encode(base,page,&codec,scratch,frame,sizeof(frame),&n));
	assert(n==25);
	assert(!charon_sddc_decode(base,&codec,frame,n,scratch,out));
	assert(!memcmp(page,out,sizeof(page)));
	memcpy(saved,frame,n);
	for(i=0;i<n;i++) { frame[i]^=1; intact_failure(n); memcpy(frame,saved,n); }
	for(i=0;i<n;i++) intact_failure(i);
	base[0]^=1;intact_failure(n);base[0]^=1;
	/* Dense uniform XOR forces callback dispatch. */
	for(i=0;i<sizeof(page);i++) page[i]=base[i]^0x7b;
	assert(!charon_sddc_encode(base,page,&codec,scratch,frame,sizeof(frame),&n));
	assert(frame[4]==1);
	assert(!charon_sddc_decode(base,&codec,frame,n,scratch,out));
	assert(!memcmp(page,out,sizeof(page)));
	/* Random dissimilar pages must fall back to normal compression. */
	for(i=0;i<sizeof(page);i++) page[i]=randbyte();
	assert(charon_sddc_encode(base,page,&codec,scratch,frame,sizeof(frame),&n)==-ENOSPC);
	assert(n==0);
	for(k=0;k<1000;k++) {
		memcpy(page,base,sizeof(page));
		for(j=0;j<32;j++) { i=((unsigned int)randbyte()<<8|randbyte())%SDDC_PAGE_SIZE;page[i]^=randbyte(); }
		assert(!charon_sddc_encode(base,page,&codec,scratch,frame,sizeof(frame),&n));
		assert(!charon_sddc_decode(base,&codec,frame,n,scratch,out));
		assert(!memcmp(page,out,sizeof(page)));
	}
	assert(charon_sddc_encode(base,page,&codec,scratch,frame,SDDC_HEADER_SIZE-1,&n)==-EINVAL);
	puts("PASS: alias, sparse/dense delta, fallback, corruption, truncation, wrong base, 1000 random round trips");
	return 0;
}
