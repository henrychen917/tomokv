# Additional isolated drivers; production fixture objects retain Makefile flags.
RL12STRICTFIX_DEPS := tests/rl12strictfix_unit.cc tests/core_concurrency_unit.cc tests/strict_order_checks.inc tests/rl12strictfix_checks.inc $(wildcard src/*/*.h) $(wildcard src/*/*.inc)
build/rl12strictfix-release.o: $(RL12STRICTFIX_DEPS)
	$(CXX) $(MDBQSBR_FLAGS) -O2 -c $< -o $@
build/rl12strictfix-asan.o: $(RL12STRICTFIX_DEPS)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined -c $< -o $@
build/rl12strictfix-tsan.o: $(RL12STRICTFIX_DEPS)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread -c $< -o $@
build/rl12strictfix-unit: build/rl12strictfix-release.o $(STRICTORDER_RELEASE_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -O2 $^ -o $@ $(LDLIBS) -lm
build/rl12strictfix-unit-asan: build/rl12strictfix-asan.o $(MDBQSBR_ASAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=address,undefined $^ -o $@ $(LDLIBS) -lm
build/rl12strictfix-unit-tsan: build/rl12strictfix-tsan.o $(MDBQSBR_TSAN_OBJ)
	$(CXX) $(MDBQSBR_FLAGS) -fsanitize=thread $^ -o $@ $(LDLIBS) -lm

# Named, uncounted prerequisite for gate_history's hidden-build watchdog.
# The builder checks source and binary digests even when every image is cached.
RL12STRICTFIX_BUILD_CORES ?= 0-111
RL12STRICTFIX_BUILD_JOBS ?= 24
.PHONY: build/rl12strictfix/negative-build
build/rl12strictfix/negative-build:
	python3 tests/rl12strictfix_controls.py --cores "$(RL12STRICTFIX_BUILD_CORES)" --jobs "$(RL12STRICTFIX_BUILD_JOBS)" --asan-f3
