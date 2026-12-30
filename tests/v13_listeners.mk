# listeners unit targets.
.PHONY: v13-listeners-units
v13-listeners-units: build/v13-listeners-unit
	ulimit -c 0; $<

V13_LISTENER_OBJ := $(filter-out build/src/core/listener.o build/src/cmd/t_server.o,$(CORE_TEST_OBJ))
build/v13-listeners-unit: tests/v13_listeners_unit.cc src/core/listener.cc src/cmd/t_server.cc tests/v13_listeners.mk $(V13_LISTENER_OBJ)
	$(CXX) $(CXXFLAGS) -O0 $(JEFLAGS) -I. $< $(V13_LISTENER_OBJ) -o $@ \
	    -Wl,--strip-debug,--wrap=getrlimit,--wrap=setrlimit,--wrap=socket,--wrap=accept4 \
	    -Wl,--wrap=_ZnamSt11align_val_t $(JELIBS) $(LDLIBS) -lm

v13-listeners-units: v13-listeners-candidate
.PHONY: v13-listeners-candidate
v13-listeners-candidate: build/v13-listeners-candidate
	ulimit -c 0; $<

build/v13-listeners-candidate: tests/v13_listeners_candidate.cc tests/v13_listeners_unit.cc src/core/listener.cc src/cmd/t_server.cc tests/v13_listeners.mk $(V13_LISTENER_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -fno-access-control $(JEFLAGS) -I. $< $(V13_LISTENER_OBJ) -o $@ \
	    -Wl,--strip-debug,--wrap=getrlimit,--wrap=setrlimit,--wrap=socket,--wrap=accept4 \
	    -Wl,--wrap=_ZnamSt11align_val_t $(JELIBS) $(LDLIBS) -lm
