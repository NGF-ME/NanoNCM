# NanoNCM — `make` builds the service, the app and the CJK font asset;
# `make dist` stages packages/ (NanoNCM + the NanoNET it needs).
NANONET ?= $(abspath $(CURDIR)/../NanoNET)
export NANONET
PYTHON ?= $(firstword $(wildcard $(NANONET)/third_party/NanoApps/.venv/bin/python $(NANONET)/../third_party/NanoApps/.venv/bin/python) python3)

FONT  := assets/fonts/DroidSansFallback.ttf
ASSET := assets/build/cjk16.bin

.PHONY: all service app assets nanonet dist clean
all: service app assets

service:
	$(MAKE) -C service

app:
	$(MAKE) -C apps/netease

assets: $(ASSET)
$(ASSET): $(FONT) tools/mkfont.py
	@mkdir -p $(dir $@)
	$(PYTHON) tools/mkfont.py $(FONT) 16 $@

nanonet:
	$(MAKE) -C $(NANONET)

dist: all nanonet
	$(PYTHON) tools/dist.py

clean:
	$(MAKE) -C service clean
	$(MAKE) -C apps/netease clean
	rm -rf assets/build
