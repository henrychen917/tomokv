# Linked production schedules: the candidate must be current before these build.
# Gate invocations supply run-local paths; explicit offline censuses keep the
# established defaults and must deliberately request their docs output.
RLFIX5_BUILD_DIR ?= build/rlfix5/counts
RLFIX5_REPORT_DIR ?= build/rlfix5/counts
RLFIX5_STAMP ?= build/rlfix5-scopes

$(RLFIX5_STAMP): $(BIN) build/split/tomokv-split tests/rlfix5_scope.cc tools/rlfix5_proof.py tools/wave13_counts.py tools/rlfix5.mk
	python3 tools/rlfix5_proof.py build --arm post --build-dir "$(RLFIX5_BUILD_DIR)" --report-dir "$(RLFIX5_REPORT_DIR)"
	touch $@
