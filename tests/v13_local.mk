.PHONY: v13-local-unit
v13-local-unit: build/v13-local-unit
	$<
build/tests/v13_local_unit.o: tests/v13_local_fixture.h
build/v13-local-unit: build/tests/v13_local_unit.o $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=$(if $(filter 1,$(JE)),mallocx,malloc)

.PHONY: v13-local-observers
v13-local-observers: build/v13-local-observers
	$<
build/v13-local-observers: tests/v13_local_observers.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-local-aof
v13-local-aof: build/v13-local-aof
	$<
build/v13-local-aof: tests/v13_local_aof.cc tests/v13_local_fixture.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(filter %.o,$^) -o $@ $(JELIBS) $(LDLIBS) -lm

build/v13-local-aof-strict: tests/v13_local_aof.cc tests/v13_local_fixture.h $(filter-out %/src/main.o,$(STRICT_ENGINE_OBJ)) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(V13_LOG_STRICT_FLAGS) -I. $< $(filter %.o,$^) -o $@ -Wl,-S $(JELIBS) $(LDLIBS) -lm
