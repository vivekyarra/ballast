# Ballast net library tests. Usage: make -C tests/net test
CC       = gcc
SRC      = ../../target/ops/net
CFLAGS   = -std=c11 -Wall -Wextra -Werror -O2 -D_POSIX_C_SOURCE=200809L -I$(SRC)
LIBSRC   = $(SRC)/net.c $(SRC)/sha1.c $(SRC)/base64.c $(SRC)/json.c
HDRS     = $(SRC)/net.h $(SRC)/net_int.h
BUILD    = build
PYTHON  ?= python3

.PHONY: all test clean
all: $(BUILD)/test_unit $(BUILD)/echo_server

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/test_unit: test_unit.c $(LIBSRC) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_unit.c $(LIBSRC)

$(BUILD)/echo_server: echo_server.c $(LIBSRC) $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ echo_server.c $(LIBSRC)

test: all
	./$(BUILD)/test_unit
	$(PYTHON) ws_client.py ./$(BUILD)/echo_server

clean:
	rm -rf $(BUILD)
