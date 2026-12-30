# b3s unit targets.
.PHONY: v13-b3s
v13-b3s: $(BUILD_ROOT)/v13-b3s
	@ulimit -c 0; $<
$(BUILD_ROOT)/v13-b3s: tests/v13_b3s_unit.cc $(wildcard src/net/*.h src/net/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -fno-access-control -ffunction-sections -I. $< -Wl,--gc-sections -o $@ $(LDLIBS)

.PHONY: v13-b3s-calibration
v13-b3s-calibration: $(BUILD_ROOT)/v13-b3s-calibration
	@ulimit -c 0; $<
$(BUILD_ROOT)/v13-b3s-calibration: tests/v13_b3s_calibration.cc src/net/zc_calibrate.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -UNDEBUG -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
