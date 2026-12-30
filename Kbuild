XONE_WIRED ?= 1
# 1: run the wireless dongles on mt76x2u and xone_mtnet by default, instead of on
# xone_dongle and Microsoft's firmware. Needs the setup in install/mtnet/ too.
XONE_MTNET ?= 0

xone_gip-y := bus/bus.o bus/protocol.o auth/auth.o auth/crypto.o driver/common.o
xone_wired-y := transport/wired.o
xone_dongle-y := transport/dongle.o transport/mt76.o
xone_mtnet-y := transport/mtnet.o
xone_gip_gamepad-y := driver/gamepad.o
xone_gip_headset-y := driver/headset.o
xone_gip_chatpad-y := driver/chatpad.o
xone_gip_madcatz_strat-y := driver/madcatz_strat.o
xone_gip_madcatz_glam-y := driver/madcatz_glam.o
xone_gip_pdp_jaguar-y := driver/pdp_jaguar.o

obj-m := xone_gip.o \
	xone_dongle.o \
	xone_mtnet.o \
	xone_gip_gamepad.o \
	xone_gip_headset.o \
	xone_gip_chatpad.o \
	xone_gip_madcatz_strat.o \
	xone_gip_madcatz_glam.o \
	xone_gip_pdp_jaguar.o

ifeq ($(XONE_WIRED),1)
obj-m += xone_wired.o
endif

ifeq ($(XONE_MTNET),1)
CFLAGS_transport/dongle.o += -DXONE_MTNET_DEFAULT
CFLAGS_transport/mtnet.o += -DXONE_MTNET_DEFAULT
endif

# only the protocol code and its tests, see tests/gip_test.c
ifeq ($(XONE_TEST),1)
xone_gip_test-y := tests/gip_test.o
obj-m := xone_gip.o xone_gip_test.o
endif
