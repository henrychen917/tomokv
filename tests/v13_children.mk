# The owner driver includes xshard.cc to step unpublished EXEC state, so that
# object is left out of every link below.
V13_CHILDREN_DEPS := tests/v13_children_unit.cc tests/v13_children_owner.h $(TXNORDER_UNIT_DEPS)
$(BUILD_ROOT)/v13-children-unit: $(V13_CHILDREN_DEPS) $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Every implementation object is instrumented, with the flags the mdbqsbr rows use.
build/v13-children-asan: $(V13_CHILDREN_DEPS) $(filter-out build/mdbqsbr-asan/src/cmd/xshard.o,$(MDBQSBR_ASAN_OBJ))
	$(CXX) $(MDBQSBR_FLAGS) -g0 -O0 -fsanitize=address,undefined $< $(filter-out build/mdbqsbr-asan/src/cmd/xshard.o,$(MDBQSBR_ASAN_OBJ)) -o $@ $(LDLIBS) -lm

# The strict engine lowers plain XREAD through the same preparation as EXEC.
V13_CHILDREN_STRICT_ROOT := build/strictplumb/fixtures/release
V13_CHILDREN_STRICT_OBJ := $(filter-out src/core/pass_requests.cc src/cmd/xshard.cc,$(MDBQSBR_SRC))
V13_CHILDREN_STRICT_OBJ := $(V13_CHILDREN_STRICT_OBJ:%.cc=$(V13_CHILDREN_STRICT_ROOT)/%.o) $(LUA_HELPER_SRC:%.c=$(V13_CHILDREN_STRICT_ROOT)/%.o) $(V13_CHILDREN_STRICT_ROOT)/atomic-pass_requests.o
ifneq ($(filter tests/strictplumb_fixture.mk,$(MAKEFILE_LIST)),)
build/v13-children-strict-unit: $(V13_CHILDREN_DEPS) $(V13_CHILDREN_STRICT_OBJ)
	$(CXX) $(FIXFLAGS) -g0 -O0 $< $(V13_CHILDREN_STRICT_OBJ) -o $@ $(LDLIBS) -lm
else
.PHONY: v13-children-strict
build/v13-children-strict-unit: v13-children-strict
v13-children-strict:
	$(MAKE) -f tests/strictplumb_fixture.mk build/v13-children-strict-unit
endif
