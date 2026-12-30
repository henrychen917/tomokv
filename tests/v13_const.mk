# make -f Makefile -f tests/v13_const.mk build/v13-const-debt
build/v13-const-debt: tests/v13_const_debt.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $^ -Wl,--wrap=clock_gettime -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-debt-units
v13-debt-units: build/v13-const-debt
	@set -e; for mode in keyless expiry destroy parked grace evict all fair-expiry fair-destroy fair-evict; do $< "$$mode"; done
