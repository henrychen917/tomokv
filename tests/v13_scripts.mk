# Production parser, owner phases and Lua VMs. No listen sockets or worker loops.
V13_SCRIPTS_OBJ := $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ))
build/v13-scripts-wave.inc: tests/scriptonewave_unit.cc tests/atomic_survivors_unit.cc
	@mkdir -p build
	sed '/^int main(/,$$d' $< >$@
build/v13-scripts-unit: tests/v13_scripts_unit.cc build/v13-scripts-wave.inc tests/v13_scripts.mk $(V13_SCRIPTS_OBJ) src/cmd/xshard.cc $(wildcard src/cmd/*.inc)
	$(CXX) $(CXXFLAGS) -O0 -g1 $(JEFLAGS) -I. $< $(V13_SCRIPTS_OBJ) -o $@ -Wl,--strip-debug,--wrap=_ZN4tomo20script_pcall_libraryEP9lua_Statej,--wrap=_ZN4tomo6Server22detect_physical_memoryEv $(JELIBS) $(LDLIBS) -lm
build/v13-scripts-race: tests/v13_scripts_race.cc src/cmd/script_source_cache.h tests/v13_scripts.mk
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -O1 -g1 -fsanitize=thread -I. $< -o $@
.PHONY: v13-scripts-race
v13-scripts-race: build/v13-scripts-race
	timeout 120s setarch -R ./$<
.PHONY: v13-scripts-unit
v13-scripts-unit: build/v13-scripts-unit
	ulimit -c 0; rc=0; for c in cache churn collector registry materialize stage workbench live conflict stack cycles small-stack hook patterns; do timeout 25s $< $$c || rc=1; done; exit $$rc
