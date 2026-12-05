# Vulkan layer checks. No GPU and no Vulkan installation: the headers are the
# vendored subset and the loader chain is mocked. Built with the other GPU-less
# checks when BUILD_VULKAN_LAYER is ON; `make test-vulkan` runs them.
set(_vk_includes ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/third_party/vulkan-headers)

# The layer sources linked into the test, so it can drive them through a mock
# chain and reach the registry.
foreach(name test_vk_enumerate test_vk_fallback test_vk_dispatch test_vk_fork test_vk_physdev
        test_vk_memprops test_vk_alloc)
    add_executable(${name} ${name}.c stubs.c
        ${CMAKE_SOURCE_DIR}/src/vulkan/layer.c
        ${CMAKE_SOURCE_DIR}/src/vulkan/dispatch.c
        ${CMAKE_SOURCE_DIR}/src/vulkan/physdev.c
        ${CMAKE_SOURCE_DIR}/src/vulkan/hooks_memory.c
        ${CMAKE_SOURCE_DIR}/src/vulkan/hooks_alloc.c)
    target_include_directories(${name} PRIVATE ${_vk_includes})
    target_compile_definitions(${name} PRIVATE VK_NO_PROTOTYPES)
    target_link_libraries(${name} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
endforeach()

# The layer over a driver opened without the loader, the mock chain as the driver.
add_executable(test_vk_icd_wrap test_vk_icd_wrap.c stubs.c
    ${CMAKE_SOURCE_DIR}/src/vulkan/layer.c
    ${CMAKE_SOURCE_DIR}/src/vulkan/dispatch.c
    ${CMAKE_SOURCE_DIR}/src/vulkan/physdev.c
    ${CMAKE_SOURCE_DIR}/src/vulkan/hooks_memory.c
    ${CMAKE_SOURCE_DIR}/src/vulkan/hooks_alloc.c
    ${CMAKE_SOURCE_DIR}/src/vulkan/icd_wrap.c)
target_include_directories(test_vk_icd_wrap PRIVATE ${_vk_includes})
target_compile_definitions(test_vk_icd_wrap PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(test_vk_icd_wrap PRIVATE Threads::Threads ${CMAKE_DL_LIBS})

# These run against the built library, the way the loader and a preloaded
# application see it.
foreach(name test_vk_negotiate test_vk_dlsym test_vk_icd_dlsym)
    add_executable(${name} ${name}.c)
    target_include_directories(${name} PRIVATE ${_vk_includes})
    target_compile_definitions(${name} PRIVATE VK_NO_PROTOTYPES
        VGPU_SO_PATH="$<TARGET_FILE:vgpu-control>")
    target_link_libraries(${name} PRIVATE ${CMAKE_DL_LIBS})
    add_dependencies(${name} vgpu-control)
endforeach()

# libvulkan.so.1 by soname, so the layer can find it with RTLD_NOLOAD.
add_library(fake_vulkan SHARED fake_vulkan.c)
target_include_directories(fake_vulkan PRIVATE ${_vk_includes})
set_target_properties(fake_vulkan PROPERTIES NO_SONAME ON
    LINK_FLAGS "-Wl,-soname,libvulkan.so.1")
target_compile_definitions(test_vk_physdev PRIVATE
    VGPU_FAKE_VULKAN_PATH="$<TARGET_FILE:fake_vulkan>")
add_dependencies(test_vk_physdev fake_vulkan)
target_compile_definitions(test_vk_dlsym PRIVATE
    VGPU_FAKE_VULKAN_PATH="$<TARGET_FILE:fake_vulkan>")
if(VGPU_SANITIZE)
    target_compile_definitions(test_vk_dlsym PRIVATE VGPU_SANITIZED)
endif()
add_dependencies(test_vk_dlsym fake_vulkan)

# A driver to open directly, and a file named libvulkan.so to ask from: the
# library tells the loader by the name of the code that asks.
add_library(fake_icd SHARED fake_icd.c)
add_library(vk_loader_caller SHARED vk_loader_caller.c)
target_link_libraries(vk_loader_caller PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(vk_loader_caller PROPERTIES OUTPUT_NAME vulkan NO_SONAME ON
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/as_loader)
target_compile_definitions(test_vk_icd_dlsym PRIVATE
    VGPU_FAKE_ICD_PATH="$<TARGET_FILE:fake_icd>"
    VGPU_LOADER_CALLER_PATH="$<TARGET_FILE:vk_loader_caller>"
    VGPU_FAKE_VULKAN_PATH="$<TARGET_FILE:fake_vulkan>")
if(VGPU_SANITIZE)
    target_compile_definitions(test_vk_icd_dlsym PRIVATE VGPU_SANITIZED)
endif()
add_dependencies(test_vk_icd_dlsym fake_icd vk_loader_caller fake_vulkan)
