# Mario Tennis (USA) for PSP.
#
#   make gen        regenerate ../MarioTennisRecomp/RecompiledFuncs from the ROM (see NOTES.md)
#   make            PSP build: build/psp/EBOOT.PBP (asks for the ROM next to it; safe to share)
#   make eboot-rom  PERSONAL build with your ROM inside: build/psp/with-rom/EBOOT.PBP (never share it)
#   make host       desktop test build: build/host/mt_host (see src/plat_host.c), then `make run-host`
#
# Nothing generated from the ROM is committed: RecompiledFuncs/, build_assets/ and rsp/aspMain.cpp
# live in the (git-ignored) MarioTennisRecomp checkout, the ROM next to this folder.

ROOT     := $(abspath ..)
RECOMP   := $(ROOT)/MarioTennisRecomp
N64RECOMP:= $(ROOT)/N64Recomp/build
GEN      ?= $(RECOMP)/RecompiledFuncs
ROM      ?= $(ROOT)/Mario Tennis (USA).z64
PY       ?= $(ROOT)/.venv/bin/python
PSPDEV   ?= $(HOME)/pspdev
PSPSDK   := $(PSPDEV)/psp/sdk
export PATH := $(PSPDEV)/bin:$(PATH)

BUILD_ID := $(shell git describe --always --dirty 2>/dev/null || echo dev)
# game.c and prof.c print the build id. build/build-id.txt is rewritten only when the id changes (a
# commit) and those two objects depend on it, so a log never shows the id of an older commit.
BUILD_ID_FILE := build/build-id.txt
$(shell mkdir -p build && (test "$$(cat $(BUILD_ID_FILE) 2>/dev/null)" = '$(BUILD_ID)' || echo '$(BUILD_ID)' > $(BUILD_ID_FILE)))
GEN_SRCS := $(wildcard $(GEN)/funcs_*.c)
# XFORM=1 (default): N64 registers as 32-bit locals (tools/regs_local.py). XFORM=0: N64Recomp's
# output as is (64-bit registers in memory), kept to check that both leave the same game RAM.
XFORM    ?= 1
# NATIVE=1 (with XFORM=1): the hot float routines of src/native_math.c replace their recompiled code.
# NATIVE=0 builds without them, for A/B checks (give it its own XF_DIR and HOST_OUT/PSP_OUT).
NATIVE   ?= $(XFORM)
XF_DIR   := build/xform/$(notdir $(GEN))
ifeq ($(XFORM),1)
GEN_IN   := $(XF_DIR)
else
GEN_IN   := $(GEN)
endif
GEN_C    := $(patsubst $(GEN)/%.c,$(GEN_IN)/%.c,$(GEN_SRCS))
RT_SRCS  := src/log.c src/rom.c src/overlays.c src/tlb.c src/sched.c src/os.c src/perf.c src/game.c src/trace.c src/prof.c src/gfx.c src/native_math.c
INCS     := -Iinclude -I$(GEN) -I$(RECOMP)/src/game -Isrc

# Generated code: -fno-strict-aliasing (RDRAM is accessed through casts of a byte pointer), NDEBUG
# removes the recompiler's per-instruction float-register asserts.
GEN_FLAGS := -fno-strict-aliasing -DNDEBUG -w -include include/mt_decls.h -DMT_XFORM=$(XFORM)
RT_FLAGS  := -fno-strict-aliasing -Wall -Wno-unused-function -DMT_BUILD_ID='"$(BUILD_ID)"' $(EXTRA)
# PROF=1: profiling build (src/prof.c). Only the game's functions get entry/exit hooks.
PROF      ?= 0
ifeq ($(PROF),1)
PSP_PROF_FLAGS  := -finstrument-functions -finstrument-functions-exclude-file-list=include/,src/
HOST_PROF_FLAGS := -finstrument-functions-after-inlining
RT_FLAGS  += -DMT_PROF=1
endif
# The renderer's own functions too (the PSP's log split its time only by phase): every function of
# src/gfx.c except the tiny inline helpers (each hook costs about as much as they do).
ifeq ($(PROF),1)
GFX_PROF_FLAGS := -finstrument-functions -finstrument-functions-exclude-file-list=include/,pspsdk,/psp/ \
                  -finstrument-functions-exclude-function-list=P32,P16,P8,chk,f2b,npow2,gi_rowbytes,tl_over,push3,emit,ge_index,to5551,c5551,rgba,T32,T8,map_x,map_y,for_rect_tile,gi_cur_idle,fnv_words,vfpu_xform,fs_known,scr_slot,is_screen_addr,texel,cc_pixel,vtx_codes,plane_dist
# The renderer's own functions hooked too only with PROF_GFX=1: the hooks made it 75% slower on the
# PSP. The profiling build instead compiles the renderer for size (-Os, 78 KB of code instead of
# 100 KB, the PSP's instruction cache is 16 KB): a speed experiment against the normal build.
ifeq ($(PROF_GFX),1)
$(PSP_OUT)/rt/gfx.o: RT_FLAGS += $(GFX_PROF_FLAGS)
else
$(PSP_OUT)/rt/gfx.o: RT_FLAGS += -Os -DMT_GFX_OS=1
endif
endif

# ---------------------------------------------------------------- PSP
PSP_CC   := $(PSPDEV)/bin/psp-gcc
PSP_OUT  ?= build/psp
PSP_CFLAGS := -O2 -G0 -I$(PSPSDK)/include -D_PSP_FW_VERSION=600
PSP_GEN_OBJS := $(patsubst $(GEN_IN)/%.c,$(PSP_OUT)/gen/%.o,$(GEN_C))
PSP_RT_OBJS  := $(patsubst src/%.c,$(PSP_OUT)/rt/%.o,$(RT_SRCS) src/plat_psp.c src/gfx_gu.c) $(PSP_OUT)/rt/xlat_psp.o
PSP_LDFLAGS := -specs=$(PSPSDK)/lib/prxspecs -Wl,-q,-T$(PSPSDK)/lib/linkfile.prx -Wl,-zmax-page-size=128 \
               $(PSPSDK)/lib/prxexports.o -L$(PSPSDK)/lib -L$(PSPDEV)/psp/lib
PSP_LIBS := -lpspgu -lpspdebug -lpspctrl -lpspdisplay -lpspge -lpsppower -lpsputility -lm

.PHONY: all psp host run-host gen size clean eboot-rom
all: psp
psp: $(PSP_OUT)/EBOOT.PBP

$(XF_DIR)/%.c: $(GEN)/%.c tools/regs_local.py
	@mkdir -p $(dir $@)
	python3 tools/regs_local.py $< $@ $(if $(filter 1,$(NATIVE)),,--no-native)
.PRECIOUS: $(XF_DIR)/%.c

# -mno-check-zero-division: the N64 does not trap on a zero divisor (MT_DIV32 handles it).
$(PSP_OUT)/gen/%.o: $(GEN_IN)/%.c include/*.h
	@mkdir -p $(dir $@)
	$(PSP_CC) $(PSP_CFLAGS) -mno-check-zero-division $(GEN_FLAGS) $(PSP_PROF_FLAGS) $(INCS) -c $< -o $@

$(PSP_OUT)/rt/%.o: src/%.c src/*.h include/*.h
	@mkdir -p $(dir $@)
	$(PSP_CC) $(PSP_CFLAGS) $(RT_FLAGS) $(INCS) -c $< -o $@

$(PSP_OUT)/rt/game.o $(PSP_OUT)/rt/prof.o: $(BUILD_ID_FILE)
$(PSP_OUT)/rt/xlat_psp.o: src/xlat_psp.S
	@mkdir -p $(dir $@)
	$(PSP_CC) -c $< -o $@

$(PSP_OUT)/mt.elf: $(PSP_GEN_OBJS) $(PSP_RT_OBJS)
	$(PSP_CC) $(PSP_LDFLAGS) -o $@ $^ $(PSP_LIBS)
	$(PSPDEV)/bin/psp-fixup-imports $@

$(PSP_OUT)/mt.prx: $(PSP_OUT)/mt.elf
	$(PSPDEV)/bin/psp-prxgen $< $@

TITLE ?= Mario Tennis
$(PSP_OUT)/PARAM.SFO:
	@mkdir -p $(dir $@)
	$(PSPDEV)/bin/mksfoex -d MEMSIZE=1 "$(TITLE)" $@

$(PSP_OUT)/data.psar: tools/make_psar.py
	python3 tools/make_psar.py -o $@

$(PSP_OUT)/EBOOT.PBP: $(PSP_OUT)/mt.prx $(PSP_OUT)/PARAM.SFO $(PSP_OUT)/data.psar
	$(PSPDEV)/bin/pack-pbp $@ $(PSP_OUT)/PARAM.SFO NULL NULL NULL NULL NULL $(PSP_OUT)/mt.prx $(PSP_OUT)/data.psar
	@ls -lh $@

# Same program, the ROM packed as DATA.PSAR entry ROM1. Contains Nintendo's game: personal use only.
$(PSP_OUT)/data-rom.psar: tools/make_psar.py
	python3 tools/make_psar.py --rom "$(ROM)" -o $@
$(PSP_OUT)/with-rom/EBOOT.PBP: $(PSP_OUT)/mt.prx $(PSP_OUT)/PARAM.SFO $(PSP_OUT)/data-rom.psar
	@mkdir -p $(dir $@)
	$(PSPDEV)/bin/pack-pbp $@ $(PSP_OUT)/PARAM.SFO $(ART_ICON0) NULL NULL $(ART_PIC1) NULL $(PSP_OUT)/mt.prx $(PSP_OUT)/data-rom.psar
	@ls -lh $@
# XMB icon (144x80) and background (480x272) for the personal build only, from local-art/ (not in git).
ART_ICON0 := $(if $(wildcard local-art/ICON0.PNG),local-art/ICON0.PNG,NULL)
ART_PIC1  := $(if $(wildcard local-art/PIC1.PNG),local-art/PIC1.PNG,NULL)

eboot-rom: $(PSP_OUT)/with-rom/EBOOT.PBP

size: $(PSP_OUT)/mt.elf
	$(PSPDEV)/bin/psp-size $<

# ---------------------------------------------------------------- desktop test build
HOST_OUT ?= build/host
HOST_CC  := cc
HOST_GEN_OBJS := $(patsubst $(GEN_IN)/%.c,$(HOST_OUT)/gen/%.o,$(GEN_C))
HOST_RT_OBJS  := $(patsubst src/%.c,$(HOST_OUT)/rt/%.o,$(RT_SRCS) src/plat_host.c src/gfx_sw.c)

$(HOST_OUT)/gen/%.o: $(GEN_IN)/%.c include/*.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -O1 $(GEN_FLAGS) $(HOST_PROF_FLAGS) $(INCS) -c $< -o $@

$(HOST_OUT)/rt/game.o $(HOST_OUT)/rt/prof.o: $(BUILD_ID_FILE)
# Native float routines: no fused multiply-add (the N64 rounds after every operation).
$(HOST_OUT)/rt/native_math.o $(PSP_OUT)/rt/native_math.o: RT_FLAGS += -ffp-contract=off -DMT_NATIVE=$(NATIVE)
$(HOST_OUT)/rt/%.o: src/%.c src/*.h include/*.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -O1 -g -DMT_HOST $(RT_FLAGS) $(INCS) -c $< -o $@

$(HOST_OUT)/mt_host: $(HOST_GEN_OBJS) $(HOST_RT_OBJS)
	$(HOST_CC) -o $@ $^ -lpthread -lm -lz

host: $(HOST_OUT)/mt_host

# Trace builds: every game function logs its first call and feeds a per-thread ring of recent calls
# (src/trace.c). Needs the traced code: cd ../MarioTennisRecomp && python tools/make_trace_config.py
# main seg win tlb mod, set output_func_path = "RecompiledFuncs-trace" in mt.trace.toml, run N64Recomp on it.
host-trace:
	$(MAKE) host GEN=$(RECOMP)/RecompiledFuncs-trace HOST_OUT=build/host-trace
psp-trace:
	$(MAKE) psp GEN=$(RECOMP)/RecompiledFuncs-trace PSP_OUT=build/psp-trace
.PHONY: host-trace psp-trace
# Profiling builds: prof.txt at exit, read with tools/prof_report.py.
host-prof:
	$(MAKE) host PROF=1 HOST_OUT=build/host-prof
psp-prof:
	$(MAKE) psp eboot-rom PROF=1 PSP_OUT=build/psp-prof TITLE="Mario Tennis (profiling)"
.PHONY: host-prof psp-prof
run-host: host
	MT_ROM="$(ROM)" ./$(HOST_OUT)/mt_host

# ---------------------------------------------------------------- generated code
gen:
	cd $(RECOMP) && $(PY) tools/gen_symbols.py "$(ROM)" && $(PY) tools/check_branches.py | tail -1 && \
	  $(PY) tools/find_spins.py | tail -1 && rm -rf RecompiledFuncs && mkdir RecompiledFuncs && \
	  $(N64RECOMP)/N64Recomp mt.us.toml | grep -v '^\[Info\]' || true
	cd $(RECOMP) && $(N64RECOMP)/RSPRecomp aspMain.us.toml

clean:
	rm -rf build
