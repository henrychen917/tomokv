# b3v unit targets.
.PHONY: v13-b3v
v13-b3v: $(BUILD_ROOT)/v13-b3v
	@ulimit -c 0; $<
$(BUILD_ROOT)/v13-b3v: tests/v13_b3v_unit.cc $(wildcard src/net/*.h src/net/*.inc)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< -o $@ $(LDLIBS)
