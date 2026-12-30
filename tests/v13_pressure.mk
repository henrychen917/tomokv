# Pressure uses the existing real owner and read-local fixtures without worker loops.
.PHONY: v13-pressure-units
v13-pressure-units: build/v13-pressure-unit build/v13-pressure-views
	ulimit -c 0; rc=0; $< || rc=1; build/v13-pressure-views || rc=1; exit $$rc

V13_PRESSURE_OBJ := $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))
build/v13-pressure-unit: tests/v13_pressure_unit.cc tests/atomic_survivors_unit.cc tests/atomiccollapse_checks.inc tests/v13_pressure.mk $(V13_PRESSURE_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(V13_PRESSURE_OBJ) -o $@ \
	    -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

V13_VIEWS_OBJ := $(filter-out build/src/cmd/t_hash_readlocal.o,$(CORE_TEST_OBJ))
build/v13-pressure-views: tests/v13_pressure_views.cc tests/rlhash_view_unit.cc src/cmd/t_hash_readlocal.cc tests/v13_pressure.mk $(V13_VIEWS_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(V13_VIEWS_OBJ) -o $@ \
	    -Wl,--strip-debug,--wrap=_ZnwmSt11align_val_tRKSt9nothrow_t $(JELIBS) $(LDLIBS) -lm

v13-pressure-units: v13-pressure-budget
.PHONY: v13-pressure-budget
v13-pressure-budget: build/v13-pressure-budget
	ulimit -c 0; $<

build/v13-pressure-budget: tests/v13_pressure_budget.cc tests/rlhash_view_unit.cc src/cmd/t_hash_readlocal.cc tests/v13_pressure.mk $(V13_VIEWS_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(V13_VIEWS_OBJ) -o $@ \
	    -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

v13-pressure-units: v13-pressure-grants
.PHONY: v13-pressure-grants
v13-pressure-grants: build/v13-pressure-grants
	ulimit -c 0; $<

build/v13-pressure-grants: tests/v13_pressure_grants.cc tests/rlhash_view_unit.cc src/cmd/t_hash_readlocal.cc tests/v13_pressure.mk $(V13_VIEWS_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(V13_VIEWS_OBJ) -o $@ \
	    -Wl,--strip-debug,--wrap=mallocx $(JELIBS) $(LDLIBS) -lm

v13-pressure-units: v13-pressure-capture
.PHONY: v13-pressure-capture
v13-pressure-capture: build/v13-pressure-capture
	ulimit -c 0; setarch x86_64 -R $<

V13_CAPTURE_OBJ := $(filter-out build/src/cmd/info_stats.o,$(CORE_TEST_OBJ))
build/v13-pressure-capture: tests/v13_pressure_capture.cc src/cmd/info_stats.cc tests/v13_pressure.mk $(V13_CAPTURE_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -fsanitize=thread -no-pie -I. \
	    $< $(V13_CAPTURE_OBJ) -o $@ -Wl,--strip-debug,--wrap=__tsan_atomic64_load $(JELIBS) $(LDLIBS) -lm

v13-pressure-units: v13-pressure-move
.PHONY: v13-pressure-move
v13-pressure-move: build/v13-pressure-move
	ulimit -c 0; $<

build/v13-pressure-move: tests/v13_pressure_move.cc tests/v13_d_w5_native.cc tests/v13_pressure.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -DTOMO_CORE_CONCURRENCY_TEST -I. $< $(CORE_TEST_OBJ) \
	    -o $@ -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm
