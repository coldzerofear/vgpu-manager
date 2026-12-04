# Vendored Vulkan-Headers subset

- Upstream: https://github.com/KhronosGroup/Vulkan-Headers
- Version: tag `v1.4.370` (commit `ca4ece43971296ea761ab4d80425b2bdc142db71`)
- Licence: `Apache-2.0 OR MIT`, see `LICENSE.md` and `LICENSES/`

Files are copied unmodified from the upstream `include/` directory:

- `vulkan/vulkan.h`, `vulkan/vulkan_core.h`, `vulkan/vk_platform.h`,
  `vulkan/vk_layer.h`
- `vk_video/*.h`, which `vulkan_core.h` includes unconditionally

The platform headers `vulkan.h` pulls in behind `VK_USE_PLATFORM_*` are not
vendored; the layer defines none of those macros.

To update: copy the same files from a newer release tag and change the version
and commit above. The layer is built with `VK_NO_PROTOTYPES` and links no
Vulkan library.
