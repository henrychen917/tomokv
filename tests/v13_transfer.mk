build/v13-transfer-unit: tests/v13_transfer_unit.cc tests/v13_transfer.mk tests/core_concurrency_unit.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=mmap,--wrap=_Znwm,--wrap=pthread_mutex_lock

# O.L01: every end of a drain clears its deadline before it publishes Idle.
build/v13-transfer-deadline: tests/v13_transfer_deadline.cc src/core/client_transfer.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

# C.C14, M.M19, L.L08: live deliveries across moves, under random interleavings.
build/v13-transfer-cut: tests/v13_transfer_cut.cc tests/v13_transfer.mk tests/core_concurrency_unit.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm -Wl,--wrap=_Znwm

.PHONY: v13-transfer-unit
v13-transfer-unit: build/v13-transfer-unit build/v13-transfer-deadline build/v13-transfer-cut
	@set -e; for mode in omitted zero disabled oom move tracker monitor bcast subscriber drain; do $< $$mode; done
	build/v13-transfer-deadline
	@set -e; for mode in messages direct redirect flush routes walk tight drain oom; do build/v13-transfer-cut $$mode; done
