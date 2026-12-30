# Exercise the same armed calls with each of the four release namespaces.
V13_DW1_UNITS := $(addprefix build/v13-d-w1-,default db0 strict strict-db0)
$(V13_DW1_UNITS): tests/tracking_exec_unit.cc tests/v13_d_w1.mk $(CORE_TEST_OBJ)
build/v13-d-w1-db0: $(DB0_TEST_OBJ)
build/v13-d-w1-strict build/v13-d-w1-strict-db0: $(filter-out %/main.o,$(STRICT_ENGINE_OBJ))
$(V13_DW1_UNITS):
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $(if $(findstring strict,$@),-DTOMO_STRICT_BUILD=1 -DTOMO_STRICT_ENGINE=1 -Dtomo=tomo_strict$(if $(findstring db0,$@),_db0),$(if $(findstring db0,$@),-Dtomo=tomo_db0)) $(if $(findstring db0,$@),-DTOMO_SINGLE_DATABASE=1) tests/tracking_exec_unit.cc $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=memcmp,--wrap=_Znwm

.PHONY: v13-d-w1-unit
v13-d-w1-unit: $(V13_DW1_UNITS)
	@set -e; for bin in $^; do \
	  echo "Running $$bin"; \
	  for mode in eval fcall first later scaling retry remote ties \
	      'wide 65535 4095' 'wide 65535 4096' 'wide 1 4098' 'wide 65536 4095' \
	      'expiry GET' 'expiry HGETALL' 'expiry MGET' \
	      'monitor 64 plain' 'monitor 128 plain' 'monitor 64 nested' 'monitor 128 nested' \
	      'eval resp2' 'fcall resp2' 'expiry GET resp2' 'expiry HGETALL resp2' 'expiry MGET resp2'; \
	  do "$$bin" $$mode; done; \
	done

# Lost invalidations, byte bounds of one root, exact key routes and the writer hold.
build/v13-d-w1-bounds: tests/v13_d_w1_bounds.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $^ -o $@ $(JELIBS) $(LDLIBS) -lm \
	  -Wl,--wrap=_Znwm,--wrap=_ZnwmRKSt9nothrow_t

.PHONY: v13-d-w1-bounds-unit
v13-d-w1-bounds-unit: build/v13-d-w1-bounds
	@set -e; for mode in control batch key spill frame remote reap routes tracking backlog coverage grouped window keyless \
	    'bytes fit' 'bytes over' 'bytes oversized' 'bytes unlimited' 'bytes crossing' \
	    'bytes fragments' 'bytes roots' 'bytes config'; do $< $$mode; done
