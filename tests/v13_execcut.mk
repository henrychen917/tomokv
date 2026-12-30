# The owner driver includes xshard.cc, so that object is left out of the links.
V13_EXECCUT_DEPS := tests/v13_execcut_unit.cc tests/v13_children_owner.h tests/v13_committer.h $(TXNORDER_UNIT_DEPS)
$(BUILD_ROOT)/v13-execcut-unit: $(V13_EXECCUT_DEPS) $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

# Every implementation object is instrumented, with the flags the mdbqsbr rows use.
build/v13-execcut-asan: $(V13_EXECCUT_DEPS) $(filter-out build/mdbqsbr-asan/src/cmd/xshard.o,$(MDBQSBR_ASAN_OBJ))
	$(CXX) $(MDBQSBR_FLAGS) -g0 -O0 -fsanitize=address,undefined $< $(filter-out build/mdbqsbr-asan/src/cmd/xshard.o,$(MDBQSBR_ASAN_OBJ)) -o $@ $(LDLIBS) -lm
