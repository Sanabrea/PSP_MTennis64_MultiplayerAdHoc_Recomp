# Mario Tennis (USA) for PSP -- build of the recompiled game code.
#
#   make gen     regenerate ../MarioTennisRecomp/RecompiledFuncs from the ROM (see NOTES.md)
#   make objs    compile the generated C for the PSP (build/*.o)
#   make size    code size of the compiled game
#
# Nothing generated from the ROM is ever committed: RecompiledFuncs/, build_assets/ and
# rsp/aspMain.cpp live in the (git-ignored) MarioTennisRecomp checkout, the ROM next to this folder.

ROOT     := $(abspath ..)
RECOMP   := $(ROOT)/MarioTennisRecomp
N64RECOMP:= $(ROOT)/N64Recomp/build
GEN      := $(RECOMP)/RecompiledFuncs
ROM      ?= $(ROOT)/Mario Tennis (USA).z64
PY       ?= $(ROOT)/.venv/bin/python

CC       := $(HOME)/pspdev/bin/psp-gcc
SIZE     := $(HOME)/pspdev/bin/psp-size
# -fno-strict-aliasing: the generated code reads and writes RDRAM through casts of a byte pointer.
# Implicit declarations stay warnings until the runtime declares the libultra replacements.
CFLAGS   := -O2 -G0 -fno-strict-aliasing -Wno-error=implicit-function-declaration -w \
            -Iinclude -I$(GEN)

GEN_SRCS := $(wildcard $(GEN)/funcs_*.c)
GEN_OBJS := $(patsubst $(GEN)/%.c,build/%.o,$(GEN_SRCS))

.PHONY: gen objs size clean
objs: $(GEN_OBJS)

build/%.o: $(GEN)/%.c include/recomp.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build:
	mkdir -p build

gen:
	cd $(RECOMP) && $(PY) tools/gen_symbols.py "$(ROM)" && $(PY) tools/check_branches.py | tail -1 && \
	  $(PY) tools/find_spins.py | tail -1 && rm -rf RecompiledFuncs && mkdir RecompiledFuncs && \
	  $(N64RECOMP)/N64Recomp mt.us.toml | grep -v '^\[Info\]' || true
	cd $(RECOMP) && $(N64RECOMP)/RSPRecomp aspMain.us.toml

size: objs
	$(SIZE) -t $(GEN_OBJS) | tail -1

clean:
	rm -rf build
