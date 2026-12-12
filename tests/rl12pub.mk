# A named, uncounted build dependency for the broad correctness row. Every call
# verifies source and image digests, including when all seven images are cached.
RL12PUB_BUILD_CORES ?= 0-111
RL12PUB_OUTPUT ?= build/rl12pub/negative-build
.PHONY: build/rl12pub/negative-build
build/rl12pub/negative-build:
	python3 tests/rl12pub_controls.py --build-only --cores "$(RL12PUB_BUILD_CORES)" --output "$(RL12PUB_OUTPUT)"
