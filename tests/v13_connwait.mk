# A connection that cannot go on costs its worker nothing (docs/design/sleep-and-wakeup.md).
# The binary, the Redis 7.4 oracle, the port and the CPUs come from the caller.
.PHONY: conn-wait conn-wait-beat conn-wait-model conn-handoff
CONN_WAIT_RUN = python3 -B tests/conn_wait.py --binary $(or $(BINARY),build/tomokv) --oracle $(ORACLE) \
	--port $(PORT) --cores $(CORES) --output $(OUTPUT)
conn-wait:
	$(CONN_WAIT_RUN)
conn-wait-beat:
	$(CONN_WAIT_RUN) --cases beat
conn-wait-model:
	python3 -B tests/v13_connwait_model.py
conn-handoff: $(BUILD_ROOT)/v13-b4-accept
	$< full
