# Same normal-runtime objects as the delivered server; the included tracking
# implementation adds only the test's batch-lock witness counter.
INFOFIX_UNIT ?= $(BUILD_ROOT)/infofix-latency-unit
# This witness retains main.o's executor bodies, including the split IO loop.
# It supplies its own entry point, so it needs the split traversal but no version wrapper.
INFOFIX_LINK = $(filter-out $(BUILD_ROOT)/src/cmd/latency_tracking.o,$(OBJ)) $(BUILD_ROOT)/src/core/pass_requests_split.o
$(INFOFIX_UNIT): tests/infofix_latency_unit.cc src/cmd/latency_tracking.cc $(INFOFIX_LINK) tools/infofix_latency.mk
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -I. -c tests/infofix_latency_unit.cc -o $(INFOFIX_UNIT).o
	$(CXX) $(CXXFLAGS) $(INFOFIX_LINK) $(INFOFIX_UNIT).o -o $@ -Wl,--wrap=clock_gettime $(JELIBS) $(LDLIBS) -lm
