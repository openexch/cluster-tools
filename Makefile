.PHONY: test fast full
FAST_DIR ?= build/fast
FULL_DIR ?= build-full
JOBS ?= $(shell nproc)

# Keep a deterministic sample. Bridge properties hard-code their run counts in CTest.
SLOW_TESTS := ^(bridge[.](domain|twolane)|bridge[.]zero_alloc|.*negative_controls|bridge[.]main|forwarder[.]main)
test fast:
	cmake -S . -B "$(FAST_DIR)" -DWITH_AERON=OFF -DWITH_CODECS=OFF
	cmake --build "$(FAST_DIR)" --parallel "$(JOBS)"
	CT_FORWARDER_PROPERTY_SEEDS=20 CT_PROPERTY_RUNS=20 ctest --test-dir "$(FAST_DIR)" -E '$(SLOW_TESTS)' --output-on-failure --no-tests=error

# Configure the pinned Aeron and bridge build as described in README.md first.
full:
	cmake --build "$(FULL_DIR)" --parallel "$(JOBS)"
	ctest --test-dir "$(FULL_DIR)" --output-on-failure --no-tests=error
