# In-memory FlatStore, real hash implementation and notification/AOF spies.
E3_SRC := $(filter-out tests/store_regression.cc,$(STORE_REGRESSION_SRC)) src/cmd/eviction.cc
E3_IMAGES := $(addprefix $(BUILD_ROOT)/e3/,unit db0 strict strict-db0)
E3_SAN := $(addprefix $(BUILD_ROOT)/e3/,asan tsan)
$(E3_IMAGES) $(E3_SAN): tests/v13_e3_unit.cc tests/store_regression.cc $(E3_SRC) \
                         $(wildcard src/*/*.h src/*/*.inc) tests/v13_e3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 -ffunction-sections -fdata-sections -Wno-invalid-offsetof \
	    -DTOMO_STORE_REGRESSION_TEST -I. -no-pie \
	    $(if $(findstring db0,$(@F)),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) \
	    $(if $(findstring strict,$(@F)),-DTOMO_STRICT_BUILD=1 -DTOMO_ORDER_STANDALONE) \
	    $(if $(filter asan,$(@F)),-O1 -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer) \
	    $(if $(filter tsan,$(@F)),-O1 -fsanitize=thread -fno-omit-frame-pointer) \
	    $< $(E3_SRC) $(if $(findstring db0,$(@F)),src/cmd/multidb.cc) \
	    $(if $(findstring strict,$(@F)),src/core/order_watermark.cc) -Wl,--gc-sections -o $@

.PHONY: v13-e3-units v13-e3-sanitizers
v13-e3-units: $(E3_IMAGES) $(BUILD_ROOT)/e3/wheel $(BUILD_ROOT)/e3/timer $(BUILD_ROOT)/e3/deadline $(BUILD_ROOT)/e3/worker $(BUILD_ROOT)/e3/registry $(BUILD_ROOT)/e3/pressure
	@set -e; for test in $^; do echo $$test; $$test; done
v13-e3-sanitizers: $(E3_SAN) $(BUILD_ROOT)/e3/timer-asan $(BUILD_ROOT)/e3/timer-tsan
	$(BUILD_ROOT)/e3/timer-asan
	TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R $(BUILD_ROOT)/e3/timer-tsan
	$(BUILD_ROOT)/e3/asan
	TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R $(BUILD_ROOT)/e3/tsan

$(BUILD_ROOT)/e3/deadline: tests/v13_e3_deadline.cc $(CORE_TEST_OBJ) $(wildcard src/*/*.h src/*/*.inc) tests/v13_e3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g0 -UNDEBUG -I. $< $(CORE_TEST_OBJ) -Wl,--wrap=clock_gettime,--strip-debug $(JELIBS) $(LDLIBS) -lm -o $@

$(BUILD_ROOT)/e3/wheel: tests/v13_e3_wheel.cc src/store/expire_calendar.h tests/v13_e3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 -I. $< -o $@

$(BUILD_ROOT)/e3/pressure: tests/v13_e3_pressure.cc tests/store_regression.cc $(E3_SRC) \
                             $(wildcard src/*/*.h src/*/*.inc) tests/v13_e3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 -ffunction-sections -fdata-sections -Wno-invalid-offsetof \
	    -DTOMO_STORE_REGRESSION_TEST -I. -no-pie $< $(E3_SRC) -Wl,--gc-sections -o $@

E3_TIMERS := $(addprefix $(BUILD_ROOT)/e3/,timer timer-asan timer-tsan)
$(E3_TIMERS): tests/v13_e3_timer.cc src/net/epoll.h tests/v13_e3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 -UNDEBUG -I. -no-pie \
	    $(if $(filter %-asan,$@),-O1 -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer) \
	    $(if $(filter %-tsan,$@),-O1 -fsanitize=thread -fno-omit-frame-pointer) $< -o $@

# As in S4, expose the real owner-side blocking registry to the fixture.
$(BUILD_ROOT)/e3/worker: tests/v13_e3_worker.cc $(S4_WORKER_DEFAULT) $(S4_HEADERS) tests/v13_e3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g0 -UNDEBUG -I. $< $(filter %.o,$^) \
	    -o $@ -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/e3/registry: tests/v13_e3_registry.cc tests/v13_calendar_bytes.h $(CORE_TEST_OBJ) $(wildcard src/store/*.h src/store/*.inc) tests/v13_e3.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g0 -UNDEBUG -DTOMO_STORE_REGRESSION_TEST -I. $< \
	    $(CORE_TEST_OBJ) -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm -o $@
