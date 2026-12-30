# Real fused owners, writer, restart readers and CONFIG rendezvous. No server loop.
V13_RECOVERY_DEPS := tests/v13_recovery_unit.cc tests/v13_save_fixture.h tests/v13_recovery.mk
V13_RECOVERY_WRAP := -Wl,--wrap=clock_gettime,--wrap=fsync,--wrap=rename
V13_RECOVERY_STRICT := $(filter-out %/src/main.o,$(filter $(STRICT_ENGINE_ROOT)/src/%,$(STRICT_ENGINE_OBJ)))
V13_RECOVERY_UNITS := $(addprefix $(BUILD_ROOT)/,v13-recovery v13-recovery-strict v13-recovery-db0 v13-recovery-strict-db0)
$(BUILD_ROOT)/v13-recovery-strict: private REC_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict
$(BUILD_ROOT)/v13-recovery-strict: $(V13_RECOVERY_STRICT)
$(BUILD_ROOT)/v13-recovery-db0: private REC_FLAGS := -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0
$(BUILD_ROOT)/v13-recovery-db0: $(DB0_TEST_OBJ)
$(BUILD_ROOT)/v13-recovery-strict-db0: private REC_FLAGS := -DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_strict_db0
$(BUILD_ROOT)/v13-recovery-strict-db0: $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ))
$(V13_RECOVERY_UNITS): $(V13_RECOVERY_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -O1 $(REC_FLAGS) tests/v13_recovery_unit.cc \
	    $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_RECOVERY_WRAP)

$(BUILD_ROOT)/v13-recovery-disable: tests/v13_recovery_disable.cc src/core/listener.cc tests/v13_recovery.mk $(filter-out %/core/listener.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -I. $< $(filter %.o,$^) -o $@ \
	    -Wl,--wrap=clock_gettime,--wrap=io_uring_register_sync_cancel $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-recovery-asan: private REC_FLAGS := -fsanitize=address,undefined
$(BUILD_ROOT)/v13-recovery-tsan: private REC_FLAGS := -fsanitize=thread
$(BUILD_ROOT)/v13-recovery-asan $(BUILD_ROOT)/v13-recovery-tsan: $(V13_RECOVERY_DEPS) src/persist/aof.cc $(wildcard src/persist/*.inc) $(filter-out %/persist/aof.o,$(CORE_TEST_OBJ))
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -O1 -g1 $(REC_FLAGS) -fno-omit-frame-pointer -no-pie \
	    $< src/persist/aof.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm $(V13_RECOVERY_WRAP)

.PHONY: v13-recovery-units
v13-recovery-units: $(V13_RECOVERY_UNITS) $(BUILD_ROOT)/v13-recovery-disable
	@set -e; for unit in $(V13_RECOVERY_UNITS); do $$unit; $$unit late; done
	$(BUILD_ROOT)/v13-recovery-disable
