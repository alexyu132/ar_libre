# SPDX-License-Identifier: GPL-2.0-or-later
# libarlink: a drop-in for the commonly used subset of libar8030_client.so.
# Built under the vendor library's name so a program linked against it loads
# this one instead. CROSS_COMPILE points at an aarch64 toolchain.
CC = $(CROSS_COMPILE)gcc
CFLAGS += -O2 -Wall -Wextra -fPIC -fvisibility=hidden -pthread
LIB = libar8030_client.so

all: $(LIB)

$(LIB): arlink.c arlink.h ioctl_sizes.inc
	$(CC) $(CFLAGS) -shared -Wl,-soname,$(LIB) -o $@ arlink.c -pthread

# The library against a stand-in chip on a pty (fakechip_test.c), on this
# machine: built with its own compiler in a directory of its own, so that
# $(LIB) here is still the one that was cross-built.
HOSTCC ?= cc
HOST = build-host

test: $(HOST)/fakechip_test
	LD_LIBRARY_PATH=$(HOST) $(HOST)/fakechip_test

$(HOST)/$(LIB): arlink.c arlink.h ioctl_sizes.inc
	mkdir -p $(HOST)
	$(HOSTCC) -O2 -Wall -Wextra -fPIC -fvisibility=hidden -pthread -shared -Wl,-soname,$(LIB) -o $@ arlink.c -pthread

$(HOST)/fakechip_test: fakechip_test.c $(HOST)/$(LIB)
	$(HOSTCC) -O2 -Wall -Wextra -pthread -o $@ fakechip_test.c $(HOST)/$(LIB)

clean:
	rm -f $(LIB)
	rm -rf $(HOST)

.PHONY: all clean test
