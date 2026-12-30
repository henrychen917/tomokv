# representation unit targets.
.PHONY: v13-representation-units v13-representation-abi
v13-representation-abi:
	python3 tests/v13_representation_abi.py $(CXX)

v13-representation-units: v13-representation-abi build/v13-representation-unit build/v13-representation-ndebug build/v13-representation-edges build/v13-representation-edges-ndebug
	ulimit -c 0; rc=0; for fixture in $(filter build/%,$^); do $$fixture || rc=1; done; exit $$rc

build/v13-representation-unit build/v13-representation-ndebug: tests/v13_representation_unit.cc
build/v13-representation-edges build/v13-representation-edges-ndebug: tests/v13_representation_edges.cc
build/v13-representation-%: tests/v13_representation.mk $(wildcard src/*/*.h src/*/*.inc)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(JEFLAGS) $(if $(findstring ndebug,$@),-DNDEBUG,-UNDEBUG) -I. $(filter %.cc,$^) \
	    -Wl,--wrap=mallocx,--wrap=sdallocx,--wrap=nallocx -o $@ $(JELIBS) $(LDLIBS)
