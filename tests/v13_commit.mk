# The commit words live in server.h, so this unit compiles all of what it checks.
$(BUILD_ROOT)/v13-commit-unit: tests/v13_commit_unit.cc tests/v13_committer.h $(CORE_TEST_OBJ) $(wildcard src/core/*.h src/core/*.inc)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
# For the same reason only the unit itself needs instrumentation.
build/v13-commit-tsan: tests/v13_commit_unit.cc tests/v13_committer.h $(CORE_TEST_OBJ) $(wildcard src/core/*.h src/core/*.inc)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g0 -O1 -fsanitize=thread -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm
