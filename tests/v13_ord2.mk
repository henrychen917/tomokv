# v13ord2 extension of the W12 claim-liveness model (TomoKV v1.3 wave 0; analysis, no product
# code). Standalone on purpose (no include of Makefile), like tests/v13_w12.mk:
#   taskset -c <your CPUs> make -f tests/v13_ord2.mk v13-ord2
# Exit status 0 only when the extension's verdict holds: c1 reaches the multi.inc:2094 analogue
# only in the live shape, the repaired variants never do, and every run is complete and live.
# The fixture is separate: tests/v13ord2_fixture.mk (it includes the Makefile).
ORD2_OUT ?= build/v13ord2
.PHONY: v13-ord2
v13-ord2:
	PYTHONDONTWRITEBYTECODE=1 python3 tests/claimlive_ord2.py --out $(ORD2_OUT)
