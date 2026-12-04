# vgpu-manager library (libvgpu-control.so) build entry.
#
# Thin wrapper around cmake + the hack/ scripts. Everything below is a
# convenience target for things you would otherwise do by hand:
#
#   make build                   build the .so
#   make docker-build            build the .so inside a CUDA docker image
#   make build-in-docker         same, but via an ephemeral run (no Dockerfile)
#   make check                   run all static checks (no GPU needed)
#   make check-all               the above plus the built .so's export surface
#   make cppcheck                just the C static analysis CI gates on
#   make check-abi-signatures    classify versioned APIs against a real <cuda.h>
#   make test-nogpu              run the GPU-less tests (no GPU, no CUDA needed)
#   make test-vulkan             run the Vulkan layer tests (mocked loader, no GPU)
#   make test-sanitize           the GPU-less and Vulkan tests under ASan+UBSan
#   make test-gpu-sanitize       the driver-API GPU tests against an instrumented library
#   make test-probes             long-running reclaim, fork and throttle probes (GPU)
#   make check-exports           verify ABI-conflict symbol exports on the built .so
#   make test                    build and run the smoke tests under test/
#   make help                    show this listing
#
# The static checks skip rather than fail when a tool they need is missing -
# cppcheck, or a <cuda.h> for the struct layout and ABI signature checks - so
# `make check` works on a bare machine. CI installs them, so nothing is skipped
# where it gates.
#
.DEFAULT_GOAL := help

LIBRARY_DIR     := $(dir $(abspath $(firstword $(MAKEFILE_LIST))))
BUILD_DIR       ?= $(LIBRARY_DIR)build
CUDA_HOME       ?= /usr/local/cuda
CMAKE           ?= cmake
DOCKER          ?= docker
# Whichever interpreter the host actually has. Pinning python3.12 meant the
# hack/ checks could not run in the CUDA container, whose Ubuntu base ships
# python3.8 or 3.10 - the scripts need 3.8+, not a specific minor.
PYTHON          ?= $(shell command -v python3.12 2>/dev/null || \
                          command -v python3 2>/dev/null || echo python3)
BASH            ?= bash
CMAKE_BUILD_TYPE ?= Release
# Build the CUDA-linked tools under tools/ (needs a CUDA toolkit). OFF lets
# every GPU-less check run on a plain machine -- what CI does.
WITH_CUDA_TOOLS ?= ON
# ASan+UBSan for the GPU-less tests. See VGPU_SANITIZE in CMakeLists.txt.
SANITIZE        ?= OFF
# The Vulkan implicit layer inside libvgpu-control.so (BUILD_VULKAN_LAYER in
# CMakeLists.txt).
BUILD_VULKAN_LAYER ?= ON
J               ?= $(shell nproc 2>/dev/null | awk '{print int(($$0+1)/2)}')
IMG             ?= ghcr.io/coldzerofear/vgpu-control:dev
CUDA_BASE_IMAGE ?= nvidia/cuda:13.4.2-devel-rockylinux8
DNF_MIRROR      ?= https://mirrors.ustc.edu.cn/rocky
TEST_DEVICE_ID  ?= 0
TEST_TIMEOUT    ?= 120

# Derived from the sources rather than hand-listed. The GPU side already
# discovers its binaries by glob; the list here used to be written out by hand,
# which is how test_dlsym_entry ended up compiled by build-tests and run by
# nothing. Helper sources in test/nogpu/ are not named test_*.c, so they stay
# out of this on their own.
NOGPU_TESTS     := $(patsubst %.c,%,$(notdir $(wildcard $(LIBRARY_DIR)test/nogpu/test_*.c)))
VULKAN_TESTS    := $(patsubst %.c,%,$(notdir $(wildcard $(LIBRARY_DIR)test/vulkan/test_*.c)))

SO_FILE         := $(BUILD_DIR)/libvgpu-control.so

SHELL := /usr/bin/env bash
.SHELLFLAGS := -o pipefail -ec

# -------- Help ------------------------------------------------------------
.PHONY: help
help: ## Show this help.
	@awk 'BEGIN {FS = ":.*##"; printf "\nUsage:\n  make \033[36m<target>\033[0m\n"} \
	      /^[a-zA-Z_0-9-]+:.*?##/ { printf "  \033[36m%-20s\033[0m %s\n", $$1, $$2 } \
	      /^##@/ { printf "\n\033[1m%s\033[0m\n", substr($$0, 5) }' $(MAKEFILE_LIST)

##@ Build

.PHONY: configure
configure: ## Run cmake to (re)configure the build tree.
	@mkdir -p $(BUILD_DIR)
	cd $(BUILD_DIR) && CUDA_HOME=$(CUDA_HOME) $(CMAKE) \
	    -DCMAKE_BUILD_TYPE=$(CMAKE_BUILD_TYPE) \
	    -DVGPU_WITH_CUDA_TOOLS=$(WITH_CUDA_TOOLS) \
	    -DVGPU_SANITIZE=$(SANITIZE) \
	    -DBUILD_VULKAN_LAYER=$(BUILD_VULKAN_LAYER) \
	    $(CMAKE_EXTRA_ARGS) \
	    $(LIBRARY_DIR)

.PHONY: build
build: configure ## Build libvgpu-control.so.
	$(MAKE) -C $(BUILD_DIR) -j$(J) vgpu-control

.PHONY: tools
tools: configure ## Build all aux tools (mem_occupy_tool, mem_view_tool, etc.).
	$(MAKE) -C $(BUILD_DIR) -j$(J)

.PHONY: all
all: build tools ## Build the .so and every aux tool.

.PHONY: clean
clean: ## Remove the build tree.
	rm -rf $(BUILD_DIR)

##@ Docker

.PHONY: docker-build
docker-build: ## Build libvgpu-control.so inside $(IMG) using the local Dockerfile.
	$(DOCKER) build --build-arg NVIDIA_CUDA_IMAGE=$(CUDA_BASE_IMAGE) --build-arg DNF_MIRROR=$(DNF_MIRROR) -t $(IMG) $(LIBRARY_DIR)

.PHONY: build-in-docker
build-in-docker: ## Build the .so in an ephemeral CUDA container (no local toolkit required).
	$(DOCKER) run -i --rm -v $(LIBRARY_DIR):/vgpu-library -w /vgpu-library -e DEBIAN_FRONTEND=noninteractive $(CUDA_BASE_IMAGE) sh -c '\
		if [ -n "$(DNF_MIRROR)" ]; then \
	      sed -e '\''s|^mirrorlist=|#mirrorlist=|g'\'' \
	          -e '\''s|^#baseurl=http://dl\.rockylinux\.org/\$$contentdir|baseurl=$(DNF_MIRROR)|g'\'' \
	          -i.bak /etc/yum.repos.d/Rocky-*.repo; \
	    fi && dnf clean all && dnf makecache && dnf install -y make cmake gcc-c++ $(PYTHON) && bash ./build.sh'

##@ Checks (no GPU needed)

.PHONY: check
check: check-hook-consistency check-struct-layout check-abi-signatures \
       check-session-paths cppcheck ## Run every static check.

.PHONY: check-hook-consistency
check-hook-consistency: ## Verify dispatch table / enum / wrapper alignment + ABI-conflict coverage.
	$(PYTHON) $(LIBRARY_DIR)hack/check_cuda_hook_consistency.py

.PHONY: check-struct-layout
check-struct-layout: ## Compare cuda-subset.h struct layouts vs real <cuda.h> on this host.
	$(PYTHON) $(LIBRARY_DIR)hack/check_struct_layout.py --cuda-home $(CUDA_HOME)

.PHONY: check-session-paths
check-session-paths: ## Reject compile-time paths that bypass session_path().
	$(BASH) $(LIBRARY_DIR)hack/check_session_paths.sh

.PHONY: cppcheck
cppcheck: ## Run the same cppcheck invocation CI gates on.
	@# -I library matters: without it cppcheck misresolves the NVML headers and
	@# invents an uninitvar in cuda_hook.c, so a hand-typed command disagrees
	@# with the gate. Keep this and the ci.yaml step identical.
	@# Skips rather than fails when cppcheck is absent, the way the struct
	@# layout check skips without a CUDA toolkit, so `make check` still runs
	@# on a machine that has only python3 and bash. The gate that must not be
	@# skipped is the ci.yaml job, which installs it.
	@if ! command -v cppcheck >/dev/null 2>&1; then \
	    echo "[SKIP] cppcheck not installed - no C static analysis"; \
	else \
	    cppcheck --enable=warning,performance,portability \
	        --std=c11 --inline-suppr --error-exitcode=1 \
	        --suppress=missingInclude --suppress=missingIncludeSystem \
	        -I $(LIBRARY_DIR)include -I $(LIBRARY_DIR). \
	        $(LIBRARY_DIR)src $(LIBRARY_DIR)tools; \
	fi

.PHONY: check-abi-signatures
check-abi-signatures: ## Classify every versioned API family against a real <cuda.h>.
	$(PYTHON) $(LIBRARY_DIR)hack/check_abi_signatures.py --cuda-home $(CUDA_HOME) --check-wrappers $(ARGS)

.PHONY: check-exports
check-exports: $(SO_FILE) ## Verify the built .so's export surface and DT_NEEDED.
	$(BASH) $(LIBRARY_DIR)hack/check_exported_symbols.sh $(SO_FILE) $(BUILD_VULKAN_LAYER)
	$(BASH) $(LIBRARY_DIR)hack/check_needed_libs.sh $(SO_FILE)

$(SO_FILE): build

.PHONY: check-all
check-all: check check-exports ## Every check: the static ones plus the built .so's exports.

##@ Tests (need GPU + NVIDIA driver)

.PHONY: build-tests
build-tests: ## Compile smoke tests under test/.
	@mkdir -p $(BUILD_DIR)
	cd $(BUILD_DIR) && CUDA_HOME=$(CUDA_HOME) $(CMAKE) \
	    -DCMAKE_BUILD_TYPE=$(CMAKE_BUILD_TYPE) \
	    -DVGPU_WITH_CUDA_TOOLS=$(WITH_CUDA_TOOLS) \
	    -DVGPU_SANITIZE=$(SANITIZE) \
	    -DBUILD_VULKAN_LAYER=$(BUILD_VULKAN_LAYER) \
	    -DBUILD_TESTS=ON \
	    -DBUILD_SM_NODE_TESTS=ON \
	    -DTEST_DEVICE_ID=$(TEST_DEVICE_ID) \
	    $(CMAKE_EXTRA_ARGS) \
	    $(LIBRARY_DIR)
	$(MAKE) -C $(BUILD_DIR) -j$(J)

# Same PASS/SKIP/FAIL vocabulary as test/run_all_tests.sh, 77 included: a test
# whose preconditions were absent must not report success. No LD_PRELOAD here --
# these need no driver, and the tests that want the interceptor install it
# themselves before re-execing.
# An empty list is a failure, not a pass: it means the glob stopped matching.
# $(1) = directory of the binaries, $(2) = their names.
define run_tests
	@fail=0; ran=0; \
	for t in $(2); do \
	  bin=$(1)/$$t; \
	  printf '=== %-36s ' "$$t"; \
	  if [[ ! -x $$bin ]]; then echo 'FAIL (not built)'; fail=1; continue; fi; \
	  ran=$$((ran + 1)); log=$$(mktemp); rc=0; \
	  timeout $(TEST_TIMEOUT) $$bin >$$log 2>&1 || rc=$$?; \
	  case $$rc in \
	    0)  echo 'PASS' ;; \
	    77) echo 'SKIP'; sed 's/^/  /' $$log ;; \
	    *)  echo "FAIL (rc=$$rc)"; sed 's/^/  /' $$log; fail=1 ;; \
	  esac; \
	  rm -f $$log; \
	done; \
	if [[ $$ran -eq 0 ]]; then echo 'FAIL: no tests were run'; fail=1; fi; \
	echo "ran $$ran test(s)"; \
	exit $$fail
endef

.PHONY: test-nogpu
test-nogpu: build-tests ## Run the GPU-less checks (no GPU, no CUDA needed).
	$(call run_tests,$(BUILD_DIR),$(NOGPU_TESTS))

.PHONY: test-vulkan
test-vulkan: build-tests ## Run the Vulkan layer tests against a mocked loader chain (no GPU).
ifeq ($(BUILD_VULKAN_LAYER),ON)
	$(call run_tests,$(BUILD_DIR)/test/vulkan,$(VULKAN_TESTS))
else
	@echo '[SKIP] BUILD_VULKAN_LAYER=$(BUILD_VULKAN_LAYER) - no Vulkan layer to test'
endif

.PHONY: test
# Runs the GPU-less checks first, deliberately. They are seconds long, need no
# driver, and cover what reading the code cannot: cross-process CAS, the refill
# election, sampling ownership and the fork hazard for sm_node; slot uniqueness
# under concurrent registration, byte-range lock exclusion at the real computed
# offsets, and record-preserving compaction for vmem_node. Running them here is
# also the only thing that makes them run at all -- a target nobody invokes is a
# test that quietly rots, which is the failure mode this suite exists to avoid.
#
# Depends on test-nogpu rather than repeating it: two prerequisites here would
# be eligible to run in parallel under -j, and the tests would race the build.
# Separate build tree: sanitized and plain objects never share one, so CI can
# cache both and a human can switch back and forth without a full rebuild.
.PHONY: test-sanitize
test-sanitize: ## Run the GPU-less and Vulkan tests under ASan+UBSan (no GPU, no CUDA needed).
	$(MAKE) -f $(lastword $(MAKEFILE_LIST)) test-nogpu test-vulkan \
	    SANITIZE=ON WITH_CUDA_TOOLS=$(WITH_CUDA_TOOLS) BUILD_DIR=$(LIBRARY_DIR)build-asan
	@# These tests do not load the library, so nothing else here would notice it no
	@# longer being instrumented, or crashing at load by exporting dlsym, until someone
	@# ran test-gpu-sanitize on a GPU.
	@# grep -c, not -q: pipefail would take the SIGPIPE of an early exit for a failure.
	@nm -D $(LIBRARY_DIR)build-asan/libvgpu-control.so | grep -c ' U __asan_' >/dev/null || \
	    { echo 'FAIL: the sanitized library is not instrumented'; exit 1; }
	@! nm -D --defined-only $(LIBRARY_DIR)build-asan/libvgpu-control.so | grep -cw dlsym >/dev/null || \
	    { echo 'FAIL: the sanitized library exports dlsym'; exit 1; }

# The hooks themselves under ASan+UBSan, on a GPU. The tests stay plain; only the
# library is instrumented. See test/run_gpu_sanitize.sh for what it does not cover.
.PHONY: test-gpu-sanitize
test-gpu-sanitize: build-tests ## Run the driver-API GPU tests against an instrumented library.
	$(MAKE) -f $(lastword $(MAKEFILE_LIST)) build \
	    SANITIZE=ON WITH_CUDA_TOOLS=OFF BUILD_DIR=$(LIBRARY_DIR)build-asan
	$(BASH) $(BUILD_DIR)/test/run_gpu_sanitize.sh $(BUILD_DIR)/test $(LIBRARY_DIR)build-asan/libvgpu-control.so

.PHONY: test-probes
test-probes: build-tests ## Run the long-running reclaim, fork and throttle probes (GPU).
	$(BASH) $(BUILD_DIR)/test/probes/run_probes.sh $(BUILD_DIR)/test/probes $(SO_FILE)

test: test-nogpu test-vulkan ## Build then run all tests with LD_PRELOAD of libvgpu-control.so.
	TEST_DEVICE_ID=$(TEST_DEVICE_ID) \
	    $(BASH) $(BUILD_DIR)/test/run_tests_with_env.sh $(BUILD_DIR)/test $(SO_FILE)

.PHONY: test-cuda13-abi
test-cuda13-abi: build-tests ## Run just the CUDA 13 ABI-conflict smoke test.
	LD_PRELOAD=$(SO_FILE) TEST_DEVICE_ID=$(TEST_DEVICE_ID) \
	    $(BUILD_DIR)/test/test_cuda13_abi
