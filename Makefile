# dcamp - build with `make`, install with `sudo make install`.
# Requires only a C11 compiler, GNU make and the libc headers.

NAME    := dcamp
VERSION := 1.11.0
PREFIX  ?= /usr/local
DESTDIR ?=
CC      ?= cc
BUILD   ?= build
OPT     ?= -O3

# `make NATIVE=1` tunes the binary for the CPU it is built on.
ifeq ($(NATIVE),1)
OPT += -march=native
endif

ARCH := $(firstword $(subst -, ,$(shell $(CC) -dumpmachine)))

HARDEN   := -fstack-protector-strong -fPIE
FORTIFY  := -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
SECTIONS := -ffunction-sections -fdata-sections
BASE     := $(OPT) -g1 $(HARDEN) $(FORTIFY) $(SECTIONS) -pthread -MMD -MP $(SAN)

APP_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wshadow -Wvla \
              -Wstrict-prototypes -Wpointer-arith \
              -DAPP_NAME='"$(NAME)"' -DAPP_VERSION='"$(VERSION)"' \
              -isystem third_party/miniaudio -isystem third_party/opusfile/include \
              -isystem third_party/opus/include -isystem third_party/ogg/include \
              -isystem third_party/config -isystem third_party/stb \
              -isystem third_party/dr_libs

LIB_CFLAGS := -std=gnu11 -w -DHAVE_CONFIG_H -Ithird_party/config \
              -Ithird_party/ogg/include -Ithird_party/opus/include \
              -Ithird_party/opus -Ithird_party/opus/celt \
              -Ithird_party/opus/silk -Ithird_party/opus/silk/float \
              -Ithird_party/opusfile/include -Ithird_party/miniaudio

LDFLAGS_ALL := -pie -Wl,--gc-sections -Wl,-z,relro -Wl,-z,now -Wl,--as-needed \
               -pthread $(SAN) $(LDFLAGS)
LDLIBS      := -lm -ldl

# ---------------------------------------------------------------- sources ---

APP_SRC  := $(wildcard src/*.c)
OPUS     := third_party/opus
LIB_SRC  := $(wildcard third_party/config/*.c) $(wildcard third_party/ogg/src/*.c) \
            $(wildcard third_party/opusfile/src/*.c) \
            $(wildcard $(OPUS)/src/*.c) $(wildcard $(OPUS)/celt/*.c) \
            $(wildcard $(OPUS)/silk/*.c) $(wildcard $(OPUS)/silk/float/*.c)

ifeq ($(ARCH),x86_64)
X86_SRC  := $(wildcard $(OPUS)/celt/x86/*.c) $(wildcard $(OPUS)/silk/x86/*.c) \
            $(wildcard $(OPUS)/silk/float/x86/*.c)
LIB_SRC  += $(X86_SRC)
endif

APP_OBJ  := $(APP_SRC:%.c=$(BUILD)/%.o)
LIB_OBJ  := $(LIB_SRC:%.c=$(BUILD)/%.o)
CORE_OBJ := $(filter-out $(BUILD)/src/main.o,$(APP_OBJ))
LIBS     := $(BUILD)/libvendor.a
BIN      := $(BUILD)/$(NAME)
TESTBIN  := $(BUILD)/unit_tests

# ----------------------------------------------------------------- rules ---

.PHONY: all check debug install uninstall clean
.DELETE_ON_ERROR:

all: $(BIN)

$(BIN): $(APP_OBJ) $(LIBS)
	$(CC) $(LDFLAGS_ALL) -o $@ $^ $(LDLIBS)
	@echo "Built $@"

$(LIBS): $(LIB_OBJ)
	@rm -f $@
	@$(AR) rcs $@ $^

$(BUILD)/src/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(BASE) $(APP_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/tests/%.o: tests/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(BASE) $(APP_CFLAGS) $(CFLAGS) -Isrc -c -o $@ $<

$(BUILD)/third_party/%.o: third_party/%.c Makefile
	@mkdir -p $(@D)
	@echo "CC $<"
	@$(CC) $(BASE) $(LIB_CFLAGS) $(CFLAGS) $(ISA) -c -o $@ $<

# The signal processing in the visualizer is safe to reorder and vectorize.
$(BUILD)/src/fft.o: OPT += -ffast-math

# libopus picks these kernels at run time, so only they may use newer ISAs.
$(BUILD)/$(OPUS)/%_sse4_1.o: ISA := -msse4.1
$(BUILD)/$(OPUS)/%_avx2.o:   ISA := -mavx2 -mfma
$(BUILD)/$(OPUS)/%_avx.o:    ISA := -mavx2 -mfma

$(TESTBIN): $(BUILD)/tests/unit_tests.o $(CORE_OBJ) $(LIBS)
	$(CC) $(LDFLAGS_ALL) -o $@ $^ $(LDLIBS)

check: $(TESTBIN)
	$(TESTBIN)

# AddressSanitizer + UndefinedBehaviorSanitizer build in its own directory.
debug:
	$(MAKE) BUILD=$(BUILD)-debug OPT="-O1 -fno-omit-frame-pointer" FORTIFY= \
	        SAN="-fsanitize=address,undefined" all

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(PREFIX)/bin/$(NAME)
	install -Dm644 docs/$(NAME).1 $(DESTDIR)$(PREFIX)/share/man/man1/$(NAME).1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(NAME) \
	      $(DESTDIR)$(PREFIX)/share/man/man1/$(NAME).1

clean:
	rm -rf $(BUILD) $(BUILD)-debug

-include $(APP_OBJ:.o=.d) $(LIB_OBJ:.o=.d) $(BUILD)/tests/unit_tests.d
