# WATCH. Real IO, owner and EXEC code, no worker started.
WATCH_OBJ := $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ))
WATCH_UNITS := $(addprefix $(BUILD_ROOT)/v13-watch-,unit asan tsan)
$(BUILD_ROOT)/v13-watch-asan: WATCH_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie
$(BUILD_ROOT)/v13-watch-tsan: WATCH_FLAGS = -fsanitize=thread -fno-omit-frame-pointer -no-pie
$(WATCH_UNITS): tests/v13_watch_unit.cc tests/v13_watch.mk $(TXNORDER_UNIT_DEPS) $(WATCH_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 -fno-builtin-memcmp $(WATCH_FLAGS) $(JEFLAGS) -I. $< $(WATCH_OBJ) -o $@ -Wl,--wrap=memcmp $(JELIBS) $(LDLIBS) -lm

# Counts the claims that building an EXEC's lists compares, with the registry's debug counter.
$(BUILD_ROOT)/v13-claim-index-unit: tests/v13_claim_index_unit.cc tests/v13_watch.mk $(TXNORDER_UNIT_DEPS) $(WATCH_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 -DTOMO_TXNORDER_DEBUG $(JEFLAGS) -I. $< $(WATCH_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# Each case is a process of its own: they share no server state.
WATCH_CASES := charge owner stale late custody orphan exec overlap swap exits refuse aborted allocation
.PHONY: v13-watch-unit
v13-watch-unit: $(BUILD_ROOT)/v13-watch-unit $(BUILD_ROOT)/v13-claim-index-unit
	@set -e; for n in 1 16 256; do $< scale $$n 20000; done
	@set -e; $< dirty 1; for c in $(WATCH_CASES); do $< $$c 16; done
	@$(BUILD_ROOT)/v13-claim-index-unit
