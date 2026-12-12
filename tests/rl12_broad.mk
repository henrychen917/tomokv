# A genuine negative-control unit build: every C++ translation unit sees the
# same broad-order defect definition and the same production-fixture hooks.
# All callers run a 2s negative witness too; emit the actual split implementation.
ifneq ($(TOMO_SPLIT_BUILD),1)
$(error rl12 broad controls require TOMO_SPLIT_BUILD=1 TOMO_SPLIT_TREE=1 BUILD_ROOT=build)
endif
RL12_BROAD_ROOT ?= build/rl12tests/negative-control-broad
RL12_BROAD_DEF ?= TOMO_BROAD_ORDER_NEGATIVE_CONTROL
RL12_BROAD_OBJ := $(MDBQSBR_SRC:%.cc=$(RL12_BROAD_ROOT)/%.o)
RL12_BROAD_OBJ += $(LUA_HELPER_SRC:%.c=$(RL12_BROAD_ROOT)/%.o)
RL12_BROAD_FLAGS := $(MDBQSBR_FLAGS) -O2 -gz=zlib -D$(RL12_BROAD_DEF)
$(RL12_BROAD_ROOT)/%.o: %.cc $(wildcard src/*/*.h) $(wildcard src/*/*.inc) Makefile tests/rl12_broad.mk
	@mkdir -p $(dir $@)
	$(CXX) $(RL12_BROAD_FLAGS) -c $< -o $@
$(RL12_BROAD_ROOT)/third_party/lua/helpers/%.o: third_party/lua/helpers/%.c Makefile tests/rl12_broad.mk
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -std=c++20,$(RL12_BROAD_FLAGS)) -std=c11 -DENABLE_CJSON_GLOBAL -Ithird_party/lua -c $< -o $@
$(RL12_BROAD_ROOT)/src/cmd/l4prebuild.o: src/cmd/t_string.cc
$(RL12_BROAD_ROOT)/tests/core_concurrency_unit.o: $(wildcard tests/*checks.inc)
$(RL12_BROAD_ROOT)/unit: $(RL12_BROAD_ROOT)/tests/core_concurrency_unit.o $(RL12_BROAD_OBJ)
	$(CXX) $(RL12_BROAD_FLAGS) $^ -o $@ $(LDLIBS) -lm
