# The search for wrong orders (docs/CORRECTNESS.md): the driver and the self test of its checker. run.py builds them as well.
HISTORY_SOURCES := $(wildcard tests/history/*.h)
build/history-hunt build/history-selftest: build/history-%: tests/history/%.cc $(HISTORY_SOURCES) tests/history/history.mk
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -g -Wall -Wextra -march=native -o $@ $<
