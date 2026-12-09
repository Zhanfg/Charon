# SPDX-License-Identifier: GPL-2.0-only
zram-y	:=	zcomp.o zram_drv.o

obj-$(CONFIG_ZRAM)	+=	zram.o

zram-$(CONFIG_ZRAM_CHARON_SDDC_EXPERIMENTAL) += charon_sddc_delta.o charon_sddc_lz4kd.o charon_sddc_pool.o charon_sddc_observer.o charon_sddc_signature.o charon_sddc_record.o

zram-$(CONFIG_ZRAM_CHARON_SDDC_KUNIT_TEST) += charon_sddc_pool_test.o charon_sddc_record_test.o
