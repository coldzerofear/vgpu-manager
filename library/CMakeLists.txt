# Copyright 2024-2026 coldzerofear
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

cmake_minimum_required(VERSION 3.5)
# ASM: src/dlsym_entry.S provides the exported dlsym entry point.
project(vgpu C CXX ASM)

# GNU C11, pinned. GCC 15 and later default to C23, where an empty parameter list
# means no parameters: the hook tables' function pointers (cuda_sym_t, driver_sym_t)
# are declared unprototyped and called with arguments, which C23 rejects ("too many
# arguments to function", 1718 errors with -std=gnu2x). C11 rather than C17:
# C_STANDARD 17 needs CMake 3.21, and the two differ only in defect fixes.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

add_definitions(-D_GNU_SOURCE)
#add_compile_options(-Wall -Wshadow -Werror -Wno-format)
add_compile_options(-Wall -Wshadow -Werror=format-truncation=0)
# A function that falls off its end returns garbage, and the build let it
# through once (8c86f7f). Not a warning to read past.
add_compile_options(-Werror=return-type)

include_directories(${CMAKE_SOURCE_DIR})

if (${ENABLE_DEBUG})
    add_compile_options(-g -O0)
else ()
    add_compile_options(-g -O2)
endif ()

if (NOT DEFINED ENV{CUDA_HOME})
    set(CUDA_HOME /usr/local/cuda)
else()
    set(CUDA_HOME $ENV{CUDA_HOME})
endif()


set(STATIC_C_LIBRARIES -static-libgcc -static-libstdc++ -pthread)

if (${USE_ORIGINAL})
    add_definitions(-DUSE_ORIGINAL)
endif ()

# ---------------------------------------------------------------------------
# Sanitizers (CI: the GPU-less tests run twice, once plain and once here).
#
# This library's correctness lives in mmap'd shared regions, file locks,
# atomics and fork handling, where a wrong offset or a missed bound is a
# silent memory error rather than a failed assertion. ASan+UBSan turn those
# into a failing test. Deliberately global rather than per-target: the test
# executables link the same sources the .so is built from, and sanitizing
# only one side is how ODR/ABI mismatches appear.
#
# Up here because add_compile_options() only reaches targets created after it:
# below add_library(vgpu-control) it silently left the library itself out.
# ---------------------------------------------------------------------------
option(VGPU_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
if(VGPU_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# Vulkan implicit layer (docs/how_to_develop_vulkan_implicit_layer.md), linked
# into libvgpu-control.so: the loader dlopens the same file that is preloaded
# and gets the same link map, so both sides share one copy of the library state.
#
# An OBJECT library because it needs its own flags: the vendored headers, and
# VK_NO_PROTOTYPES so that nothing can reference a libvulkan symbol -- the
# library must not grow a DT_NEEDED (hack/check_needed_libs.sh).
option(BUILD_VULKAN_LAYER "Build the Vulkan implicit layer into libvgpu-control.so" ON)
set(VGPU_VULKAN_OBJECTS "")
if(BUILD_VULKAN_LAYER)
    add_library(vgpu-vulkan OBJECT
        include/vulkan/layer.h
        include/vulkan/dispatch.h
        include/vulkan/physdev.h
        include/vulkan/hooks_memory.h
        include/vulkan/vk_budget.h
        include/vulkan/hooks_alloc.h
        src/vulkan/layer.c
        src/vulkan/dispatch.c
        src/vulkan/physdev.c
        src/vulkan/hooks_memory.c
        src/vulkan/hooks_alloc.c)
    set_target_properties(vgpu-vulkan PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(vgpu-vulkan PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan-headers)
    target_compile_definitions(vgpu-vulkan PRIVATE VK_NO_PROTOTYPES)
    set(VGPU_VULKAN_OBJECTS $<TARGET_OBJECTS:vgpu-vulkan>)
endif()

# controller related
add_library(vgpu-control SHARED
    include/hook.h
    include/array_size.h
    include/vmem_table.h
    include/slot_table.h
    include/cgroup_match.h
    include/cuda-subset.h
    include/nvml-subset.h
    include/cuda-helper.h
    include/nvml-helper.h
    include/metrics.h
    include/session.h
    include/sm_delta.h
    include/checkpoint_provider.h
    include/vdpau/vdpau.h
    src/cuda_originals.c
    src/nvml_originals.c
    src/cuda_hook.c
    src/nvml_hook.c
    src/loader.c
    src/dlsym_entry.S
    src/register.c
    src/session.c
    src/config_io.c
    src/checkpoint_provider.c
    src/util.c
    src/lock.c
    src/metrics.c
    include/orphan.h
    src/orphan.c
    ${VGPU_VULKAN_OBJECTS})
target_link_libraries(vgpu-control ${STATIC_C_LIBRARIES} ${CMAKE_DL_LIBS})
target_compile_options(vgpu-control PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++11>)

# Tighten the dynamic-symbol surface of libvgpu-control.so.
#
# Without this, every non-static C function in the .so (~80 internal
# helpers like formatUuid / cleanup_vmem_nodes / accumulate_used_memory)
# leaks into .dynsym, where they are available for NVIDIA-ICD /
# loader-side global-symbol resolution to collide with. Keeping the
# export surface narrow at the source avoids that risk without needing
# a heavier remediation like splitting the .so.
#
# Implementation: linker version script alone. We deliberately do NOT
# pair it with -fvisibility=hidden — the compile-time hidden attribute
# forces STV_HIDDEN on every symbol, which the linker cannot promote
# back to global through `global:` patterns. Result of trying both: the
# .so ends up with only the explicitly tagged symbols (dlsym +
# vkNegotiate) and every cu*/nvml* hook becomes invisible — totally
# breaks LD_PRELOAD.
#
# Version-script-only is the standard approach: every symbol stays at
# default visibility through compilation, and the linker's `local: *;`
# below hides everything not matched by `global:`. This produces the
# desired narrow .dynsym (only cu* + nvml* + dlsym, the lupine provider
# lookups, and vkNegotiate* when BUILD_VULKAN_LAYER is ON) AND
# preserves the LD_PRELOAD intercept path.
#
# Applied only to the vgpu-control library — the mem_*_tool /
# virt_mem_tool executables below are unaffected (they contain main()
# which must stay externally visible regardless).
set(VGPU_EXPORTS_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/deploy/libvgpu-control.exports.ld)
# ASan's own start-up calls dlsym. With ours exported it lands in instrumented
# code before the shadow memory exists and crashes, so a sanitized library keeps
# the interceptor to itself. For testing only: code reaching CUDA through dlsym
# (the CUDA runtime, for one) then bypasses the hooks.
if(VGPU_SANITIZE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${VGPU_EXPORTS_SCRIPT})
    file(READ ${VGPU_EXPORTS_SCRIPT} _vgpu_exports)
    string(REGEX REPLACE "\n[ \t]*dlsym;" "\n" _vgpu_exports "${_vgpu_exports}")
    set(VGPU_EXPORTS_SCRIPT ${CMAKE_CURRENT_BINARY_DIR}/libvgpu-control.sanitize.exports.ld)
    file(WRITE ${VGPU_EXPORTS_SCRIPT} "${_vgpu_exports}")
endif()
target_link_options(vgpu-control PRIVATE
    "LINKER:--version-script=${VGPU_EXPORTS_SCRIPT}")
# Re-link if the version script changes — CMake does not infer this
# dependency from -Wl,--version-script.
set_property(TARGET vgpu-control APPEND PROPERTY
    LINK_DEPENDS ${VGPU_EXPORTS_SCRIPT})

# Our own calls to our own exported symbols bind directly instead of going
# through the PLT — load_necessary_data() runs on every hook entry, so this
# is worth the flag. Only affects references made from inside this library;
# our symbols stay interposable from the outside, which is what the preload
# mechanism relies on.
include(CheckCCompilerFlag)
check_c_compiler_flag(-fno-semantic-interposition VGPU_HAS_NO_SEMANTIC_INTERPOSITION)
if(VGPU_HAS_NO_SEMANTIC_INTERPOSITION)
    target_compile_options(vgpu-control PRIVATE -fno-semantic-interposition)
endif()

# ---------------------------------------------------------------------------
# Build-time integrity checks for the CUDA hook layer.
#
# These scripts are intentionally split out of C code into Python/Bash so
# they can scan the entire dispatch table / enum / wrapper set without
# hand-maintaining a parallel list inside cuda-helper.h. See hack/*.
#
# VGPU_RUN_HOOK_CHECKS=OFF disables all three (useful for offline builds).
# ---------------------------------------------------------------------------
option(VGPU_RUN_HOOK_CHECKS "Run hack/check_*.* during build" ON)


if(VGPU_RUN_HOOK_CHECKS)
    find_package(Python3 COMPONENTS Interpreter)

    if(Python3_Interpreter_FOUND)
        # Pre-build: static consistency between dispatch table, enum order,
        # wrappers, and ABI-conflict family coverage. Always runs; failure
        # stops the build.
        add_custom_target(vgpu_check_hook_consistency ALL
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/hack/check_cuda_hook_consistency.py
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            COMMENT "[vgpu] check CUDA hook registration consistency"
            VERBATIM)
        add_dependencies(vgpu-control vgpu_check_hook_consistency)

        # Pre-build: struct layout validation against the real <cuda.h>.
        # The script itself exits 0 with [SKIP] if no cuda.h is present, so
        # this never blocks builds in environments without a CUDA toolkit.
        add_custom_target(vgpu_check_struct_layout ALL
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/hack/check_struct_layout.py
                    --cuda-home ${CUDA_HOME}
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            COMMENT "[vgpu] check cuda-subset.h struct layout vs real <cuda.h>"
            VERBATIM)
        add_dependencies(vgpu-control vgpu_check_struct_layout)
    else()
        message(WARNING "Python3 not found - skipping hack/check_*.py hook checks")
    endif()

    # Post-build: verify the linked .so exports BOTH ABI versions of every
    # conflict family. Only requires nm + bash.
    add_custom_command(TARGET vgpu-control POST_BUILD
        COMMAND bash
                ${CMAKE_CURRENT_SOURCE_DIR}/hack/check_exported_symbols.sh
                $<TARGET_FILE:vgpu-control> ${BUILD_VULKAN_LAYER}
        COMMENT "[vgpu] check ABI-conflict symbol exports in libvgpu-control.so"
        VERBATIM)

    # Post-build: no DT_NEEDED beyond the C library. A sanitized library links
    # the sanitizer runtimes and is for testing only.
    if(NOT VGPU_SANITIZE)
        add_custom_command(TARGET vgpu-control POST_BUILD
            COMMAND bash
                    ${CMAKE_CURRENT_SOURCE_DIR}/hack/check_needed_libs.sh
                    $<TARGET_FILE:vgpu-control>
            COMMENT "[vgpu] check DT_NEEDED of libvgpu-control.so"
            VERBATIM)
    endif()

    # Pre-build: forbid __attribute__((constructor)) / ((destructor)) in
    # library/src/. .init_array entries run at .so load time inside every
    # LD_PRELOAD'd process — concurrent with NVIDIA ICD bringup — and are
    # a known root-cause candidate for the unsolved Step C regression (see
    # note 2026-04-28-vk-trace-isaac-sim.md). We rely on (no constructors +
    # no NVIDIA DT_NEEDED + narrow .dynsym + manifest gating) to neutralize
    # that risk class without splitting the .so. This guard preserves
    # the no-constructors invariant.
    add_custom_target(vgpu_check_no_constructors ALL
        COMMAND bash
                ${CMAKE_CURRENT_SOURCE_DIR}/hack/check_no_constructors.sh
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "[vgpu] check no constructor/destructor attributes in src/"
        VERBATIM)
    add_dependencies(vgpu-control vgpu_check_no_constructors)

    # Pre-build: forbid paths concatenated at compile time from TMP_DIR /
    # VGPU_MANAGER_PATH. Those resolve to the pre-session location always, so
    # inside a session they name a file nothing creates -- the open() fails and
    # the caller carries on unprotected. Needs the preprocessor, since the
    # concatenation is written in macro names rather than in the path it makes.
    add_custom_target(vgpu_check_session_paths ALL
        COMMAND bash
                ${CMAKE_CURRENT_SOURCE_DIR}/hack/check_session_paths.sh
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "[vgpu] check session path routing in src/"
        VERBATIM)
    add_dependencies(vgpu-control vgpu_check_session_paths)

    # Pre-build: forbid public dlsym() calls in library/src/. We export our
    # own dlsym, so such a call resolves back into the interceptor instead
    # of libc. Bootstrapping real_dlsym uses dlvsym(), which we do not
    # export, and stays allowed.
    add_custom_target(vgpu_check_no_public_dlsym ALL
        COMMAND bash
                ${CMAKE_CURRENT_SOURCE_DIR}/hack/check_no_public_dlsym.sh
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "[vgpu] check no public dlsym() calls in src/"
        VERBATIM)
    add_dependencies(vgpu-control vgpu_check_no_public_dlsym)
endif()

# ---------------------------------------------------------------------------
# Optional: compile the smoke tests in test/.
# Disabled by default to keep the main build light. Enable with:
#   cmake -DBUILD_TESTS=ON ..
# The test/ subdir self-skips if no CUDA toolkit is locatable.
# ---------------------------------------------------------------------------
option(BUILD_TESTS "Build smoke tests under test/" OFF)
if(BUILD_TESTS)
    add_subdirectory(test)
endif()

# ---------------------------------------------------------------------------
# Shared-region checks (sm_node token bucket, vmem_node ledger).
#
# Built and run separately from test/ because they need NEITHER CUDA nor a GPU:
# they fork processes over a real MAP_SHARED region and assert the properties
# those regions rest on -- that concurrent cross-process CAS deductions lose
# nothing, that the refill election admits at most one winner per period, that
# the vmem ledger keeps one slot per PID under concurrent registration, and that
# its per-device byte-range lock actually excludes at the offsets lock.c
# computes. All are exactly the kind of thing that cannot be checked by reading
# the code, and all can run in ordinary CI.
#
#   cmake -DBUILD_SM_NODE_TESTS=ON .. && make test_sm_node_shared
#   ./test_sm_node_shared
#   ./test_vmem_region_concurrency
# ---------------------------------------------------------------------------
#
# Live in test/nogpu/ rather than test/ on purpose: test/CMakeLists.txt does
# file(GLOB "test_*.c") and builds everything it finds against the CUDA
# includes only. A file there that includes hook.h fails to compile the moment
# anyone configures with -DBUILD_TESTS=ON. The subdirectory keeps the two test
# families apart -- test/ needs a GPU and links CUDA, test/nogpu/ needs neither.
#
# Found here rather than next to the first target that links it, because every
# GPU-less test below needs it and find_package has to precede them all.
# THREADS_PREFER_PTHREAD_FLAG asks for -pthread over -lpthread, which sets the
# compile flag too.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# Sources that touch neither CUDA nor NVML, shared by the GPU-less test and
# the session-config tool so neither has to restate the library's own file
# handling (region layout, locking, path derivation).
set(VGPU_NODRIVER_SRCS
    src/session.c src/config_io.c src/util.c src/lock.c src/metrics.c src/orphan.c)

option(BUILD_SM_NODE_TESTS "Build the GPU-less shared-region checks" OFF)
if(BUILD_SM_NODE_TESTS)
    add_executable(test_sm_node_shared test/nogpu/test_sm_node_shared.c)
    target_include_directories(test_sm_node_shared PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    add_executable(test_vmem_region_concurrency test/nogpu/test_vmem_region_concurrency.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_vmem_region_concurrency PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(test_vmem_region_concurrency PRIVATE -Wl,--wrap=fcntl)

    add_executable(test_gpu_device_lock test/nogpu/test_gpu_device_lock.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_gpu_device_lock PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(test_gpu_device_lock PRIVATE
        -Wl,--wrap=fcntl -Wl,--wrap=nanosleep -Wl,--wrap=pthread_mutex_lock)

    # Exercise production path derivation and the config writer against a
    # temporary session using the driver-free sources.
    add_executable(test_session_paths test/nogpu/test_session_paths.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_session_paths PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # The cgroup ownership decision. Header-only, and the cases in it are the
    # 100-case matrix (cgroup v1/v2 x cgroupns private/host x pid modes)
    # captured from a real host -- including the nested-cgroup rows that an
    # earlier boundary check got wrong.
    add_executable(test_cgroup_match test/nogpu/test_cgroup_match.c)
    target_include_directories(test_cgroup_match PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Container PID identification: the cgroup-namespace regression that made
    # device_pid_in_same_container() reject every pid on kernels below 4.6,
    # plus the fd-based GPU-in-use test and its no-leak property. In util.c so
    # it is reachable without a driver, same as test_cgroup_parse above.
    add_executable(test_container_pid test/nogpu/test_container_pid.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_container_pid PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(test_container_pid PRIVATE -Wl,--wrap=stat -Wl,--wrap=__xstat)

    # Bounds checks for the cgroup line parser. It lives in util.c precisely so
    # it can be reached without the driver: the overflow it pins down survived
    # because the parser was buried in cuda_hook.c where nothing could test it.
    # The NSpid parser that tells a process its own entry among host PIDs.
    add_executable(test_nspid_parse test/nogpu/test_nspid_parse.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_nspid_parse PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    # Zombie detection from /proc/<pid>/stat: comm parsing, the thread count,
    # and real processes (a main thread that exited under a live worker, a
    # comm that looks like a state, an unreaped child).
    add_executable(test_proc_stat_zombie test/nogpu/test_proc_stat_zombie.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_proc_stat_zombie PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_executable(test_cgroup_parse test/nogpu/test_cgroup_parse.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_cgroup_parse PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Pins the mode the library leaves its shared state in, including the
    # umask immunity that is the reason it is an fchmod and not an open() mode.
    add_executable(test_shared_file_mode test/nogpu/test_shared_file_mode.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_shared_file_mode PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Drives the provider ABI against a concurrent reader, so it needs the
    # provider too -- the rewrite it checks is the provider.s.
    add_executable(test_session_pids_concurrency
        test/nogpu/test_session_pids_concurrency.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_session_pids_concurrency PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Stand-in downstream provider loaded with dlopen() by the provider tests.
    add_library(session_downstream_fixture SHARED
        test/nogpu/session_downstream_fixture.c)
    target_include_directories(session_downstream_fixture PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Checkpoint provider ABI, fail-closed paths and downstream chaining, with
    # the real provider source over a temporary session tree (no GPU).
    add_executable(test_session_provider
        test/nogpu/test_session_provider.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_session_provider PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(test_session_provider PRIVATE
        SESSION_FIXTURE_SO_PATH="$<TARGET_FILE:session_downstream_fixture>")
    add_dependencies(test_session_provider session_downstream_fixture)

    add_executable(test_device_config_env
        test/nogpu/test_device_config_env.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_device_config_env PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    add_executable(test_sm_node_init_lock
        test/nogpu/test_sm_node_init_lock.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_sm_node_init_lock PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(test_sm_node_init_lock PRIVATE -Wl,--wrap=fcntl -Wl,--wrap=sm_node_file_map)

    # Orphaned export accounting (include/orphan.h): the data codec and fdinfo
    # parser, the registry with real epolls over eventfds, and the accounting
    # path of get_used_gpu_memory_by_device() over a faked NVML, which needs the
    # whole library the way test_session_pids_concurrency does.
    add_executable(test_orphan_codec test/nogpu/test_orphan_codec.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_orphan_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_executable(test_orphan_registry test/nogpu/test_orphan_registry.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_orphan_registry PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_executable(test_orphan_checker test/nogpu/test_orphan_checker.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_orphan_checker PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    # Interposes open() over the library's sources linked into it.
    add_executable(test_orphan_checker_lock test/nogpu/test_orphan_checker_lock.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_orphan_checker_lock PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(test_orphan_checker_lock PRIVATE -Wl,--wrap=fcntl -Wl,--wrap=close)
    add_executable(test_orphan_accounting
        test/nogpu/test_orphan_accounting.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_orphan_accounting PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    # The release hooks mark an object released before the driver frees it:
    # the hook runs for real, the driver entry is a stub that looks.
    add_executable(test_orphan_release_order
        test/nogpu/test_orphan_release_order.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_orphan_release_order PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_executable(test_orphan_export_refusal
        test/nogpu/test_orphan_export_refusal.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_orphan_export_refusal PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    # Contexts, modules and context limits against the memory limit: the hooks
    # run for real over a fake driver and a fake NVML.
    add_executable(test_driver_growth_limit
        test/nogpu/test_driver_growth_limit.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_driver_growth_limit PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_options(test_driver_growth_limit PRIVATE -Wl,--wrap=load_necessary_data -Wl,--wrap=calloc)
    target_compile_definitions(test_driver_growth_limit PRIVATE VGPU_TEST_DRIVER_ROUTES)
    # libcuda that cannot be opened (a graphics,utility container): the real
    # loader, so the whole library the way test_session_pids_concurrency has it.
    add_executable(test_cuda_absent
        test/nogpu/test_cuda_absent.c
        src/cuda_originals.c
        src/nvml_originals.c
        src/cuda_hook.c
        src/nvml_hook.c
        src/loader.c
        src/register.c
        src/checkpoint_provider.c
        ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_cuda_absent PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Header-only: exercises the inline sm_delta_step directly, plus a frozen
    # replica of the removed formula for the MAE comparison.
    add_executable(test_delta_step test/nogpu/test_delta_step.c)
    target_include_directories(test_delta_step PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Header-only: what a Vulkan submit is charged to the SM token bucket.
    add_executable(test_sm_vk_charge test/nogpu/test_sm_vk_charge.c)
    target_include_directories(test_sm_vk_charge PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Header-only: whether a launch captured into a graph is left uncharged.
    add_executable(test_capture_charge test/nogpu/test_capture_charge.c)
    target_include_directories(test_capture_charge PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # The Vulkan layer's two switches: the pure judgement, the environment
    # fallback and a real vgpu.config read back; links the driver-free sources.
    add_executable(test_vk_switch test/nogpu/test_vk_switch.c ${VGPU_NODRIVER_SRCS})
    target_include_directories(test_vk_switch PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Header-only: the dptr -> record hash table that replaced the linked list
    # the virtual-memory records used to live on.
    add_executable(test_vmem_table test/nogpu/test_vmem_table.c)
    target_include_directories(test_vmem_table PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Header-only: the growable table behind the graph cost cache, the capture
    # registry and the pool table.
    add_executable(test_slot_table test/nogpu/test_slot_table.c)
    target_include_directories(test_slot_table PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_slot_table PRIVATE pthread)

    # Header-only: the estimate of what a graph takes from the device's graph pool.
    add_executable(test_graph_pool_sim test/nogpu/test_graph_pool_sim.c)
    target_include_directories(test_graph_pool_sim PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # Header-only: the CUDA array descriptor sizing, against the byte sizes
    # and zero-extent rules quoted from cuda.h in include/array_size.h.
    add_executable(test_array_size test/nogpu/test_array_size.c)
    target_include_directories(test_array_size PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

    # The dominance campaign: 55 GPU models x limits 1-100 x 3 workloads x
    # 2 delays, new step vs frozen old, asserting zero regressed cells.
    # -O2 keeps the 33000-cell grid to ~10 seconds regardless of build type.
    add_executable(test_delta_campaign test/nogpu/test_delta_campaign.c)
    target_include_directories(test_delta_campaign PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_campaign PRIVATE -O2)

    # The generational campaign: the shipped step vs a frozen replica of the
    # generation it replaced, 51 card shapes x R/pool 1e-7..2 x limits 1-99 x
    # 2 delays. ~2 CPU-minutes, spread over all cores (pthreads) to stay well
    # inside make test-nogpu's per-test timeout; libm for pow/llround.
    add_executable(test_delta_gen_campaign test/nogpu/test_delta_gen_campaign.c)
    target_include_directories(test_delta_gen_campaign PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_gen_campaign PRIVATE -O2)
    target_link_libraries(test_delta_gen_campaign PRIVATE m)

    # The same campaign through the hard-limit start path (the watcher's
    # bypass, the default Fixed policy), and the changing-workload scenarios
    # (load drop / rise / on-off bursts). Shared plant: test/nogpu/delta_sim.h.
    add_executable(test_delta_gen_hard test/nogpu/test_delta_gen_hard.c)
    target_include_directories(test_delta_gen_hard PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_gen_hard PRIVATE -O2)
    target_link_libraries(test_delta_gen_hard PRIVATE m)

    add_executable(test_delta_transients test/nogpu/test_delta_transients.c)
    target_include_directories(test_delta_transients PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_transients PRIVATE -O2)
    target_link_libraries(test_delta_transients PRIVATE m)

    # v16 headroom range (R/pool 1..1000), both start paths, and its transients;
    # the real-workload suite maps kmix_model.h workloads through each charge.
    add_executable(test_delta_gen_heavy test/nogpu/test_delta_gen_heavy.c)
    target_include_directories(test_delta_gen_heavy PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_gen_heavy PRIVATE -O2)
    target_link_libraries(test_delta_gen_heavy PRIVATE m)

    add_executable(test_delta_gen_heavy_hard test/nogpu/test_delta_gen_heavy_hard.c)
    target_include_directories(test_delta_gen_heavy_hard PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_gen_heavy_hard PRIVATE -O2)
    target_link_libraries(test_delta_gen_heavy_hard PRIVATE m)

    add_executable(test_delta_transients_heavy test/nogpu/test_delta_transients_heavy.c)
    target_include_directories(test_delta_transients_heavy PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_transients_heavy PRIVATE -O2)
    target_link_libraries(test_delta_transients_heavy PRIVATE m)

    add_executable(test_delta_realload test/nogpu/test_delta_realload.c)
    target_include_directories(test_delta_realload PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(test_delta_realload PRIVATE -O2)
    target_link_libraries(test_delta_realload PRIVATE m)

    # Exercises src/dlsym_entry.S with the real symbol predicates from
    # hook.h. Three pieces, because the bug only appears when the library
    # asking for RTLD_NEXT is loaded after the interceptor:
    #   shim   -- the entry stub plus its two callees, preloaded
    #   caller -- defines a symbol and looks past itself for it
    #   test   -- re-execs itself with LD_PRELOAD, then asserts
    add_library(dlsym_entry_shim SHARED
        src/dlsym_entry.S test/nogpu/dlsym_entry_policy.c)
    target_include_directories(dlsym_entry_shim PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(dlsym_entry_shim PRIVATE ${CMAKE_DL_LIBS})

    add_library(dlsym_caller SHARED test/nogpu/dlsym_caller_lib.c)
    target_link_libraries(dlsym_caller PRIVATE ${CMAKE_DL_LIBS})

    add_executable(test_dlsym_entry test/nogpu/test_dlsym_entry.c)
    target_link_libraries(test_dlsym_entry PRIVATE dlsym_caller ${CMAKE_DL_LIBS})
    target_compile_definitions(test_dlsym_entry PRIVATE
        VGPU_DLSYM_SHIM_PATH="$<TARGET_FILE:dlsym_entry_shim>")
    # The shim is reached through LD_PRELOAD, not the link line, so the
    # dependency has to be spelled out -- otherwise the test builds, finds no
    # shim to preload, and reports failures that say nothing about the code.
    add_dependencies(test_dlsym_entry dlsym_entry_shim)

    if(VGPU_SANITIZE)
        # ASan requires its runtime to be first in the initial library list,
        # and this test exists to put a shim there through LD_PRELOAD -- both
        # cannot hold at once. What it checks is dlsym/RTLD_NEXT symbol
        # resolution, not memory safety, so these three targets opt out and
        # the test keeps running in the sanitizer job instead of being
        # silently dropped from it.
        foreach(tgt dlsym_entry_shim dlsym_caller test_dlsym_entry)
            target_compile_options(${tgt} PRIVATE -fno-sanitize=all)
            target_link_options(${tgt} PRIVATE -fno-sanitize=all)
        endforeach()
    endif()
endif()

if(BUILD_SM_NODE_TESTS AND BUILD_VULKAN_LAYER)
    add_subdirectory(test/vulkan)
endif()

# The GPU-less tests compile library sources that call pthread_once and, in
# loader.c / cuda_hook.c / checkpoint_provider.c, dlopen and dlvsym. glibc only
# folded both sets of symbols into libc in 2.34; before that they live in
# libpthread and libdl. Only the .so (-pthread via STATIC_C_LIBRARIES) and the
# session-config tool linked threads, and nothing here linked dl - so these
# built on CI's Ubuntu 24.04 and failed to link in the Rocky 8 container the
# nightly job uses, which is the container the shipped library is built in.
# Each target is guarded because most sit behind an option().
foreach(vgpu_nogpu_test
        test_sm_node_shared
        test_sm_node_init_lock
        test_vmem_region_concurrency
        test_gpu_device_lock
        test_session_paths
        test_session_pids_concurrency
        test_session_provider
        test_device_config_env
        test_driver_growth_limit
        test_cuda_absent
        test_cgroup_match
        test_container_pid
        test_cgroup_parse
        test_nspid_parse
        test_proc_stat_zombie
        test_shared_file_mode
        test_delta_step
        test_sm_vk_charge
        test_capture_charge
        test_vk_switch
        test_array_size
        test_vmem_table
        test_slot_table
        test_graph_pool_sim
        test_delta_campaign
        test_delta_gen_campaign
        test_delta_gen_hard
        test_delta_transients
        test_delta_gen_heavy
        test_delta_gen_heavy_hard
        test_delta_transients_heavy
        test_delta_realload
        test_dlsym_entry
        test_orphan_codec
        test_orphan_registry
        test_orphan_checker
        test_orphan_checker_lock
        test_orphan_accounting
        test_orphan_release_order
        test_orphan_export_refusal)
    if(TARGET ${vgpu_nogpu_test})
        target_link_libraries(${vgpu_nogpu_test} PRIVATE
                              Threads::Threads ${CMAKE_DL_LIBS})
    endif()
endforeach()

# Writes a session quota region the way the GPU-node agent would, so the
# session paths can be exercised without Kubernetes. Needs no CUDA toolkit,
# hence its placement outside the CUDA tool block below.
add_executable(vgpu-session-config tools/session_config.c ${VGPU_NODRIVER_SRCS})
target_include_directories(vgpu-session-config PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(vgpu-session-config PRIVATE Threads::Threads)

# Replays an array_size_probe CSV through the shipped include/array_size.h and
# reports any descriptor we would charge MORE for than the driver reserves.
# Header-only arithmetic, so it needs neither a GPU nor a CUDA toolkit and is
# built everywhere -- which is the point: it makes "verified against a real
# driver" re-runnable from a recorded CSV instead of a claim in a commit.
add_executable(array_size_verify tools/array_size_verify.c)
target_include_directories(array_size_verify PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/include)

# Measures BC bytes-per-block through OpenGL, which is the only way to get a
# number for BC6H -- cuArray3DCreate refuses that format, so array_size_probe
# cannot. Also outside the CUDA tool block: it opens libEGL/libGL at runtime
# and needs no headers or toolkit to build (it does need a GPU to RUN).
add_executable(bc_block_probe tools/bc_block_probe.c)
target_link_libraries(bc_block_probe PRIVATE ${CMAKE_DL_LIBS})

# find_package(CUDAToolkit REQUIRED)
# The tools below link libcuda / libnvidia-ml and include <cuda.h>, so they
# need a CUDA toolkit on the build host. Turn them off to build and run the
# GPU-less checks anywhere (CI does: the hook checks, the nogpu tests and the
# sanitizer runs need no toolkit, and pulling a CUDA image for them would cost
# several gigabytes per job).
option(VGPU_WITH_CUDA_TOOLS "Build the CUDA-linked helper tools under tools/" ON)
if(VGPU_WITH_CUDA_TOOLS)
    add_executable(mem_occupy_tool tools/mem_occupy_tool.c)
    target_include_directories(mem_occupy_tool PUBLIC ${C_INCLUDE_PATH} ${CUDA_HOME}/include)
    target_link_libraries(mem_occupy_tool PRIVATE cuda ${STATIC_C_LIBRARIES})
    target_compile_options(mem_occupy_tool PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++11>)

    add_executable(mem_managed_tool tools/mem_managed_tool.c)
    target_include_directories(mem_managed_tool PUBLIC ${C_INCLUDE_PATH} ${CUDA_HOME}/include)
    target_link_libraries(mem_managed_tool PRIVATE cuda ${STATIC_C_LIBRARIES})
    target_compile_options(mem_managed_tool PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++11>)

    add_executable(mem_view_tool tools/mem_view_tool.c)
    target_include_directories(mem_view_tool PUBLIC ${C_INCLUDE_PATH} ${CUDA_HOME}/include)
    target_link_libraries(mem_view_tool PRIVATE cuda nvidia-ml ${STATIC_C_LIBRARIES})
    target_compile_options(mem_view_tool PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++11>)

    add_executable(virt_mem_tool tools/virt_mem_tool.c)
    target_include_directories(virt_mem_tool PUBLIC ${C_INCLUDE_PATH} ${CUDA_HOME}/include)
    target_link_libraries(virt_mem_tool PRIVATE cuda ${STATIC_C_LIBRARIES})
    target_compile_options(virt_mem_tool PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++11>)

    add_executable(mem_pool_tool tools/mem_pool_tool.c)
    target_include_directories(mem_pool_tool PUBLIC ${C_INCLUDE_PATH} ${CUDA_HOME}/include)
    target_link_libraries(mem_pool_tool PRIVATE cuda ${STATIC_C_LIBRARIES})
    target_compile_options(mem_pool_tool PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++11>)

    # Asks the driver for the real byte size of each CUarray_format, to replace
    # the conservative fallback in include/array_size.h with measured values.
    # Needs dl for the cuArrayGetMemoryRequirements lookup; see the file comment
    # for why that one symbol is resolved at runtime.
    add_executable(array_size_probe tools/array_size_probe.c)
    target_include_directories(array_size_probe PUBLIC ${C_INCLUDE_PATH} ${CUDA_HOME}/include)
    target_link_libraries(array_size_probe PRIVATE cuda ${CMAKE_DL_LIBS} ${STATIC_C_LIBRARIES})
    target_compile_options(array_size_probe PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-std=c++11>)

endif()
