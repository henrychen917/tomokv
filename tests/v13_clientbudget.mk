# Serverless schedules. Reuse the B6 fixture without any listener or worker.
build/v13-clientbudget-unit: tests/v13_clientbudget_unit.cc tests/v13_clientbudget.mk build/v13_b6_fixture.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -I. -Ibuild $< $(CORE_TEST_OBJ) -o $@ -Wl,--wrap=_Znwm $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-clientbudget-unit
v13-clientbudget-unit: build/v13-clientbudget-unit
	@ulimit -c 0; failed=0; for test in grammar active deficit frontier chunks argv spill output multi watch watch-alias watch-recovery deferred-child no-limit scatter pubsub tracking monitor move move-tracker cross-io largest percent exempt reset shutdown pending off; do \
	  $< $$test || { echo "FAILED $$test"; failed=1; }; done; exit $$failed

build/v13-clientbudget-balance-asan: private SANITIZE_BUDGET := address,undefined
build/v13-clientbudget-balance-tsan: private SANITIZE_BUDGET := thread
build/v13-clientbudget-balance-asan build/v13-clientbudget-balance-tsan: tests/v13_clientbudget_balance.cc src/core/client_budget.h tests/v13_clientbudget.mk
	@mkdir -p $(@D)
	$(CXX) -std=c++20 -O1 -g1 -pthread -no-pie -fno-omit-frame-pointer -fsanitize=$(SANITIZE_BUDGET) -I. $< -o $@
