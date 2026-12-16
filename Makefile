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
RT_SRCS  := src/log.c src/rom.c src/overlays.c src/tlb.c src/sched.c src/os.c src/perf.c src/game.c src/trace.c src/prof.c src/gfx.c src/native_math.c src/audio.c src/audio_hle.c src/aout.c src/snap.c src/lobby.c src/net.c
# The audio microcode, recompiled (rsp/aspMain.cpp, from the ROM: not in git) on src/rsp/librecomp/rsp.hpp.
ASP_SRC  := $(RECOMP)/rsp/aspMain.cpp
CXX_FLAGS := -fno-exceptions -fno-rtti -fno-strict-aliasing -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable -Isrc/rsp -Isrc
INCS     := -Iinclude -I$(GEN) -I$(RECOMP)/src/game -Isrc

# Generated code: -fno-strict-aliasing (RDRAM is accessed through casts of a byte pointer), NDEBUG
# removes the recompiler's per-instruction float-register asserts.
GEN_FLAGS := -fno-strict-aliasing -DNDEBUG -w -include include/mt_decls.h -DMT_XFORM=$(XFORM)
RT_FLAGS  := -fno-strict-aliasing -Wall -Wno-unused-function -DMT_BUILD_ID='"$(BUILD_ID)"' $(EXTRA)
# LOG=0: no log.txt (the released EBOOTs: make release). Lines are not even formatted; an error's
# text still reaches the error screen. Development keeps LOG=1: every gate reads the log (docs/LOG.md).
LOG ?= 1
ifeq ($(LOG),0)
RT_FLAGS  += -DMT_NOLOG=1
endif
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
# PSP. Otherwise the renderer is compiled as in the normal build (-O2: compiled for size, -Os, it
# was 60% slower on the PSP, 2026-12-11), so its time split matches the normal build's.
ifeq ($(PROF_GFX),1)
$(PSP_OUT)/rt/gfx.o: RT_FLAGS += $(GFX_PROF_FLAGS)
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
PSP_LIBS := -lpspnet_adhocctl -lpspnet_adhoc -lpspnet -lpspwlan -lpspgu -lpspdebug -lpspctrl -lpspdisplay -lpspge -lpsppower -lpsputility -lpspaudio -lm

.PHONY: all psp host run-host gen size clean eboot-rom
all: psp
psp: $(PSP_OUT)/EBOOT.PBP $(PSP_OUT)/mt_me.prx

# mt_me.prx: the kernel module that starts the Media Engine (tools/me). Packed inside EBOOT.PBP
# (DATA.PSAR entry MEK1): the EBOOT is the only file to copy.
# Linked without crt0 (its start-up makes user-mode syscalls, which fail in kernel mode).
ME_CFLAGS := -O2 -G0 -Wall -I$(PSPSDK)/include -D_PSP_FW_VERSION=600
$(PSP_OUT)/me/%.o: tools/me/% src/me_share.h
	@mkdir -p $(dir $@)
	$(PSP_CC) $(ME_CFLAGS) -c $< -o $@
$(PSP_OUT)/mt_me.prx: $(PSP_OUT)/me/mek.c.o $(PSP_OUT)/me/me_stub.S.o $(PSP_OUT)/me/exc.S.o
	$(PSP_CC) -specs=$(PSPSDK)/lib/prxspecs -Wl,-q,-T$(PSPSDK)/lib/linkfile.prx -Wl,-zmax-page-size=128 -nostdlib -nostartfiles \
	    $(PSPSDK)/lib/prxexports.o $^ -L$(PSPSDK)/lib -lpspmodinfo -lpspkernel -lgcc -o $(PSP_OUT)/me/mt_me.elf
	$(PSPDEV)/bin/psp-fixup-imports $(PSP_OUT)/me/mt_me.elf
	$(PSPDEV)/bin/psp-prxgen $(PSP_OUT)/me/mt_me.elf $@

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

$(PSP_OUT)/rt/game.o $(PSP_OUT)/rt/prof.o $(PSP_OUT)/rt/net.o: $(BUILD_ID_FILE)
$(PSP_OUT)/rt/xlat_psp.o: src/xlat_psp.S
	@mkdir -p $(dir $@)
	$(PSP_CC) -c $< -o $@

PSP_CXX := $(PSPDEV)/bin/psp-g++
PSP_ASP_OBJS := $(PSP_OUT)/rt/audio_rsp.o $(PSP_OUT)/rt/aspMain.o
$(PSP_OUT)/rt/audio_rsp.o: src/audio_rsp.cpp src/audio_rsp.h src/rsp/librecomp/rsp.hpp
	@mkdir -p $(dir $@)
	$(PSP_CXX) $(PSP_CFLAGS) $(CXX_FLAGS) -c $< -o $@
$(PSP_OUT)/rt/aspMain.o: $(ASP_SRC) src/rsp/librecomp/rsp.hpp
	@mkdir -p $(dir $@)
	$(PSP_CXX) $(PSP_CFLAGS) $(CXX_FLAGS) -c $< -o $@

$(PSP_OUT)/mt.elf: $(PSP_GEN_OBJS) $(PSP_RT_OBJS) $(PSP_ASP_OBJS)
	$(PSP_CC) $(PSP_LDFLAGS) -o $@ $^ $(PSP_LIBS)
	$(PSPDEV)/bin/psp-fixup-imports $@

$(PSP_OUT)/mt.prx: $(PSP_OUT)/mt.elf
	$(PSPDEV)/bin/psp-prxgen $< $@

TITLE ?= Mario Tennis
$(PSP_OUT)/PARAM.SFO:
	@mkdir -p $(dir $@)
	$(PSPDEV)/bin/mksfoex -d MEMSIZE=1 "$(TITLE)" $@

$(PSP_OUT)/data.psar: tools/make_psar.py $(PSP_OUT)/mt_me.prx
	python3 tools/make_psar.py --mek $(PSP_OUT)/mt_me.prx -o $@

$(PSP_OUT)/EBOOT.PBP: $(PSP_OUT)/mt.prx $(PSP_OUT)/PARAM.SFO $(PSP_OUT)/data.psar
	$(PSPDEV)/bin/pack-pbp $@ $(PSP_OUT)/PARAM.SFO art/ICON0.PNG NULL NULL art/PIC1.PNG NULL $(PSP_OUT)/mt.prx $(PSP_OUT)/data.psar
	@ls -lh $@

# Same program, the ROM packed as DATA.PSAR entry ROM1. Contains Nintendo's game: personal use only.
$(PSP_OUT)/data-rom.psar: tools/make_psar.py $(PSP_OUT)/mt_me.prx
	python3 tools/make_psar.py --rom "$(ROM)" --mek $(PSP_OUT)/mt_me.prx -o $@
$(PSP_OUT)/with-rom/EBOOT.PBP: $(PSP_OUT)/mt.prx $(PSP_OUT)/PARAM.SFO $(PSP_OUT)/data-rom.psar
	@mkdir -p $(dir $@)
	$(PSPDEV)/bin/pack-pbp $@ $(PSP_OUT)/PARAM.SFO $(ART_ICON0) NULL NULL $(ART_PIC1) NULL $(PSP_OUT)/mt.prx $(PSP_OUT)/data-rom.psar
	@ls -lh $@
# XMB icon (144x80) and background (480x272). The shareable EBOOT: the original art in art/ (tools/
# make_art.sh draws it from the SVGs). The personal build: local-art/ (not in git) when it is there.
ART_ICON0 := $(if $(wildcard local-art/ICON0.PNG),local-art/ICON0.PNG,art/ICON0.PNG)
ART_PIC1  := $(if $(wildcard local-art/PIC1.PNG),local-art/PIC1.PNG,art/PIC1.PNG)

eboot-rom: $(PSP_OUT)/with-rom/EBOOT.PBP

# The released EBOOTs, no log (LOG=0), apart from the development build: build/release/EBOOT.PBP (asks
# for the ROM; the one to share) and build/release/with-rom/EBOOT.PBP (the ROM inside: personal use).
release:
	$(MAKE) psp eboot-rom LOG=0 PSP_OUT=build/release
.PHONY: release

size: $(PSP_OUT)/mt.elf
	$(PSPDEV)/bin/psp-size $<

# ---------------------------------------------------------------- desktop test build
HOST_OUT ?= build/host
HOST_CC  := cc
HOST_GEN_OBJS := $(patsubst $(GEN_IN)/%.c,$(HOST_OUT)/gen/%.o,$(GEN_C))
HOST_RT_OBJS  := $(patsubst src/%.c,$(HOST_OUT)/rt/%.o,$(RT_SRCS) src/plat_host.c src/gfx_sw.c)

$(HOST_OUT)/gen/%.o: $(GEN_IN)/%.c include/*.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -O1 $(GEN_FLAGS) $(HOST_MEMCK) $(HOST_PROF_FLAGS) $(INCS) -c $< -o $@

$(HOST_OUT)/rt/game.o $(HOST_OUT)/rt/prof.o $(HOST_OUT)/rt/net.o: $(BUILD_ID_FILE)
# Native float routines: no fused multiply-add (the N64 rounds after every operation).
$(HOST_OUT)/rt/native_math.o $(PSP_OUT)/rt/native_math.o: RT_FLAGS += -ffp-contract=off -DMT_NATIVE=$(NATIVE)
$(HOST_OUT)/rt/%.o: src/%.c src/*.h include/*.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -O1 -g -DMT_HOST $(HOST_SAN) $(HOST_MEMCK) $(RT_FLAGS) $(INCS) -c $< -o $@

HOST_ASP_OBJS := $(HOST_OUT)/rt/audio_rsp.o $(HOST_OUT)/rt/aspMain.o
$(HOST_OUT)/rt/audio_rsp.o: src/audio_rsp.cpp src/audio_rsp.h src/rsp/librecomp/rsp.hpp
	@mkdir -p $(dir $@)
	c++ -std=c++17 -O2 -g -DMT_HOST $(CXX_FLAGS) -c $< -o $@
$(HOST_OUT)/rt/aspMain.o: $(ASP_SRC) src/rsp/librecomp/rsp.hpp
	@mkdir -p $(dir $@)
	c++ -std=c++17 -O2 -g -DMT_HOST $(CXX_FLAGS) -c $< -o $@

$(HOST_OUT)/mt_host: $(HOST_GEN_OBJS) $(HOST_RT_OBJS) $(HOST_ASP_OBJS)
	$(HOST_CC) $(HOST_SAN) -o $@ $^ -lpthread -lm -lz

host: $(HOST_OUT)/mt_host
# The runtime (renderer, audio, OS, loader) with AddressSanitizer and UBSan: a read or write out of
# its buffers stops the run with where it happened (on the PSP it is a crash that switches it off).
host-asan:
	$(MAKE) host HOST_OUT=build/host-asan HOST_SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize=alignment"
.PHONY: host-asan
# The game's own accesses past its RAM (include/recomp.h MT_MEMCHECK): each place logged once
# ("MEMCK" lines), the access sent to the TLB trash page. The N64 forgives them; the PSP may not.
host-memck:
	$(MAKE) host HOST_OUT=build/host-memck HOST_MEMCK=-DMT_MEMCHECK
.PHONY: host-memck
# The game's float divisions by zero, each place logged once (FDIV0 lines; include/recomp.h DIV_S):
# harmless on the N64 and the Mac (inf), they stopped the PSP while its FPU traps were on (src/plat_psp.c
# fpu_no_traps). Any build also logs, with MT_FPE=1, every switch of a game thread after an operation the
# PSP's FPU traps on by default (FPE lines, src/sched.c).
host-divchk:
	$(MAKE) host HOST_OUT=build/host-divchk HOST_MEMCK=-DMT_DIVCHK
.PHONY: host-divchk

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
# MarioTennisRecomp's mt.us.toml stays as upstream has it: tools/port_toml.py writes build/mt.port.toml
# from it plus the port's own hooks (recomp/hooks.toml), and N64Recomp reads that.
gen:
	cd $(RECOMP) && $(PY) tools/gen_symbols.py "$(ROM)" && $(PY) tools/check_branches.py | tail -1 && \
	  $(PY) tools/find_spins.py | tail -1 && rm -rf RecompiledFuncs && mkdir RecompiledFuncs && \
	  $(PY) -I $(CURDIR)/tools/port_toml.py mt.us.toml $(CURDIR)/recomp/hooks.toml $(CURDIR)/build/mt.port.toml && \
	  $(N64RECOMP)/N64Recomp $(CURDIR)/build/mt.port.toml | grep -v '^\[Info\]' || true
	cd $(RECOMP) && $(N64RECOMP)/RSPRecomp aspMain.us.toml

clean:
	rm -rf build
