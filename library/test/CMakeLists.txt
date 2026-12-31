# library/test/CMakeLists.txt
#
# Builds smoke-test executables that link against the real CUDA toolkit.
# The library/ CMakeLists.txt invokes this only when BUILD_TESTS=ON
# AND a CUDA toolkit is located.
#
# Tests are intended to be run with
#   LD_PRELOAD=<build>/libvgpu-control.so ./<test>
# via the sibling run_all_tests.sh script.

set(TEST_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(TEST_BIN_DIR ${CMAKE_CURRENT_BINARY_DIR})
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIR})

# ---- locate CUDA ----------------------------------------------------------
# Prefer the modern CUDAToolkit package; fall back to the legacy FindCUDA
# module (for .cu files). CUDA 12 / 13 both ship both modules.
find_package(CUDAToolkit QUIET)
find_package(CUDA QUIET)

if(NOT CUDAToolkit_FOUND AND NOT CUDA_FOUND)
    message(WARNING "[vgpu] CUDA toolkit not found - skipping test/ subdir")
    return()
endif()

if(CUDAToolkit_FOUND)
    set(_CUDA_INCLUDE ${CUDAToolkit_INCLUDE_DIRS})
    # CUDAToolkit_LIBRARY_DIR may not exist in CUDA 13; derive from known libs
    if(CUDAToolkit_LIBRARY_DIR)
        set(_CUDA_LIBDIR ${CUDAToolkit_LIBRARY_DIR})
    elseif(CUDAToolkit_rt_LIBRARY)
        get_filename_component(_CUDA_LIBDIR ${CUDAToolkit_rt_LIBRARY} DIRECTORY)
    elseif(CUDAToolkit_CUDART_LIBRARY)
        get_filename_component(_CUDA_LIBDIR ${CUDAToolkit_CUDART_LIBRARY} DIRECTORY)
    else()
        # Fallback: try common CUDA 12/13 paths
        if(EXISTS "/usr/local/cuda/targets/x86_64-linux/lib")
            set(_CUDA_LIBDIR "/usr/local/cuda/targets/x86_64-linux/lib")
        elseif(EXISTS "/usr/local/cuda/lib64")
            set(_CUDA_LIBDIR "/usr/local/cuda/lib64")
        endif()
    endif()
    # CUDA 12/13: cudart is found via CUDAToolkit_CUDART_LIBRARY
    if(CUDAToolkit_CUDART_LIBRARY)
        set(_CUDART_LIBRARY ${CUDAToolkit_CUDART_LIBRARY})
    endif()
else()
    set(_CUDA_INCLUDE ${CUDA_INCLUDE_DIRS})
    set(_CUDA_LIBDIR  ${CUDA_TOOLKIT_ROOT_DIR}/lib64)
endif()

message(STATUS "[vgpu] test/ using CUDA include=${_CUDA_INCLUDE} libdir=${_CUDA_LIBDIR}")

# ---- TEST_DEVICE_ID passthrough -------------------------------------------
if(DEFINED TEST_DEVICE_ID)
    add_definitions(-DTEST_DEVICE_ID=${TEST_DEVICE_ID})
endif()

# ---- C tests --------------------------------------------------------------
function(vgpu_configure_c_test name)
    target_include_directories(${name} PRIVATE ${_CUDA_INCLUDE} ${TEST_SRC_DIR})
    target_link_directories(${name} PRIVATE ${_CUDA_LIBDIR})
    # Link cuda (driver) and cudart (runtime) explicitly since CUDA 12/13
    # cmake packages may not correctly resolve cudart from 'cuda' target
    # ${CMAKE_DL_LIBS} because several of these call dlsym directly and glibc
    # only folded the dl* symbols into libc in 2.34 - on the Rocky 8 image the
    # library actually ships from, they are still in libdl and the link fails.
    if(_CUDART_LIBRARY)
        target_link_libraries(${name} PRIVATE cuda "${_CUDART_LIBRARY}" nvidia-ml
                              pthread rt ${CMAKE_DL_LIBS})
    else()
        target_link_libraries(${name} PRIVATE cuda cudart nvidia-ml
                              pthread rt ${CMAKE_DL_LIBS})
    endif()
endfunction()

# NOTE: this glob compiles every test_*.c in THIS directory against the CUDA
# includes and nothing else -- in particular not library/include. A test that
# includes hook.h therefore cannot live here; it will fail to compile as soon
# as anyone configures with -DBUILD_TESTS=ON, and only then, which is an easy
# trap to fall into. GPU-less tests belong in test/nogpu/ and are built by the
# parent CMakeLists (-DBUILD_SM_NODE_TESTS=ON). The glob is not recursive, so
# that subdirectory is invisible here by construction.
file(GLOB C_TESTS "${TEST_SRC_DIR}/test_*.c")
foreach(src ${C_TESTS})
    get_filename_component(name ${src} NAME_WE)
    add_executable(${name} ${src})
    vgpu_configure_c_test(${name})
endforeach()

# ---- per-thread-default-stream variant ------------------------------------
# cuda_hook.c implements cuMemAllocFromPoolAsync/cuMemAllocAsync/cuMemFreeAsync
# and their _ptsz twins as separate copies, so the default build never reaches
# the _ptsz half. Defining CUDA_API_PER_THREAD_DEFAULT_STREAM makes cuda.h
# redirect the unversioned names to the _ptsz entry points, giving that copy the
# same coverage from one source file.
foreach(name test_alloc_pool_async test_host_pool_limit)
    if(TARGET ${name})
        add_executable(${name}_ptsz ${TEST_SRC_DIR}/${name}.c)
        target_compile_definitions(${name}_ptsz PRIVATE CUDA_API_PER_THREAD_DEFAULT_STREAM)
        vgpu_configure_c_test(${name}_ptsz)
    endif()
endforeach()

# Same reason: without this variant the _ptsz copies of the async allocation
# hooks are never executed, so a defect introduced in one of them passes every
# test. (Verified the hard way -- commenting the accounting out of
# cuMemAllocAsync_ptsz left the suite green.)
set(_ASYNC_ACCT_SRC ${TEST_SRC_DIR}/test_alloc_async_accounting.c)
if(EXISTS ${_ASYNC_ACCT_SRC})
    add_executable(test_alloc_async_accounting_ptsz ${_ASYNC_ACCT_SRC})
    target_compile_definitions(test_alloc_async_accounting_ptsz
                               PRIVATE CUDA_API_PER_THREAD_DEFAULT_STREAM)
    vgpu_configure_c_test(test_alloc_async_accounting_ptsz)
endif()

# Same again for the graph upload / launch / instantiate-with-params hooks,
# which have _ptsz twins of their own.
set(_GRAPH_ADMIT_SRC ${TEST_SRC_DIR}/test_graph_mem_admission.c)
if(EXISTS ${_GRAPH_ADMIT_SRC})
    add_executable(test_graph_mem_admission_ptsz ${_GRAPH_ADMIT_SRC})
    target_compile_definitions(test_graph_mem_admission_ptsz
                               PRIVATE CUDA_API_PER_THREAD_DEFAULT_STREAM)
    vgpu_configure_c_test(test_graph_mem_admission_ptsz)
endif()

# ---- CUDA tests (kernel launches) -----------------------------------------
file(GLOB CU_TESTS "${TEST_SRC_DIR}/test_*.cu")
if(CU_TESTS)
    if(CUDA_FOUND)
        foreach(src ${CU_TESTS})
            get_filename_component(name ${src} NAME_WE)
            cuda_add_executable(${name} ${src})
            target_include_directories(${name} PRIVATE ${TEST_SRC_DIR})
            target_link_libraries(${name} cuda nvidia-ml pthread rt ${CMAKE_DL_LIBS})
        endforeach()
    else()
        message(WARNING "[vgpu] legacy FindCUDA not available - skipping .cu tests")
    endif()
endif()

# ---- probes: run by hand or by `make test-probes`, never by run_all_tests.sh --
# Their own directory, so the runner's test_* glob does not pick them up.
set(_PROBE_BIN_DIR ${TEST_BIN_DIR}/probes)
file(GLOB C_PROBES "${TEST_SRC_DIR}/probes/probe_*.c")
foreach(src ${C_PROBES})
    get_filename_component(name ${src} NAME_WE)
    add_executable(${name} ${src})
    vgpu_configure_c_test(${name})
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${_PROBE_BIN_DIR})
    if(name STREQUAL "probe_launch_stack_quota" OR name STREQUAL "probe_async_pool_quota"
       OR name STREQUAL "probe_locality_domain" OR name STREQUAL "probe_ptds_exit")
        add_executable(${name}_ptsz ${src})
        target_compile_definitions(${name}_ptsz PRIVATE CUDA_API_PER_THREAD_DEFAULT_STREAM)
        vgpu_configure_c_test(${name}_ptsz)
        set_target_properties(${name}_ptsz PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${_PROBE_BIN_DIR})
    endif()
endforeach()
file(GLOB CU_PROBES "${TEST_SRC_DIR}/probes/probe_*.cu")
if(CU_PROBES AND CUDA_FOUND)
    foreach(src ${CU_PROBES})
        get_filename_component(name ${src} NAME_WE)
        cuda_add_executable(${name} ${src})
        target_link_libraries(${name} pthread)
        set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${_PROBE_BIN_DIR})
    endforeach()
    if(BUILD_VULKAN_LAYER)
        set(vulkan_probes ${TEST_SRC_DIR}/vulkan/probes)
        cuda_add_executable(vk_mixed_probe ${vulkan_probes}/vk_mixed_probe.c ${vulkan_probes}/mixed_cuda.cu)
        target_include_directories(vk_mixed_probe PRIVATE
            ${TEST_SRC_DIR}/../include ${TEST_SRC_DIR}/../third_party/vulkan-headers)
        target_link_libraries(vk_mixed_probe dl pthread)
        set_target_properties(vk_mixed_probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${_PROBE_BIN_DIR})
    endif()
endif()

# ---- copy python smoke tests + runner into build dir ----------------------
add_custom_target(vgpu_copy_test_scripts ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${TEST_SRC_DIR}/python ${TEST_BIN_DIR}/python
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/run_all_tests.sh ${TEST_BIN_DIR}/run_all_tests.sh
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/run_tests_with_env.sh ${TEST_BIN_DIR}/run_tests_with_env.sh
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/run_gpu_sanitize.sh ${TEST_BIN_DIR}/run_gpu_sanitize.sh
    COMMAND ${CMAKE_COMMAND} -E make_directory ${TEST_BIN_DIR}/probes
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/probes/run_probes.sh ${TEST_BIN_DIR}/probes/run_probes.sh
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/probes/run_session_probes.sh ${TEST_BIN_DIR}/probes/run_session_probes.sh
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/probes/run_dual_gpu_matrix.sh ${TEST_BIN_DIR}/probes/run_dual_gpu_matrix.sh
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/probes/run_dual_gpu_acceptance.sh ${TEST_BIN_DIR}/probes/run_dual_gpu_acceptance.sh
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/probes/probe_python_gpu.py ${TEST_BIN_DIR}/probes/probe_python_gpu.py
    COMMAND ${CMAKE_COMMAND} -E copy
            ${TEST_SRC_DIR}/probes/torch_many_graphs.py ${TEST_BIN_DIR}/probes/torch_many_graphs.py
    COMMENT "[vgpu] stage python/ + run_all_tests.sh into test build dir"
    VERBATIM)
