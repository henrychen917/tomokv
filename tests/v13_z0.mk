# z0 unit targets.
$(BUILD_ROOT)/v13-z0-unit: tests/v13_z0_unit.cc $(wildcard src/core/*config*)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -I. $< -o $@

$(BUILD_ROOT)/v13-z0-tail: tests/v13_z0_tail.cc src/net/zc_calibrate.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -UNDEBUG -I. -DTOMO_B5_SOCKET '-DTOMO_B5_C1_IOV=send_limits().vectors' $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
