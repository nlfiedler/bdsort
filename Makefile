#
# Copyright 2011 Nathan Fiedler. All rights reserved.
# Use of this source code is governed by a BSD-style
# license that can be found in the LICENSE file.
#

CC ?= cc
CFLAGS ?= -O2 -g
WARNINGS = -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes \
	-Wmissing-prototypes -Wpointer-arith -Wcast-qual -Wformat=2
ALL_CFLAGS = -std=c11 -pthread $(WARNINGS) $(CFLAGS)
SANITIZE = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
	-fno-sanitize-recover=undefined
TSAN = -O1 -g -fsanitize=thread -fno-omit-frame-pointer

# Build output; override to keep several builds side by side.
BUILD ?= build

LIB_SRC = src/bds.c src/mkqsort.c src/platform_posix.c
LIB_OBJ = $(LIB_SRC:src/%.c=$(BUILD)/%.o)
HEADERS = src/bdsort.h src/mkqsort.h src/platform.h

.PHONY: all test unit-test cli-test sanitize tsan bench clean

all: $(BUILD)/bdsort

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c $(HEADERS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

$(BUILD)/bdsort: $(BUILD)/main.o $(LIB_OBJ)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $^

$(BUILD)/unit_tests: tests/unit_tests.c tests/test.h $(LIB_OBJ) $(HEADERS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) -Isrc $(LDFLAGS) -o $@ tests/unit_tests.c $(LIB_OBJ)

$(BUILD)/gendata: bench/gendata.c | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $<

test: unit-test cli-test

unit-test: $(BUILD)/unit_tests
	$(BUILD)/unit_tests

cli-test: $(BUILD)/bdsort $(BUILD)/gendata
	sh tests/cli_test.sh $(BUILD)

# Run the tests built with AddressSanitizer and UndefinedBehaviorSanitizer.
sanitize:
	$(MAKE) BUILD=$(BUILD)/sanitize CFLAGS="$(SANITIZE)" \
		LDFLAGS="-fsanitize=address,undefined" test

# Run the tests built with ThreadSanitizer.
tsan:
	$(MAKE) BUILD=$(BUILD)/tsan CFLAGS="$(TSAN)" LDFLAGS="-fsanitize=thread" test

# Compare against sort(1) on generated data; see bench/bench.sh for settings.
bench: $(BUILD)/bdsort $(BUILD)/gendata
	bash bench/bench.sh $(BUILD)

clean:
	rm -rf $(BUILD)
