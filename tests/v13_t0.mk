# Each synthetic kernel owns real eventfds. The socketpair fixture uses the native kernel.
T0_DIR := $(BUILD_ROOT)/t0
T0_DEPS := src/net/uring.h src/net/uring_boot.h $(wildcard src/net/v13_uring*.inc) \
           tests/v13_t0.mk
T0_UNITS := $(addprefix $(T0_DIR)/,reservations equal native task-flag ring-line awake)

.PHONY: v13-t0-units
v13-t0-units: $(T0_UNITS)
	@failed=0; for unit in $^; do "$$unit" || failed=1; done; exit $$failed

$(T0_DIR)/reservations $(T0_DIR)/equal: tests/v13_t0_unit.cc src/net/uring_boot.cc $(T0_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. -Isrc/net $(if $(filter equal,$(@F)),-DT0_EQUAL) $< \
	    $(if $(filter reservations,$(@F)),$(T0_DIR)/same/uring_boot.cc,src/net/uring_boot.cc) \
	    $(URINGFALLBACK_WRAP) $(LDLIBS) -o $@

# Vary only B1's input in a throwaway translation unit. No product size switch.
$(T0_DIR)/reservations: $(T0_DIR)/same/uring_boot.cc
$(T0_DIR)/same/uring_boot.cc: src/net/uring_boot.cc tests/v13_t0.mk
	@mkdir -p $(@D)
	grep -Fq 'g_boot_rings.io_entries = requested;' $<
	sed 's/g_boot_rings.io_entries = requested;/g_boot_rings.io_entries = 2 * requested;/' $< > $@

$(T0_DIR)/task-flag: tests/v13_task_flag.cc src/net/uring_boot.cc $(T0_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< src/net/uring_boot.cc $(LDLIBS) -o $@

$(T0_DIR)/ring-line: tests/v13_ring_line.cc src/net/uring_boot.cc $(T0_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< src/net/uring_boot.cc $(LDLIBS) -o $@

$(T0_DIR)/awake: tests/v13_awake.cc src/core/step_wait.h src/core/idle_policy.h src/base/geometry.h tests/v13_t0.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< -o $@

$(T0_DIR)/native: tests/v13_t0_native.cc src/net/uring_boot.cc $(T0_DEPS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< src/net/uring_boot.cc -Wl,--wrap=io_uring_queue_init_params $(LDLIBS) -o $@

# The copied-tree witnesses must restage when the helper or a package rule changes.
build/lottery/tomokv build/aoforder-scheduled: tools/witness_tree.py $(wildcard tests/v13_*.mk)
