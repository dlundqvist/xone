KVERSION := $(shell uname -r)
KDIR := /lib/modules/${KVERSION}/build
MAKEFLAGS+="-j $(shell nproc)"

default: clean
	$(MAKE) -C $(KDIR) M=$$PWD

debug: clean
	$(MAKE) -C $(KDIR) M=$$PWD ccflags-y="-Og -g3 -DDEBUG"

clean:
	$(MAKE) -C $(KDIR) M=$$PWD clean

unload:
	./modules_load.sh unload

load: unload
	./modules_load.sh

test:
	$(MAKE) debug &&\
		$(MAKE) load
	$(MAKE) clean

remove: clean
	./uninstall.sh

# XONE_MTNET=1 runs the dongle on mt76x2u, which needs no firmware from Microsoft
ifeq ($(XONE_MTNET),1)
INSTALL_ARGS := --mtnet
INSTALL_FIRMWARE := true
else
INSTALL_ARGS :=
INSTALL_FIRMWARE := ./install/firmware.sh --skip-disclaimer
endif

install: clean
	./install.sh $(INSTALL_ARGS)
	$(INSTALL_FIRMWARE)

install-dongle: clean
	./install.sh --dongle-only $(INSTALL_ARGS)
	$(INSTALL_FIRMWARE)

install-debug: clean
	./install.sh --debug $(INSTALL_ARGS)
	$(INSTALL_FIRMWARE)
