# Browser simulator: src/app + src/web compiled to WebAssembly with Emscripten.
# The landing page's hero runs it ("Plug it in") from the site's /sim/, where this
# build goes, with sim.js from this folder.
#
#   pio pkg install -e sim          # once: fetches LVGL and libwally into .pio/libdeps/sim
#   make -C web -j                  # -> .pio/build/web/{signer.js,signer.wasm,sim.js,img/,samples/}
#   mkdir -p /tmp/site && cp -rL ../landing/. /tmp/site && cp -r .pio/build/web /tmp/site/sim
#   python3 -m http.server -d /tmp/site
#
# Needs emcc on PATH (emsdk). Same sources and libraries as the sim env in
# platformio.ini, with src/web in place of src/sim.

FW      := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
DEPS    := $(FW)/.pio/libdeps/sim
LVGL    := $(DEPS)/lvgl
WALLY   := $(DEPS)/libwally-core
BOARD   ?= 2
ifeq ($(BOARD),3_5)
OUT     := $(FW)/.pio/build/web_3_5
BOARD_DEFS := -DGOLDFISH_BOARD_RP2350_TOUCH_LCD_3_5
else
OUT     := $(FW)/.pio/build/web
BOARD_DEFS :=
endif
HALLER  := $(FW)/lib/haller/native
HALLER_DEFS := -DHW8_GROUP=2
HALLER_INCS := -I$(HALLER) -I$(HALLER)/int8
HALLER_CFLAGS = $(CFLAGS) $(HALLER_DEFS) $(HALLER_INCS) -O2 -ffp-contract=off
OBJ     := $(OUT)/obj

CC      := emcc
CXX     := em++
OPT     := -O2
DEFS    := -DLV_CONF_INCLUDE_SIMPLE -DWALLY_ABI_NO_ELEMENTS $(BOARD_DEFS)
INCS    := -I$(FW)/include -I$(LVGL) -I$(WALLY)/include -I$(FW)/lib/quirc/src -I$(HALLER) -I$(HALLER)/int8
CFLAGS  := $(OPT) $(DEFS) $(INCS) -MMD -MP   # -MMD: a header change rebuilds what includes it

APP_SRC   := $(filter-out $(FW)/src/app/haller_page.cpp $(FW)/src/app/haller_detector.c,$(wildcard $(FW)/src/app/*.cpp $(FW)/src/app/*.c $(FW)/src/app/fonts/*.c $(FW)/src/app/images/*.c)) $(FW)/src/web/main.cpp
HALLER_SRC := $(HALLER)/int8/hw8.c
WEIGHTS_BIN := $(FW)/.pio/haller/haller-2-board.bin
WEIGHTS_MODEL := $(FW)/.pio/haller/haller-2.bin
WEIGHTS_SRC := $(FW)/src/haller/weights.S
LVGL_SRC  := $(shell find $(LVGL)/src -name '*.c')
QUIRC_SRC := $(wildcard $(FW)/lib/quirc/src/*.c)
WALLY_SRC := $(FW)/lib/wally/wally_amalgamation.c

OBJS := $(patsubst $(FW)/%,$(OBJ)/%.o,$(APP_SRC) $(QUIRC_SRC) $(WALLY_SRC) $(HALLER_SRC) $(WEIGHTS_SRC)) \
        $(patsubst $(DEPS)/%,$(OBJ)/deps/%.o,$(LVGL_SRC))

LDFLAGS := $(OPT) -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=16MB -sSTACK_SIZE=1MB \
           -sMODULARIZE=1 -sEXPORT_NAME=Signer -sENVIRONMENT=web \
           -sEXPORTED_RUNTIME_METHODS=HEAPU8,HEAPU16 -sFILESYSTEM=0

.PHONY: all clean
all: $(OUT)/signer.js $(OUT)/sim.js $(OUT)/img/camera_idle.jpg samples

$(OUT)/signer.js: $(OBJS)
	$(CXX) $(LDFLAGS) $^ -o $@

$(OUT)/sim.js: $(FW)/web/sim.js
	@mkdir -p $(@D)
	cp $< $@

# what the camera sees with no picture picked (sim.js shows it)
$(OUT)/img/%: $(FW)/web/img/%
	@mkdir -p $(@D)
	cp $< $@

SAMPLES := demoseed_happy_gold_fish_12word.png mainpsbt_happy_gold_fish_base64.png \
           multisig_happy_gold_fish_descriptor.png \
           handwritten_page_demo.png
samples: $(addprefix $(OUT)/samples/,$(SAMPLES))
$(OUT)/samples/%: $(FW)/sim/samples/%
	@mkdir -p $(@D)
	cp $< $@

# The version the home screen shows, as version.py writes it for the pio builds.
$(FW)/include/version.h: FORCE
	@v=$$(git -C $(FW) describe --tags --exact-match --match 'v*' 2>/dev/null || git -C $(FW) rev-parse --short=7 HEAD); \
	 if [ -n "$$(git -C $(FW) status --porcelain --untracked-files=no)" ]; then v="$$v+"; fi; \
	 c="#pragma once\n#define FW_VERSION \"$$v\""; \
	 if [ "$$(printf "$$c\n")" != "$$(cat $@ 2>/dev/null)" ]; then printf "$$c\n" > $@; fi
FORCE:

$(OBJ)/src/app/ui.cpp.o: $(FW)/include/version.h

$(OBJ)/%.cpp.o: $(FW)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CFLAGS) -std=gnu++17 -c $< -o $@
$(OBJ)/src/app/haller_detector.c.o: $(FW)/src/app/haller_detector.c
	@mkdir -p $(@D)
	$(CC) $(HALLER_CFLAGS) -c $< -o $@
$(OBJ)/lib/haller/native/%.c.o: $(HALLER)/%.c
	@mkdir -p $(@D)
	$(CC) $(HALLER_CFLAGS) -c $< -o $@
$(OBJ)/src/haller/weights.S.o: $(WEIGHTS_SRC) $(WEIGHTS_BIN) $(WEIGHTS_MODEL)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -x assembler-with-cpp -D__EMSCRIPTEN__ -DHW8_WEIGHTS_FILE=\"$(WEIGHTS_BIN)\" -DHALLER_MODEL_FILE=\"$(WEIGHTS_MODEL)\" -c $< -o $@
$(WEIGHTS_BIN):
	cd $(FW) && if command -v uv >/dev/null 2>&1; then uv run --quiet --with numpy python haller/weights.py --out .pio/haller; else python3 haller/weights.py --out .pio/haller; fi
$(WEIGHTS_MODEL): $(WEIGHTS_BIN)
	@test -f $@
$(OBJ)/%.c.o: $(FW)/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ)/lib/quirc/%.c.o: $(FW)/lib/quirc/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -DQUIRC_MAX_REGIONS=254 -c $< -o $@
$(OBJ)/lib/wally/%.c.o: $(FW)/lib/wally/%.c
	@mkdir -p $(@D)
	$(CC) $(OPT) -DBUILD_MINIMAL -DWALLY_ABI_NO_ELEMENTS -I$(FW)/lib/wally/config -I$(WALLY) -I$(WALLY)/src \
	      -I$(WALLY)/src/ccan -I$(WALLY)/src/secp256k1/include -I$(WALLY)/include -c $< -o $@
$(OBJ)/deps/%.c.o: $(DEPS)/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

-include $(OBJS:.o=.d)

clean:
	rm -rf $(OUT)
