# make -C tests/dsp test
CC      ?= gcc
SRC     := ../../target/dsp
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -I$(SRC)
LDLIBS  := -lm
OUT     := out
TESTS   := $(OUT)/test_spec $(OUT)/test_3ph $(OUT)/test_comtrade

all: $(TESTS)

$(OUT):
	mkdir -p $(OUT)

$(OUT)/test_spec: test_spec.c $(SRC)/dsp.c $(SRC)/dsp.h test_util.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_spec.c $(SRC)/dsp.c $(LDLIBS)
$(OUT)/test_3ph: test_3ph.c $(SRC)/dsp.c $(SRC)/dsp.h test_util.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_3ph.c $(SRC)/dsp.c $(LDLIBS)
$(OUT)/test_comtrade: test_comtrade.c $(SRC)/comtrade.c $(SRC)/comtrade.h test_util.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_comtrade.c $(SRC)/comtrade.c $(LDLIBS)

test: $(TESTS)
	@fail=0; \
	for t in $(TESTS); do echo "== $$t"; if [ $$t = $(OUT)/test_comtrade ]; then $$t $(OUT)/ct_test || fail=1; else $$t || fail=1; fi; done; \
	if command -v python3 >/dev/null 2>&1; then \
	  echo "== check_comtrade.py"; python3 check_comtrade.py $(OUT)/ct_test --expect-test-signal || fail=1; \
	else echo "SKIP: python3 not found, check_comtrade.py not run"; fi; \
	if [ $$fail -eq 0 ]; then echo "ALL TESTS PASSED"; else echo "SOME TESTS FAILED"; exit 1; fi

clean:
	rm -rf $(OUT)

.PHONY: all test clean
