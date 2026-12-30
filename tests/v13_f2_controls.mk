# After a regenerated release, make -f tests/v13_f2_controls.mk f2-controls.
# Only the bootstrap TUs choose K. Keep all per-object compiler options and
# substitute the eight corresponding objects at their original link positions.
include Makefile

F2_ENTRY := src/core/genthread.o src/core/reorder.o
F2_DBS := $(F2_ENTRY) $(addprefix db0/,$(F2_ENTRY))
ifneq ($(F2_HEADER),)
F2_COMPILE := $(addprefix $(BUILD_ROOT)/,$(F2_DBS))
$(F2_COMPILE): override CXXFLAGS += -include $(F2_HEADER)
$(F2_COMPILE): $(F2_HEADER)
.PHONY: f2-entries
f2-entries: $(F2_COMPILE)
else
F2_REPLACE := $(addprefix $(BUILD_ROOT)/,$(F2_DBS) $(addprefix strict-engine/,$(F2_DBS)))
F2_DEFAULT := $(DB0_OBJ) $(DB0_SERVER_ONLY_OBJ) $(OBJ) $(SERVER_ONLY_OBJ)
f2_link = $(foreach obj,$(1),$(if $(filter $(F2_REPLACE),$(obj)),$(patsubst $(BUILD_ROOT)/%,$(ARM)/%,$(obj)),$(obj)))

.PHONY: f2-controls
f2-controls: $(BUILD_ROOT)/tomokv-f2-k1024 $(BUILD_ROOT)/tomokv-f2-h

$(BUILD_ROOT)/tomokv-f2-k1024: CAP = kInboxSlots
$(BUILD_ROOT)/tomokv-f2-h: CAP = std::bit_ceil(shards)
$(BUILD_ROOT)/tomokv-f2-%: ARM = $(BUILD_ROOT)/arm-$*
$(BUILD_ROOT)/tomokv-f2-%: $(BIN) tests/v13_f2_controls.mk
	@test -n "$(CAP)" && test "$(words $(filter $(F2_REPLACE),$(F2_DEFAULT) $(LINK_STRICT_ENGINE_OBJ)))" -eq 8
	@mkdir -p $(ARM)
	@printf '%s\n' '#include "src/core/genthread_pipeline.h"' '#define task_lane_slots(workers, shards) $(CAP)' > $(ARM)/geometry.h
	$(MAKE) -f tests/v13_f2_controls.mk BUILD_ROOT=$(ARM) F2_HEADER=$(ARM)/geometry.h f2-entries
	$(MAKE) -f tests/v13_f2_controls.mk BUILD_ROOT=$(abspath $(ARM)/strict-engine) F2_HEADER=$(ARM)/geometry.h TOMO_STRICT_BUILD=1 TOMO_STRICT_ENGINE=1 TOMO_STRICT_RECURSION=1 f2-entries
	$(CXX) $(CXXFLAGS) $(call f2_link,$(F2_DEFAULT)) -o $@.default-layout -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm
	python3 tools/strict_engine_layout.py got-size $@.default-layout --script $@.default-got.ld
	$(CXX) $(CXXFLAGS) $(call f2_link,$(F2_DEFAULT) $(LINK_STRICT_ENGINE_OBJ)) $@.default-got.ld -o $@ -Wl,--wrap=main $(STRICT_ENGINE_LAYOUT) $(JELIBS) $(LDLIBS) -lm -Wl,--strip-debug
	python3 tools/strict_engine_layout.py check $@.default-layout $@ --json $@.layout.json
endif
