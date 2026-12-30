# The unit embeds aof.cc, as the Writer unit does. Live half: tests/v13_manifest_live.py.
V13_MANIFEST_SRC := tests/v13_manifest_unit.cc
V13_MANIFEST_DEPS := $(V13_MANIFEST_SRC) tests/v13_manifest_cases.inc tests/v13_writer_fixture.h \
    tests/v13_manifest.mk src/persist/aof.cc $(wildcard src/persist/*.inc src/persist/*.h)
V13_MANIFEST_WRAP := -Wl,--wrap=_Znwm,--wrap=clock_gettime
V13_MANIFEST_OBJ := $(filter-out $(BUILD_ROOT)/src/persist/aof.o,$(CORE_TEST_OBJ))
V13_MANIFEST_STRICT_OBJ := $(filter-out %/src/main.o $(STRICT_ENGINE_ROOT)/src/persist/aof.o, \
    $(filter $(STRICT_ENGINE_ROOT)/src/%,$(STRICT_ENGINE_OBJ))) $(CORE_TEST_OBJ)

$(BUILD_ROOT)/v13-manifest $(BUILD_ROOT)/v13-manifest-tsan: $(V13_MANIFEST_OBJ)
$(BUILD_ROOT)/v13-manifest-strict: $(V13_MANIFEST_STRICT_OBJ)
$(BUILD_ROOT)/v13-manifest $(BUILD_ROOT)/v13-manifest-strict $(BUILD_ROOT)/v13-manifest-tsan: $(V13_MANIFEST_DEPS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) \
	    $(if $(filter %-tsan,$@),-g1 -fsanitize=thread -no-pie) -I. $(V13_MANIFEST_SRC) $(filter %.o,$^) \
	    -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_MANIFEST_WRAP)
.PHONY: v13-manifest-units
v13-manifest-units: $(BUILD_ROOT)/v13-manifest $(BUILD_ROOT)/v13-manifest-strict
	$(BUILD_ROOT)/v13-manifest
	$(BUILD_ROOT)/v13-manifest-strict

# The failing-before runs on the built T0 tree (V13_BASE_TREE, tests/v13_writer.mk).
$(BUILD_ROOT)/v13-manifest-base $(BUILD_ROOT)/v13-manifest-base-strict $(BUILD_ROOT)/v13-manifest-base-tsan: $(V13_MANIFEST_DEPS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) \
	    $(if $(filter %-tsan,$@),-g1 -fsanitize=thread -no-pie) -I$(V13_BASE_TREE) $(V13_MANIFEST_SRC) \
	    $(addprefix $(V13_BASE_TREE)/,$(if $(filter %-strict,$@),$(V13_MANIFEST_STRICT_OBJ),$(V13_MANIFEST_OBJ))) \
	    -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_MANIFEST_WRAP)
