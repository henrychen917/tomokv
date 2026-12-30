# The registry's stamps against Redis's description of the commands; no server.
$(BUILD_ROOT)/v13-command-nature: tests/v13_command_nature.cc tests/v13_srvperf.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
