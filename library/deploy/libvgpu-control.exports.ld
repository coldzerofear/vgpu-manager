/*
 * Linker version script for libvgpu-control.so.
 *
 * Pinpoints the public ABI surface so that -fvisibility=hidden combined
 * with `local: *;` below shrinks the .dynsym to exactly what production
 * consumers need:
 *
 *   - LD_PRELOAD'd CUDA applications resolve cu* / nvml* hooks.
 *   - LD_PRELOAD's libdl.so dlsym walk resolves our `dlsym` interceptor.
 *   - The Vulkan loader's dlsym for vkNegotiateLoaderLayerInterfaceVersion
 *     finds the layer entry point.
 *
 * Anything not listed in `global:` ends up matched by `local: *;` and
 * stays out of .dynsym entirely. Hides ~80 internal helpers (formatUuid,
 * accumulate_used_memory, cleanup_vmem_nodes, etc.) that prior to this
 * script leaked into the dynamic symbol table and were available for
 * NVIDIA-ICD / loader-side global-symbol resolution to collide with.
 * This tighter visibility discipline avoids that risk without needing
 * a heavier remediation like splitting the .so.
 *
 * Conventions:
 *   - cu[A-Z]*   matches every CUDA driver entry point we hook. The
 *                explicit [A-Z] enforces CUDA's PascalCase function naming
 *                (cuInit, cuMemAlloc, cuGetProcAddress, ...). NOT prefixed
 *                with underscore: _cu* helpers in cuda_originals.c (e.g.
 *                _cuCtxCreate, _cuMemAlloc) are intentional INTERNAL
 *                multi-ABI fallback trampolines and MUST stay hidden.
 *                The [A-Z] discriminator is what keeps internal globals
 *                whose names share the "cu" prefix but use snake_case —
 *                cuda_hooks_entry, cuda_library_entry, cuda_hook_nums —
 *                from being accidentally promoted to .dynsym by the
 *                broader "cu*" glob (regression caught via nm -D).
 *   - cudbg*     the CUDA debugger API family (cudbgApiInit, cudbgGetAPI,
 *                ...). NVIDIA names these with a lowercase "dbg" rather
 *                than PascalCase, so cu[A-Z]* would miss them. Listed
 *                explicitly because they ARE legitimate hooks our loader
 *                registers in cuda_library_entry[]; verified that no
 *                internal symbol uses a cudbg_ snake_case prefix.
 *   - nvml[A-Z]* mirror of cu[A-Z]*, for NVML PascalCase entry points
 *                (nvmlInit, nvmlDeviceGetMemoryInfo, ...). Same
 *                discriminator excludes nvml_hooks_entry /
 *                nvml_library_entry / nvml_hook_nums.
 *   - dlsym      the LD_PRELOAD dlsym(3) interceptor in loader.c. Required
 *                for the LD_PRELOAD CUDA-hook mechanism to work at all.
 *   - lupinecr_get_lupine_provider_v1
 *                the LUPINE checkpoint provider entry point (checkpoint_provider.c).
 *                lupine-server dlopens this same .so (via LUPINE_CHECKPOINT_LIBRARY)
 *                and dlsym()s this symbol to obtain the provider ABI; its restore()
 *                injects VGPU_CONFIG_SESSION_PATH before the first CUDA RPC (design §4.3.3.1).
 *                Inert unless lupine loads it; a local deployment never calls it.
 *   - lupinecr_cuda_symbol_v1
 *                lupine's separate, optional cuMemFree_v2-override lookup (not part of
 *                the provider struct above; lupine dlsym()s this name directly off this
 *                .so). We only forward it to an optional downstream provider chained via
 *                VGPU_CHECKPOINT_LIBRARY (checkpoint_provider.c); same inertness as above.
 *   - vkNegotiateLoaderLayerInterfaceVersion is the only Vulkan symbol
 *                that ever appears in our .dynsym, and only when the library
 *                is built with BUILD_VULKAN_LAYER. We deliberately do NOT
 *                expose v1-fallback names (vkGetInstanceProcAddr,
 *                vkGetDeviceProcAddr) — see commentary in src/vulkan/layer.c.
 *
 * Adding a new public symbol means adding it here AND ideally extending
 * hack/check_exported_symbols.sh's positive/negative assertions.
 *
 * Removing a name from this list will silently break LD_PRELOAD or
 * Vulkan-loader integration with no test failure unless the negative
 * assertions in hack/check_exported_symbols.sh are kept comprehensive.
 */
{
  global:
    cu[A-Z]*;
    cudbg*;
    nvml[A-Z]*;
    dlsym;
    lupinecr_get_lupine_provider_v1;
    lupinecr_cuda_symbol_v1;
    vkNegotiateLoaderLayerInterfaceVersion;

  local:
    *;
};
