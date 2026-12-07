# blackbox — build + test the C library and the csv2json tool.
CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Iinclude
BUILD   ?= /tmp/blackbox-build

.PHONY: test test-none test-file test-flash test-unity csv2json-test clean

test: test-none test-file test-flash test-unity
	@mkdir -p $(BUILD)
	@if command -v node >/dev/null 2>&1; then $(MAKE) --no-print-directory csv2json-test; \
	 else echo "[skip] csv2json (JS reader): node not installed -- the C half is covered, the reader is NOT"; fi
	@echo "all tests passed"

# Unity / single-header build: the test TU itself pulls in the implementation (no src/blackbox.c).
test-unity:
	@mkdir -p $(BUILD)
	@echo "[test] unity (BLACKBOX_IMPLEMENTATION in the app TU)"
	@$(CC) $(CFLAGS) -DBLACKBOX_PERSIST=0 -DBLACKBOX_CLOCK=test_clock -DBLACKBOX_IMPLEMENTATION \
	    test/test_blackbox.c -o $(BUILD)/test_unity
	@$(BUILD)/test_unity

# BLACKBOX_PERSIST numeric values mirror blackbox.h (NONE=0, FILE=1).
test-none:
	@mkdir -p $(BUILD)
	@echo "[test] PERSIST_NONE"
	@$(CC) $(CFLAGS) -DBLACKBOX_PERSIST=0 -DBLACKBOX_CLOCK=test_clock \
	    src/blackbox.c test/test_blackbox.c -o $(BUILD)/test_none
	@$(BUILD)/test_none

test-file:
	@mkdir -p $(BUILD)
	@echo "[test] PERSIST_FILE"
	@$(CC) $(CFLAGS) -DBLACKBOX_PERSIST=1 -DBLACKBOX_CLOCK=test_clock \
	    src/blackbox.c test/test_blackbox.c -o $(BUILD)/test_file
	@$(BUILD)/test_file

# ESP_FLASH backend against a RAM-backed esp_partition mock (test/mock). Unity build so the backend
# and the test share the mock's single static partition buffer. BLACKBOX_PERSIST=2 mirrors ESP_FLASH.
test-flash:
	@mkdir -p $(BUILD)
	@echo "[test] PERSIST_ESP_FLASH (mock partition)"
	@$(CC) $(CFLAGS) -Itest/mock -DBLACKBOX_PERSIST=2 -DBLACKBOX_CLOCK=test_clock -DBLACKBOX_IMPLEMENTATION \
	    test/test_blackbox_flash.c -o $(BUILD)/test_flash
	@$(BUILD)/test_flash

# THE JS READER, and it had no assertion at all until 2026-12-07 -- this target printed its output
# and nothing read it, which is how a project came to spell a station id in a base nothing else in
# it uses (iotdata I.13). It asserts now, and `test` runs it where node is installed and SAYS SO
# where it is not, rather than quietly covering nothing.
csv2json-test:
	@echo "[test] csv2json (JS reader)"
	@node test/csv2json_test.js

clean:
	@rm -rf $(BUILD)
