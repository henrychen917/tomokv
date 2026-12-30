# Serverless owner, ROB, notification, TLS and send-frontier schedules.
build/v13-b6-unit: tests/v13_b6_unit.cc tests/captured_stderr.h tests/v13_b6.mk build/v13_b6_fixture.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g1 -I. -Ibuild $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-b6-unit
v13-b6-unit: build/v13-b6-unit
	@ulimit -c 0; python3 -B tests/v13_b6_check.py $<

# Reuse just the fixture definitions. The other files also contain unrelated suites and mains.
build/v13_b6_fixture.inc: tests/tlsclose2_unit.cc tests/core_concurrency_unit.cc tests/v13_b6.mk
	@mkdir -p $(@D)
	@{ sed '/^#include "core_concurrency_unit.cc"/,$$d' $<; \
	   sed '/^#ifdef TOMO_STRICT5POLL_ONLY/,$$d' tests/core_concurrency_unit.cc; \
	   echo '};'; sed -n '/^struct NetcmdRegression {/,/^    }$$/p' $<; echo '}; }'; } > $@

build/v13-b6-storage: tests/v13_b6_storage.cc tests/captured_stderr.h tests/v13_b6.mk $(wildcard src/net/*.h src/net/*.inc src/base/*.h src/exec/*.h src/core/client_budget.h)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. $< -Wl,--wrap=malloc -o $@ $(JELIBS) $(LDLIBS)

.PHONY: v13-b6-storage
v13-b6-storage: build/v13-b6-storage
	@ulimit -c 0; failed=0; for test in capacity overflow truncate pressure headroom lent room builders balance receipt wrong stop; do \
	  $< $$test || { echo "FAILED $$test"; failed=1; }; done; exit $$failed

# Standalone credit, concurrent reservation and segment tests. No server
# objects, allocator interposition by jemalloc or full sanitizer images.
build/v13-b6-storage-asan: private B6_SAN := address,undefined
build/v13-b6-storage-tsan: private B6_SAN := thread
build/v13-b6-storage-asan build/v13-b6-storage-tsan: tests/v13_b6_storage.cc tests/captured_stderr.h tests/v13_b6.mk $(wildcard src/net/*.h src/net/*.inc src/base/*.h src/exec/*.h)
	@mkdir -p $(@D)
	$(CXX) -std=c++20 -O1 -g1 -pthread -no-pie -fno-omit-frame-pointer -fsanitize=$(B6_SAN) -I. $< -Wl,--wrap=malloc -o $@

# Keep the original Tcl assertions intact. Upstream's obuf-limits is
# external:skip, so admit it only to a listener owned by run_file().
.PHONY: v13-b6-tcl
v13-b6-tcl: build/tomokv
	python3 -B tests/v13_b6_tcl.py --binary $< --mode 1s --cores $(B6_CORES) \
	  --port $(B6_PORT) --baseport $(B6_BASEPORT) --controller-port $(B6_CONTROLLER) \
	  --only-files unit/pubsub,unit/obuf-limits --output build/b6-tcl

# The full netcmd binary also links the listener-rebind fixture. Keep the
# output and TLS checks directly runnable across changes to that listener.
build/v13_b6_net.inc: tests/netcmd_unit.cc
	@mkdir -p $(@D)
	sed '/^int main(/,$$d' $< > $@

build/v13-b6-net: tests/v13_b6_net.cc build/v13_b6_net.inc tests/tlsserve_checks.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -g1 -I. -Itests -Ibuild $< $(filter-out build/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-b6-net
v13-b6-net: build/v13-b6-net
	@ulimit -c 0; set -e; for mode in output pubsub pubsub-timeout suppressed-retire receive; do $< $$mode; done
