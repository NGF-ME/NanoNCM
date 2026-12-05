# NanoNCM service image: NetEase Cloud Music API client, streaming player,
# song cache and downloads -> service/build/nanoncm.hbapp. Runs on NanoNET.
NAME := nanoncm
KIND := service
OUT  := $(CURDIR)/build
NANONCM := $(abspath $(CURDIR)/..)
NANONET ?= $(abspath $(NANONCM)/../NanoNET)
include $(NANONET)/platform/mk/paths.mk
MBED ?= $(TP)/mbedtls

MBED_SRCS := $(addprefix $(MBED)/library/, aes.c md5.c bignum.c bignum_core.c base64.c \
    platform.c platform_util.c constant_time.c)

SRC  := $(CURDIR)/src
SRCS := $(wildcard $(SRC)/*.c) $(wildcard $(SRC)/net/*.c) $(wildcard $(SRC)/ncm/*.c) \
        $(filter-out %/decode.c,$(wildcard $(SRC)/player/*.c)) $(NANONCM)/common/jscan.c \
        $(MBED_SRCS)
DEFS := -I$(NANONCM)/include -I$(NANONCM)/common -I$(NANONET)/include -I$(SRC) -I$(SRC)/net -I$(SRC)/ncm \
        -I$(SRC)/player -I$(TP)/minimp3 -I$(TP)/dr_libs -I$(MBED)/include \
        '-DMBEDTLS_CONFIG_FILE="mbedtls_config_ncm.h"' \
        -Wno-unused-function -Wno-missing-field-initializers -Wno-implicit-fallthrough
FP_SRCS := $(SRC)/player/decode.c
include $(NANONET)/platform/mk/nano.mk
