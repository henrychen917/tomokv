.PHONY: v13-stats-units
v13-stats-units: build/v13-stats-tsan build/v13-stats-intents build/v13-stats-wrap build/v13-stats-strict
	ulimit -c 0; rc=0; for fixture in $^; do setarch x86_64 -R $$fixture || rc=1; done; exit $$rc

V13_STATS_OBJ := $(filter-out build/src/cmd/lbsignals.o build/src/cmd/t_server.o,$(CORE_TEST_OBJ))
build/v13-stats-tsan: tests/v13_stats_tsan.cc tests/v13_stats.mk src/cmd/lbsignals.cc src/cmd/t_server.cc $(V13_STATS_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -fno-access-control -fno-omit-frame-pointer \
	    -fsanitize=thread -no-pie -I. $< $(V13_STATS_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

build/v13-stats-wrap: tests/v13_stats_wrap.cc tests/v13_stats.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O0 -g1 -fno-access-control -I. $< $(CORE_TEST_OBJ) -o $@ \
	    -Wl,--strip-debug $(JELIBS) $(LDLIBS) -lm

build/v13-stats-strict: tests/v13_stats_strict.cc src/core/order_watermark.cc src/core/order_watermark.h tests/v13_stats.mk
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -DTOMO_STRICT_BUILD=1 -DTOMO_ORDER_STANDALONE -ffunction-sections \
	    -fdata-sections -I. $< src/core/order_watermark.cc -Wl,--gc-sections,--wrap=clock_gettime -o $@

build/v13-stats-intents: tests/v13_stats_intents.cc tests/v13_stats.mk $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -O1 -g1 -fno-access-control -fsanitize=thread -no-pie -I. \
	    $< $(CORE_TEST_OBJ) -o $@ -Wl,--strip-debug,--wrap=__tsan_atomic64_load $(JELIBS) $(LDLIBS) -lm
