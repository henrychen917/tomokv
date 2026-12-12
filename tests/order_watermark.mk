# Standalone correctness builds of the production strict plumbing.
CXX ?= g++
ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
OUT := $(ROOT)/build/strictplumb
FLAGS := -std=c++20 -O2 -g -Wall -Wextra -pthread -DTOMO_STRICT_BUILD=1 -Dtomo=tomo_strict -DTOMO_ORDER_STANDALONE=1 -I$(ROOT)
SOURCES := $(ROOT)/tests/order_watermark_unit.cc $(ROOT)/src/core/order_watermark.cc
HEADERS := $(ROOT)/src/core/order_watermark.h $(ROOT)/src/exec/op.h $(ROOT)/src/net/conn.h $(ROOT)/src/net/rob.h
.PHONY: all
all: $(OUT)/unit $(OUT)/unit-asan $(OUT)/unit-tsan $(OUT)/negative-control-count-m $(OUT)/negative-control-no-fence
$(OUT)/unit: $(SOURCES) $(HEADERS)
	@mkdir -p $(OUT)
	$(CXX) $(FLAGS) $(SOURCES) -o $@
$(OUT)/unit-asan: $(SOURCES) $(HEADERS)
	$(CXX) $(FLAGS) -O1 -no-pie -fsanitize=address,undefined -fno-omit-frame-pointer $(SOURCES) -o $@
$(OUT)/unit-tsan: $(SOURCES) $(HEADERS)
	$(CXX) $(FLAGS) -O1 -no-pie -fsanitize=thread -fno-omit-frame-pointer $(SOURCES) -o $@
$(OUT)/negative-control-count-m: $(SOURCES) $(HEADERS)
	$(CXX) $(FLAGS) -DTOMO_ORDER_COUNT_M=1 $(SOURCES) -o $@
$(OUT)/negative-control-no-fence: $(SOURCES) $(HEADERS)
	$(CXX) $(FLAGS) -DTOMO_ORDER_NO_FENCE=1 $(SOURCES) -o $@
