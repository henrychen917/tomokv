# No listener or worker threads. Run the production IO control, delivery and parser paths.
C4_UNITS = list kill acl posted postmulti prefix rollback late unvisited timeout reset close guards simultaneous full paid busy bundle
# Import only CoreConcurrencyTest::Fixture. Older unrelated checks below it
# reference the retired bucket sampler and pairing clock.
$(BUILD_ROOT)/v13-c4-fixture.inc: tests/core_concurrency_unit.cc tests/v13_c4.mk
	@mkdir -p $(@D)
	@sed '/^    static Op& prepare(/,$$d' $< >$@
	@echo '}; }' >>$@
C4_DEPS = tests/v13_c4.mk $(BUILD_ROOT)/v13-c4-fixture.inc $(wildcard src/core/*c4* src/net/*c4*) src/core/connection_pull.h src/core/pull.h
$(BUILD_ROOT)/v13-c4-unit: tests/v13_c4_unit.cc $(C4_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -I. -I$(BUILD_ROOT) $< $(CORE_TEST_OBJ) -Wl,--strip-debug,--wrap=clock_gettime -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-c4-unit
v13-c4-unit: $(BUILD_ROOT)/v13-c4-unit
	@status=0; for case in $(C4_UNITS); do $< $$case || status=1; done; exit $$status

# Reuse the unchanged Transfer and closefence oracles without compiling
# the rest of the historical core_concurrency_unit.cc suite.
$(BUILD_ROOT)/v13-c4-close.cc: tests/closefence_unit.cc tests/closefence_checks.inc tests/core_concurrency_unit.cc tests/v13_c4.mk
	@mkdir -p $(@D)
	@{ sed '/#include "core_concurrency_unit.cc"/,$$d' $<; \
	   sed -e '/^    static void close_cycle_timeout(/,$$d' -e '/^#ifdef TOMO_STRICT5POLL_ONLY/,/^#else/d' -e '/^#include ".*checks.inc"/d' tests/core_concurrency_unit.cc; \
	   echo '#include "tests/closefence_checks.inc"'; echo '}; }'; \
	   sed -n '/^int main()/,$$p' $<; } >$@
$(BUILD_ROOT)/v13-c4-close: $(BUILD_ROOT)/v13-c4-close.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
$(BUILD_ROOT)/v13-c4-%-fixture.cc: tests/%.cc $(C4_DEPS)
	sed 's/#include "core_concurrency_unit.cc"/#include "v13-c4-fixture.inc"/' $< >$@
$(BUILD_ROOT)/v13-c4-v13_transfer_cut $(BUILD_ROOT)/v13-c4-respresume_migration: $(BUILD_ROOT)/v13-c4-%: $(BUILD_ROOT)/v13-c4-%-fixture.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug $(if $(findstring transfer_cut,$@),-Xlinker --wrap=_Znwm) -o $@ $(JELIBS) $(LDLIBS) -lm
# The two later routines use the retired shard planner fixture.
$(BUILD_ROOT)/v13-c4-map.cc: tests/v13_transfer_unit.cc $(C4_DEPS)
	@{ sed -e '/^    static void drain(/,$$d' -e 's/#include "core_concurrency_unit.cc"/#include "v13-c4-fixture.inc"/' $<; \
	   echo '}; }'; sed -n '/^int main(/,$$p' $< | sed '/T::drain();/d; /T::twin();/d'; } >$@
$(BUILD_ROOT)/v13-c4-map: $(BUILD_ROOT)/v13-c4-map.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -Wl,--strip-debug,--wrap=mmap,--wrap=_Znwm,--wrap=pthread_mutex_lock -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-c4-related
v13-c4-related: $(BUILD_ROOT)/v13-c4-map $(BUILD_ROOT)/v13-c4-close $(BUILD_ROOT)/v13-c4-v13_transfer_cut $(BUILD_ROOT)/v13-c4-respresume_migration build/parkwake-unit build/v13-transfer-deadline
	$(BUILD_ROOT)/v13-c4-close
	$(BUILD_ROOT)/v13-c4-respresume_migration
	@TOMOKV_L3_DOMAINS=$$(python3 -B -c 'import os; print(",".join(map(str,sorted(os.sched_getaffinity(0))[:8])))') build/parkwake-unit
	@set -e; for case in omitted zero disabled oom move tracker bcast monitor subscriber; do $(BUILD_ROOT)/v13-c4-map $$case; done
	build/v13-transfer-deadline
	python3 -B tests/connreset_harness_test.py
	@set -e; for case in messages direct redirect flush routes walk tight drain oom; do $(BUILD_ROOT)/v13-c4-v13_transfer_cut $$case; done
