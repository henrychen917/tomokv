# W12 claim-liveness model. No server code.
# Standalone on purpose (no include of Makefile, so K0's include of tests/v13_*.mk cannot recurse):
#   taskset -c <your CPUs> make -f tests/v13_w12.mk v13-w12
# Exit status 0 only when every c1 run passes D, L, F, C, Y, V, O and M and every control fires;
# revision 2 exits 1: it reports the c1 cycles and order-violation paths.
W12_OUT ?= build/v13w12
.PHONY: v13-w12
v13-w12:
	python3 tests/claimlive_model.py --out $(W12_OUT)
