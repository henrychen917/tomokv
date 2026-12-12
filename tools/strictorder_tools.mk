STRICTORDER_FLAGS := -std=c++20 -O2 -g -Wall -Wextra -Wpedantic -pthread
STRICTORDER_HEADERS := tools/order_epoch_model.h tools/strictorder_support.h
.PHONY: strictorder-ubench strictorder-litmus strictorder-units
strictorder-ubench: $(BUILD_ROOT)/strictorder-ubench
strictorder-litmus: $(BUILD_ROOT)/strictorder-litmus $(BUILD_ROOT)/strictorder-litmus-negative-control
strictorder-units: $(BUILD_ROOT)/order-epoch-test $(BUILD_ROOT)/order-epoch-test-asan $(BUILD_ROOT)/order-epoch-test-tsan
$(BUILD_ROOT)/strictorder-ubench: tools/strictorder_ubench.cc $(STRICTORDER_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(STRICTORDER_FLAGS) $< -o $@
$(BUILD_ROOT)/strictorder-ubench-negative-control: tools/strictorder_ubench.cc $(STRICTORDER_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(STRICTORDER_FLAGS) -DSTRICTORDER_UBENCH_NEGATIVE_CONTROL $< -o $@
$(BUILD_ROOT)/strictorder-litmus: tools/strictorder_litmus.cc $(STRICTORDER_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(STRICTORDER_FLAGS) $< -o $@
$(BUILD_ROOT)/strictorder-litmus-negative-control: tools/strictorder_litmus.cc $(STRICTORDER_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(STRICTORDER_FLAGS) -DSTRICTORDER_NEGATIVE_CONTROL $< -o $@
$(BUILD_ROOT)/order-epoch-test: tests/order_epoch_model_test.cc $(STRICTORDER_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(STRICTORDER_FLAGS) $< -o $@
$(BUILD_ROOT)/order-epoch-test-asan: tests/order_epoch_model_test.cc $(STRICTORDER_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(STRICTORDER_FLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer $< -o $@
$(BUILD_ROOT)/order-epoch-test-tsan: tests/order_epoch_model_test.cc $(STRICTORDER_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(STRICTORDER_FLAGS) -O1 -fsanitize=thread -fno-omit-frame-pointer $< -o $@
