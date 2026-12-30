# The unit embeds aof.cc, as the Writer unit does. Live half: tests/v13_receipts_live.py.
V13_RECEIPTS_SRC := tests/v13_receipts_unit.cc
V13_RECEIPTS_DEPS := $(V13_RECEIPTS_SRC) tests/v13_receipts_cases.inc tests/v13_writer_fixture.h \
    tests/v13_receipts.mk src/persist/aof.cc $(wildcard src/persist/*.inc src/persist/*.h)
V13_RECEIPTS_OBJ := $(V13_MANIFEST_OBJ)
V13_RECEIPTS_STRICT_OBJ := $(V13_MANIFEST_STRICT_OBJ)

$(BUILD_ROOT)/v13-receipts: $(V13_RECEIPTS_OBJ)
$(BUILD_ROOT)/v13-receipts-strict: $(V13_RECEIPTS_STRICT_OBJ)
$(BUILD_ROOT)/v13-receipts $(BUILD_ROOT)/v13-receipts-strict: $(V13_RECEIPTS_DEPS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) -I. \
	    $(V13_RECEIPTS_SRC) $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=_Znwm
.PHONY: v13-receipts-units
v13-receipts-units: $(BUILD_ROOT)/v13-receipts $(BUILD_ROOT)/v13-receipts-strict
	$(BUILD_ROOT)/v13-receipts
	$(BUILD_ROOT)/v13-receipts-strict

# The failing-before runs on the built T0 tree (V13_BASE_TREE, tests/v13_writer.mk).
$(BUILD_ROOT)/v13-receipts-base $(BUILD_ROOT)/v13-receipts-base-strict: $(V13_RECEIPTS_DEPS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -DV13_RECEIPTS_BASE $(if $(filter %-strict,$@),$(V13_LOG_STRICT_FLAGS)) -I$(V13_BASE_TREE) \
	    $(V13_RECEIPTS_SRC) $(addprefix $(V13_BASE_TREE)/,$(if $(filter %-strict,$@),$(V13_RECEIPTS_STRICT_OBJ),$(V13_RECEIPTS_OBJ))) \
	    -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=_Znwm
