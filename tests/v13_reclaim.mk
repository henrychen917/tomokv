# The command registry, allocator and MVCC store are the shipping objects. Count
# destruction at sized delete, independently of the queue's own diagnostics.
.PHONY: v13-reclaim-unit
v13-reclaim-unit: $(BUILD_ROOT)/v13-reclaim-unit
	$<

$(BUILD_ROOT)/v13-reclaim-unit: tests/v13_reclaim_unit.cc tests/v13_reclaim.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -I. $< $(CORE_TEST_OBJ) -o $@ \
	    -Wl,--strip-debug,--wrap=_ZdlPvm $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-reclaim-units
v13-reclaim-units: $(addprefix $(BUILD_ROOT)/v13-reclaim-,unit db0-unit move sync types db0-types turn calendar calendar-db0 worker)
	@set -e; ulimit -c 0; for test in $^; do "$$test"; done

$(BUILD_ROOT)/v13-reclaim-db0-unit: tests/v13_reclaim_unit.cc tests/v13_reclaim.mk $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< \
	    $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ -Wl,--strip-debug,--wrap=_ZdlPvm $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-reclaim-move: tests/v13_reclaim_move.cc tests/v13_d_w5_native.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -DTOMO_CORE_CONCURRENCY_TEST -I. $< \
	    $(CORE_TEST_OBJ) -o $@ -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-reclaim-sync: tests/v13_reclaim_sync.cc tests/v13_image_unit.cc tests/v13_save_fixture.h tests/flushfix2_fixture.h src/cmd/xshard.cc $(wildcard src/cmd/*.inc) $(V13_IMAGE_OBJECTS)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g0 -I. $< $(V13_IMAGE_OBJECTS) -o $@ \
	    -Wl,--strip-debug,--wrap=fdatasync $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-reclaim-types: tests/v13_reclaim_types.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -I. $< $(CORE_TEST_OBJ) -o $@ \
	    -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-reclaim-db0-types: tests/v13_reclaim_types.cc $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< \
	    $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

# Match the production objects' sanitizer, including the handler and QSBR
# implementations. No live server or fail-open retirement stub.
.PHONY: v13-reclaim-sanitizers
V13_RECLAIM_SAN := $(foreach mode,asan tsan,$(addprefix build/v13-reclaim-$(mode)-,unit move types))
v13-reclaim-sanitizers: $(V13_RECLAIM_SAN)
	@result=0; ulimit -c 0; for test in $^; do "$$test" || result=1; done; exit $$result

build/v13-reclaim-asan-%: build/mdbqsbr-asan/tests/v13_reclaim_%.o $(MDBQSBR_ASAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ \
	    $(if $(filter unit,$*),-Xlinker --wrap=_ZdlPvm) $(LDLIBS) -lm
build/v13-reclaim-tsan-%: build/mdbqsbr-tsan/tests/v13_reclaim_%.o $(MDBQSBR_TSAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $^ -o $@ \
	    $(if $(filter unit,$*),-Xlinker --wrap=_ZdlPvm) $(LDLIBS) -lm
build/mdbqsbr-asan/tests/v13_reclaim_move.o build/mdbqsbr-tsan/tests/v13_reclaim_move.o: tests/v13_d_w5_native.cc

$(BUILD_ROOT)/v13-reclaim-turn: tests/v13_reclaim_turn.cc src/core/round.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

V13_RECLAIM_CALENDAR := $(BUILD_ROOT)/v13-reclaim-calendar $(BUILD_ROOT)/v13-reclaim-calendar-db0
$(V13_RECLAIM_CALENDAR): tests/v13_reclaim_calendar.cc tests/store_regression.cc $(E3_SRC) $(wildcard src/*/*.h src/*/*.inc) tests/v13_reclaim.mk
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -g0 -ffunction-sections -fdata-sections -DTOMO_STORE_REGRESSION_TEST -I. \
	    $(if $(findstring db0,$(@F)),-DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0) \
	    $< $(E3_SRC) $(if $(findstring db0,$(@F)),src/cmd/multidb.cc) -Wl,--gc-sections -o $@


# The E3 owner driver includes the implementation of the blocking registry.
$(BUILD_ROOT)/v13-reclaim-worker: tests/v13_reclaim_worker.cc tests/v13_e3_worker.cc $(S4_WORKER_DEFAULT) $(S4_HEADERS)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g0 -UNDEBUG -I. $< $(filter %.o,$^) \
	    -o $@ -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm
