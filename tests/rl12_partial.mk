# A genuine negative-control unit build: every C++ translation unit sees the
# same planner defect definition and the same production-fixture hooks.
RL12_PARTIAL_ROOT := build/rl12tests/negative-control-partial
RL12_PARTIAL_OBJ := $(MDBQSBR_SRC:%.cc=$(RL12_PARTIAL_ROOT)/%.o)
RL12_PARTIAL_OBJ += $(LUA_HELPER_SRC:%.c=$(RL12_PARTIAL_ROOT)/%.o)
RL12_PARTIAL_FLAGS := $(MDBQSBR_FLAGS) -O2 -DTOMO_RLKEY_NC_PLAN
$(RL12_PARTIAL_ROOT)/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile tests/rl12_partial.mk
	@mkdir -p $(dir $@)
	$(CXX) $(RL12_PARTIAL_FLAGS) -c $< -o $@
$(RL12_PARTIAL_ROOT)/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c Makefile tests/rl12_partial.mk
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20,$(RL12_PARTIAL_FLAGS)) -std=c11 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -c $< -o $@
$(RL12_PARTIAL_ROOT)/src/cmd/l4prebuild.o: src/cmd/t_string.cc
$(RL12_PARTIAL_ROOT)/tests/core_concurrency_unit.o: $(wildcard tests/*checks.inc)
$(RL12_PARTIAL_ROOT)/unit: $(RL12_PARTIAL_ROOT)/tests/core_concurrency_unit.o $(RL12_PARTIAL_OBJ)
	$(CXX) $(RL12_PARTIAL_FLAGS) $^ -o $@ $(LDLIBS) -lm
