# Real command/store and fused read paths, with a controlled clock and no sockets.
.PHONY: v13-e8-units
v13-e8-units: build/v13-e8-unit build/v13-e8-db0-unit
	@status=0; for test in $^; do $$test || status=1; done; exit $$status

build/v13-e8-unit build/v13-e8-db0-unit: tests/v13_e8_unit.cc tests/v13_local_fixture.h tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
build/v13-e8-db0-unit: $(DB0_TEST_OBJ)
build/v13-e8-unit build/v13-e8-db0-unit:
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_CORE_CONCURRENCY_TEST -g0 $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $< $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

build/v13-e8-edges build/v13-e8-db0-edges: tests/v13_e8_edges.cc $(CORE_TEST_OBJ)
build/v13-e8-db0-edges: $(DB0_TEST_OBJ)
build/v13-e8-edges build/v13-e8-db0-edges:
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g0 $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $^ -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm
.PHONY: v13-e8-edges
v13-e8-edges: build/v13-e8-edges build/v13-e8-db0-edges
	@status=0; for test in $^; do $$test || status=1; done; exit $$status

.PHONY: v13-e8-probe
v13-e8-probe: build/v13-e8-probe build/v13-e8-db0-probe
	@status=0; for test in $^; do $$test || status=1; done; exit $$status
build/v13-e8-probe build/v13-e8-db0-probe: tests/v13_e8_probe.cc tests/v13_e8_fit_fixture.h src/store/kvobj.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g0 -UNDEBUG $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $< -o $@ $(JELIBS)

.PHONY: v13-e8-layout
v13-e8-layout: build/v13-e8-layout build/v13-e8-db0-layout
	@status=0; for test in $^; do $$test || status=1; done; exit $$status
build/v13-e8-layout build/v13-e8-db0-layout: tests/v13_e8_layout.cc tests/v13_e8_fit_fixture.h tests/v13_e8_overwrite.h tests/v13_local_fixture.h $(CORE_TEST_OBJ)
build/v13-e8-db0-layout: $(DB0_TEST_OBJ)
build/v13-e8-layout build/v13-e8-db0-layout:
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -DTOMO_STORE_REGRESSION_TEST -g0 $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $< $(filter %.o,$^) -Wl,--strip-debug -o $@ $(JELIBS) $(LDLIBS) -lm

# Integration witness for the D-W5 owner handoff. This remains a failure
# until the reader has no write permission on a published score.
.PHONY: v13-e8-ownership
v13-e8-ownership: build/v13-e8-unit build/v13-e8-db0-unit
	@status=0; for test in $^; do $$test ownership || status=1; done; exit $$status

.PHONY: v13-e8-config
v13-e8-config: build/v13-e8-config build/v13-e8-db0-config
	@status=0; for test in $^; do $$test || status=1; done; exit $$status
build/v13-e8-config build/v13-e8-db0-config: tests/v13_e8_config.cc src/core/config.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) -I. $< -o $@
