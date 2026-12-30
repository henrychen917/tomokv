# C1p tests exercise the actual queue and blocking implementations without starting workers.
C1P_OBJ := $(filter-out $(BUILD_ROOT)/src/main.o $(BUILD_ROOT)/src/cmd/xshard.o,$(OBJ))
C1P_DEPS := tests/v13_c1p.mk $(wildcard src/core/*.h src/core/*.inc src/cmd/*.inc)
$(BUILD_ROOT)/v13-c1p-resume: tests/v13_c1p_resume.cc $(C1P_DEPS) $(C1P_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g0 $(JEFLAGS) -I. $< $(C1P_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-c1p-resume
v13-c1p-resume: $(BUILD_ROOT)/v13-c1p-resume
	@set -e; for case in BLMOVE XREAD; do $< $$case; done

$(BUILD_ROOT)/v13-c1p-pre: tests/v13_c1p_resume.cc $(C1P_DEPS) $(C1P_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -g0 -DTOMO_C1P_PRE $(JEFLAGS) -I. $< $(C1P_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-c1p-model
v13-c1p-model:
	python3 tests/v13_c1p_model.py

# Production owners, IO loops and connections, one pass of one worker at a time.
C1P_CLOCK := -Wl,--wrap=clock_gettime
$(BUILD_ROOT)/v13-c1p-unit: tests/v13_c1p_unit.cc $(C1P_DEPS) $(CORE_TEST_OBJ)
	$(CXX) $(filter-out -O2 -O3,$(CXXFLAGS)) -O0 -g1 $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) $(C1P_CLOCK) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-c1p-unit
v13-c1p-unit: $(BUILD_ROOT)/v13-c1p-unit
	$<

# src/core/handoff.h alone, raced by six threads. Every arm that breaks one rule has to fail.
# Whether the threads meet in a run is chance, less so on a busy machine: an arm has ten runs for it.
$(BUILD_ROOT)/v13-c1p-race: tests/v13_c1p_race.cc src/core/handoff.h
	$(CXX) -std=c++20 -O1 -g -Wall -Wextra -fsanitize=thread -pthread -I. $< -o $@

.PHONY: v13-c1p-race
v13-c1p-race: $(BUILD_ROOT)/v13-c1p-race
	TSAN_OPTIONS=halt_on_error=1 setarch -R $<
	@set -e; for arm in post-after-answer claim-early blind-claim; do \
	  n=1; while TSAN_OPTIONS=halt_on_error=1 setarch -R $< $$arm >/dev/null 2>&1; do \
	    if [ $$n = 10 ]; then echo "MISSED $$arm in $$n runs"; exit 1; fi; n=$$((n + 1)); done; \
	  echo "caught $$arm in run $$n"; done
