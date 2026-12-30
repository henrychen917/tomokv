# Serverless write descriptor schedules, including real parser and lane admissions.
DW2_DEPS := tests/v13_d_w2_unit.cc tests/v13_d_w2.mk $(wildcard src/*/*.h src/core/*.inc src/net/*.inc)
$(BUILD_ROOT)/v13-d-w2-unit: $(DW2_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-d-w2-db0-unit: $(DW2_DEPS) $(DB0_TEST_OBJ) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -DTOMO_SINGLE_DATABASE=1 -Dtomo=tomo_db0 -I. $< $(DB0_TEST_OBJ) $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-d-w2-asan: DW2_SAN := address,undefined
$(BUILD_ROOT)/v13-d-w2-tsan: DW2_SAN := thread
$(BUILD_ROOT)/v13-d-w2-asan $(BUILD_ROOT)/v13-d-w2-tsan: $(DW2_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -fsanitize=$(DW2_SAN) -fno-omit-frame-pointer -no-pie -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-d-w2-units
v13-d-w2-units: $(addprefix $(BUILD_ROOT)/v13-d-w2-,unit db0-unit index mget)
	@set -e; for unit in $^; do ./$$unit; done

$(BUILD_ROOT)/v13-d-w2-index: tests/v13_d_w2_index.cc $(wildcard src/net/*.h src/net/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -Wl,--wrap=_ZnamRKSt9nothrow_t -o $@

.PHONY: v13-d-w2-fault
v13-d-w2-fault: $(DW2_DEPS) tests/v13_d_w2_fault.py $(CORE_TEST_OBJ)
	python3 tests/v13_d_w2_fault.py $(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -I. $< $(CORE_TEST_OBJ) $(JELIBS) $(LDLIBS) -lm

$(BUILD_ROOT)/v13-d-w2-mget: tests/v13_d_w2_mget.cc $(DW2_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
