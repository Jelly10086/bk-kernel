# SPDX-License-Identifier: GPL-2.0-only
zram-y	:=	zcomp.o zram_drv.o
zram-$(CONFIG_CRYPTO_LZO) += backend_lzo.o
zram-$(CONFIG_CRYPTO_LZ4) += backend_lz4.o
zram-$(CONFIG_CRYPTO_ZSTD) += backend_zstd.o

obj-$(CONFIG_ZRAM)	+=	zram.o
