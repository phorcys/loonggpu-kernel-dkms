# SPDX-License-Identifier: MIT
#
# Builds tools/probe/lgprobe.  This is a userspace tool: it is not part of the
# kernel build and nothing in the driver depends on it.
#
#   make                 build tools/probe/lgprobe
#   make clean           remove it
#   make NGL=/path/to/ngl
#
# The library and headers are the ones installed from this tree's libdrm
# (/usr/local/ngl by default); the rpath is baked in so the tool runs without
# LD_LIBRARY_PATH.

CC ?= cc
NGL ?= /usr/local/ngl

# Where this Makefile lives, so the driver's include/ directory can be found
# from any working directory.  The E3/E2c probes use the canonical KCD UAPI
# header (include/kcd_ioctl.h) instead of a local copy of the ioctl numbers.
PROBE_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))

CFLAGS ?= -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -I$(NGL)/include -I$(NGL)/include/libdrm -I$(PROBE_DIR)/../../include
LDFLAGS += -L$(NGL)/lib -Wl,-rpath,$(NGL)/lib
LDLIBS += -ldrm_loonggpu -ldrm

all: lgprobe lgalias lgflip

lgprobe: lgprobe.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

# E1/E1b dry-run poton (task-58): maps one BO at a user-requested VA and reads
# the canary back.  No GPU work; run once per process with the same --va-base.
lgalias: lgalias.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

# The planes-only atomic commit the driver's helper arm handles: no modeset,
# no page-flip event.  Plain libdrm only - it never touches the KCD or the
# vendor library, it just talks KMS.
lgflip: lgflip.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LDFLAGS) -ldrm

clean:
	rm -f lgprobe lgalias lgflip

.PHONY: all clean

