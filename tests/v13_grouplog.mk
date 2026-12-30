# Drive the real EXEC and scatter implementations with individual producer refusals.
V13_GROUP_COMMA := ,
V13_GROUP_STAGES := 11begin_groupERKSt10shared_ptrINS_16AofGroupDecisionEE \
    23record_group_post_imageERNS_9FlatStoreEmNS_5SliceE \
    31record_group_visible_post_imageERNS_9FlatStoreEmNS_5SliceE \
    22record_group_candidateENS_5SliceEPKNS_5KvObjE 18record_group_flushEi 12finish_groupEv
V13_GROUP_WRAP := -Wl,--wrap=_Znwm $(addprefix -Wl$(V13_GROUP_COMMA)--wrap=_ZN4tomo11AofProducer,$(V13_GROUP_STAGES))
V13_GROUP_WRAP_STRICT := -Wl,--wrap=_Znwm $(addprefix -Wl$(V13_GROUP_COMMA)--wrap=_ZN11tomo_strict11AofProducer,$(V13_GROUP_STAGES))
V13_GROUP_TEST := tests/v13_grouplog_unit.cc tests/v13_grouplog_cases.inc tests/v13_writer_fixture.h
# Prerequisites expand while this file is read, before tests/v13_writer.mk defines its lists.
V13_GROUP_OBJ := $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ))
V13_GROUP_STRICT_OBJ := $(filter-out %/src/main.o $(STRICT_ENGINE_ROOT)/src/cmd/xshard.o, \
    $(filter $(STRICT_ENGINE_ROOT)/src/%,$(STRICT_ENGINE_OBJ))) $(CORE_TEST_OBJ)

$(BUILD_ROOT)/v13-grouplog: $(V13_GROUP_TEST) tests/v13_grouplog.mk src/cmd/xshard.cc $(wildcard src/cmd/*.inc) $(V13_GROUP_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -O1 $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_GROUP_WRAP)
$(BUILD_ROOT)/v13-grouplog-strict: $(V13_GROUP_TEST) tests/v13_grouplog.mk src/cmd/xshard.cc $(wildcard src/cmd/*.inc) $(V13_GROUP_STRICT_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(V13_LOG_STRICT_FLAGS) -I. -O1 $< $(filter %.o,$^) -o $@ \
	    $(JELIBS) $(LDLIBS) -lm $(V13_GROUP_WRAP_STRICT)
# aof.cc holds the unit code, so it is instrumented with the fixture. Run with ulimit -s 262144:
# a whole Server is on the stack.
$(BUILD_ROOT)/v13-grouplog-asan: $(V13_GROUP_TEST) src/persist/aof.cc $(filter-out $(BUILD_ROOT)/src/persist/aof.o,$(V13_GROUP_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -O1 -g1 -fsanitize=address,undefined -fno-omit-frame-pointer -no-pie \
	    $< src/persist/aof.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_GROUP_WRAP)
.PHONY: v13-grouplog-units
v13-grouplog-units: $(BUILD_ROOT)/v13-grouplog $(BUILD_ROOT)/v13-grouplog-strict
	$(BUILD_ROOT)/v13-grouplog
	$(BUILD_ROOT)/v13-grouplog-strict

# The failing-before run on an already built T0 tree, which is only read.
$(BUILD_ROOT)/v13-grouplog-base: $(V13_GROUP_TEST)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DV13_GROUPLOG_BASE -I$(V13_BASE_TREE) -O1 $< \
	    $(addprefix $(V13_BASE_TREE)/,$(V13_GROUP_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_GROUP_WRAP)
$(BUILD_ROOT)/v13-grouplog-base-strict: $(V13_GROUP_TEST)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DV13_GROUPLOG_BASE $(V13_LOG_STRICT_FLAGS) -I$(V13_BASE_TREE) -O1 $< \
	    $(addprefix $(V13_BASE_TREE)/,$(V13_GROUP_STRICT_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_GROUP_WRAP_STRICT)
