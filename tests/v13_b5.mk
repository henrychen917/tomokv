.PHONY: v13-b5-c1
v13-b5-c1: $(BUILD_ROOT)/v13-b5-request $(BUILD_ROOT)/v13-b5-c1
	@status=0; $< auto || status=1; $(BUILD_ROOT)/v13-b5-c1 || status=1; exit $$status
$(BUILD_ROOT)/v13-b5-request: tests/v13_b5_request.cc src/core/config.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< -o $@
$(BUILD_ROOT)/v13-b5-c1: tests/v13_b5_c1.cc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -UNDEBUG -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-b5-policy
v13-b5-policy: $(BUILD_ROOT)/v13-b5-policy
	$<
$(BUILD_ROOT)/v13-b5-policy: tests/v13_b5_policy.cc src/net/zc_calibrate.h
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -UNDEBUG -I. $< -o $@
# c1's private send cap is a build fact. Do not copy it into a tuning constant.
B5_C1_IOV = $(shell sed -n 's/^ *static constexpr uint32_t kMaxSendIov = \([0-9]*\);/\1/p' src/net/conn.h)
B5_SOCKET = -DTOMO_B5_SOCKET -DTOMO_B5_C1_IOV=$(B5_C1_IOV)
.PHONY: v13-b5-socket
v13-b5-socket: $(BUILD_ROOT)/v13-b5-socket
	$<
$(BUILD_ROOT)/v13-b5-socket: tests/v13_b5_socket.cc src/net/zc_calibrate.h $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $(JEFLAGS) -UNDEBUG $(B5_SOCKET) -DTOMO_B5_MERIT -I. $< $(CORE_TEST_OBJ) -o $@ $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-b5
v13-b5: v13-b5-policy v13-b5-socket v13-b5-c1 v13-b5-live

.PHONY: v13-b5-live
v13-b5-live: $(BUILD_ROOT)/v13-b5-live
	@ulimit -c 0; $<
$(BUILD_ROOT)/v13-b5-live: tests/v13_b5_live.cc tests/v13_b3s_mget.inc $(CORE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) -O0 -fno-access-control $(JEFLAGS) -I. $< $(filter-out $(BUILD_ROOT)/src/cmd/xshard.o,$(CORE_TEST_OBJ)) -o $@ -Wl,--wrap=mmap $(JELIBS) $(LDLIBS) -lm

.PHONY: v13-b5-wire
v13-b5-wire: $(BIN)
	python3 -B tests/v13_b5_wire.py $< $(B5_OUTPUT) --cpus $(B5_CPUS) --port $(B5_PORT)
