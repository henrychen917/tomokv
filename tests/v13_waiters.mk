# Waiters: the ordering models, one hand-driven IO loop, real threads, then a live server (PORT, CORES).
# O.N05 needs address checks and O.N06 thread checks: BUILD_ROOT=build/asan (build/tsan), JE=0 and the
# sanitizer in CXXFLAGS.
V13_WAITERS_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o $(BUILD_ROOT)/src/cmd/multidb.o,$(CORE_TEST_OBJ))
V13_WAITERS_WRAP := -Wl,--wrap=_ZN4tomo20acl_recheck_blockingERNS_6ClientERNS_2OpERNS_9ThreadCtxEb
$(BUILD_ROOT)/v13-waiters-unit: tests/v13_waiters_unit.cc tests/v13_loop.h tests/v13_loop.inc tests/core_concurrency_unit.cc $(V13_WAITERS_OBJ) $(wildcard src/*/*.h src/*/*.inc) Makefile
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 $(JEFLAGS) -I. $< $(V13_WAITERS_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_WAITERS_WRAP)
$(BUILD_ROOT)/v13-waiters-race: tests/v13_waiters_race.cc tests/v13_loop.h tests/v13_loop.inc tests/core_concurrency_unit.cc $(V13_WAITERS_OBJ) $(BUILD_ROOT)/src/cmd/multidb.o $(wildcard src/*/*.h src/*/*.inc) Makefile
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(V13_WAITERS_OBJ) $(BUILD_ROOT)/src/cmd/multidb.o -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-waiters-unit v13-waiters-live
v13-waiters-unit: $(BUILD_ROOT)/v13-waiters-unit $(BUILD_ROOT)/v13-waiters-race
	python3 tests/v13_waiters_litmus.py
	$(BUILD_ROOT)/v13-waiters-unit
	$(BUILD_ROOT)/v13-waiters-race
v13-waiters-live: $(BIN)
	python3 tests/v13_waiters_live.py --binary $(BIN) --port $(PORT) --cores $(CORES) --output $(BUILD_ROOT)/v13-waiters-live
