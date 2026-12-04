# Sentinel - QNX 8.0 build
#
#   source ~/qnx800/qnxsdp-env.sh
#   make                    # x86_64 (QEMU target)
#   make ARCH=aarch64le     # Raspberry Pi 5
#   make test               # host unit tests (plant + control), any C compiler
#
# SPDX-License-Identifier: MIT

ARCH    ?= x86_64
CC      := qcc
CFLAGS  := -Vgcc_nto$(ARCH) -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Iinclude
LDLIBS  := -lm
OUT     := build/$(ARCH)
HOSTCC  ?= cc

COMMON  := common/sn_common.c common/plant.c common/control.c common/sim.c
DRIVERS := common/rm.c common/flow_driver.c common/pump_driver.c

PROGS := supervisor controller flowsensord pumpd monolith gateway hog faultctl
BINS  := $(addprefix $(OUT)/,$(PROGS))
HDRS  := $(wildcard include/*.h)

all: $(BINS)

$(OUT):
	mkdir -p $@

$(OUT)/supervisor:  supervisor/supervisor.c   $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(LDLIBS)
$(OUT)/controller:  controller/controller.c   $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(LDLIBS)
$(OUT)/flowsensord: flowsensord/flowsensord.c $(COMMON) $(DRIVERS) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(DRIVERS) $(LDLIBS)
$(OUT)/pumpd:       pumpd/pumpd.c             $(COMMON) $(DRIVERS) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(DRIVERS) $(LDLIBS)
$(OUT)/monolith:    monolith/monolith.c       $(COMMON) $(DRIVERS) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(DRIVERS) $(LDLIBS)
$(OUT)/gateway:     gateway/gateway.c         $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(LDLIBS) -lsocket
$(OUT)/hog:         hog/hog.c                 $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(LDLIBS)
$(OUT)/faultctl:    faultctl/faultctl.c       $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(COMMON) $(LDLIBS)

test: build/host/test_main
	./build/host/test_main

build/host/test_main: tests/test_main.c common/plant.c common/control.c include/plant.h include/control.h
	mkdir -p build/host
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -Iinclude -o $@ tests/test_main.c common/plant.c common/control.c -lm

clean:
	rm -rf build

.PHONY: all test clean
