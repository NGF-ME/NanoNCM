# NetEase — NanoNCM's player app (LVGL)
NAME := netease
KIND := app
OUT  := $(CURDIR)/build
NANONCM := $(abspath $(CURDIR)/../..)
NANONET ?= $(abspath $(NANONCM)/../NanoNET)
SRCS := $(CURDIR)/netease.c $(NANONCM)/apps/common/ncm_client.c $(NANONCM)/apps/common/nn_font.c \
        $(NANONET)/client/nanonet_client.c $(NANONCM)/common/jscan.c
DEFS := -I$(NANONCM)/apps/common -I$(NANONCM)/include -I$(NANONCM)/common \
        -I$(NANONET)/include -I$(NANONET)/client
include $(NANONET)/platform/mk/nano.mk
