# Ballast build
#   make              -> native build (Linux/WSL) into build/host/   (development)
#   make qnx          -> cross-build for QNX 8.0 x86_64 into build/qnx-x86_64/ (needs qnxsdp-env.sh sourced)
#   make qnx ARCH=aarch64le
#   make test         -> unit tests (DSP, net)

ARCH    ?= x86_64
CSTD     = -std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
WARN     = -Wall -Wextra -Wno-unused-parameter
OPT      = -O2 -g

COMMON   = target/common/shm.c target/common/rt.c target/common/ctlmsg.c
DSP      = target/dsp/dsp.c target/dsp/comtrade.c
NET      = $(wildcard target/ops/net/*.c)

PROGS    = ballast-plant ballast-rec ballast-ctl ballast-ops ballast-pmu

ifeq ($(TARGET),qnx)
  PROGS  += ballast-dev
  CC      = qcc -Vgcc_nto$(ARCH)
  OUT     = build/qnx-$(ARCH)
  LDLIBS  = -lm -lsocket
  CFLAGS  = $(CSTD) $(WARN) $(OPT) -D_QNX_SOURCE
else
  CC     ?= gcc
  OUT     = build/host
  LDLIBS  = -lm -lpthread -lrt
  CFLAGS  = $(CSTD) $(WARN) $(OPT)
endif

# every program depends on every shared header (shm layout must match across processes)
HDRS     = $(wildcard target/common/*.h target/dsp/*.h target/ops/net/*.h)
SRCS     = $(filter %.c,$^)

all: $(addprefix $(OUT)/,$(PROGS))

$(OUT):
	mkdir -p $@

$(OUT)/ballast-plant: target/plant/plant.c $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDLIBS)

$(OUT)/ballast-rec: target/rec/rec.c $(COMMON) $(DSP) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDLIBS)

$(OUT)/ballast-ctl: target/ctl/ctl.c $(COMMON) $(DSP) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDLIBS)

$(OUT)/ballast-dev: target/dev/dev.c $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDLIBS)

$(OUT)/ballast-ops:target/ops/ops.c $(COMMON) $(NET) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -Itarget/ops -o $@ $(SRCS) $(LDLIBS)

$(OUT)/ballast-pmu: target/pmu/pmu.c $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDLIBS)

qnx:
	$(MAKE) TARGET=qnx ARCH=$(ARCH)

test:
	$(MAKE) -C tests/dsp test
	$(MAKE) -C tests/net test

clean:
	rm -rf build

.PHONY: all qnx test clean
