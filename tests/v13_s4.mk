S4_DIR := $(BUILD_ROOT)/s4
S4_HEADERS := $(wildcard src/*/*.h src/core/*.inc src/net/*.inc src/persist/*.inc)
S4_WRAP := -Wl,--wrap=io_uring_submit -Wl,--wrap=write -Wl,--wrap=io_uring_submit_and_get_events
$(S4_DIR)/wake: tests/v13_s4_wake.cc src/net/uring_boot.cc tests/v13_s4.mk $(S4_HEADERS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -Werror=switch -I. $< src/net/uring_boot.cc $(S4_WRAP) $(LDLIBS) -o $@
$(S4_DIR)/deadlines: tests/v13_s4_deadlines.cc $(CORE_TEST_OBJ) $(S4_HEADERS) tests/v13_s4.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -UNDEBUG -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm -o $@
$(S4_DIR)/grace: tests/v13_s4_grace.cc $(CORE_TEST_OBJ) $(S4_HEADERS) tests/v13_s4.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -UNDEBUG -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=clock_gettime -o $@

# Embed the registry just as blockfix2 does. Reuse each production
# namespace and its matching release objects, including the strict engine.
S4_WORKER_DEFAULT := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(V13_LOG_DEFAULT))
S4_WORKER_STRICT := $(filter-out $(STRICT_ENGINE_ROOT)/src/cmd/xshard.o,$(V13_LOG_STRICT))
$(S4_DIR)/worker: $(S4_WORKER_DEFAULT)
$(S4_DIR)/worker-strict: $(S4_WORKER_STRICT)
$(S4_DIR)/worker $(S4_DIR)/worker-strict: tests/v13_s4_worker.cc $(S4_HEADERS) tests/v13_s4.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g0 -UNDEBUG -I. $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) \
	    tests/v13_s4_worker.cc $(filter %.o,$^) -o $@ -Wl,--wrap=clock_gettime,--strip-debug $(JELIBS) $(LDLIBS) -lm

$(S4_DIR)/sample: tests/v13_s4_sample.cc src/net/uring_boot.cc $(S4_HEADERS) tests/v13_s4.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -DTOMO_PARK_NET_MS=$(PARK_NET_MS) -I. $< src/net/uring_boot.cc $(LDLIBS) -o $@
S4_ASAN := -fsanitize=address,undefined
$(S4_DIR)/wake-asan $(S4_DIR)/wake-tsan: tests/v13_s4_wake.cc src/net/uring_boot.cc tests/v13_s4.mk $(S4_HEADERS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. -O1 -g0 -fno-omit-frame-pointer -no-pie \
	    $(if $(filter %-asan,$@),$(S4_ASAN),-fsanitize=thread) $< \
	    src/net/uring_boot.cc $(S4_WRAP) $(LDLIBS) -o $@
.PHONY: v13-s4-units
v13-s4-units: $(addprefix $(S4_DIR)/,wake sample deadlines grace worker worker-strict)
	@set -e; for unit in $^; do "$$unit"; done
	python3 -B tests/v13_s4_audit.py
	python3 -B tests/v13_s4_replay.py
