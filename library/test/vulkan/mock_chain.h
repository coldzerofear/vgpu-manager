/*
 * Copyright 2026 coldzerofear
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* A loader and two next layers, enough to drive the layer without a Vulkan
 * installation. Chain 0 and chain 1 have their own GIPA / GDPA and their own
 * sentinel for every name they do not implement, so a test can tell where a
 * lookup was forwarded to. */
#ifndef VGPU_VK_MOCK_CHAIN_H
#define VGPU_VK_MOCK_CHAIN_H

#include "include/vulkan/layer.h"

#include "vk_test.h"

/* Not every test uses every helper. */
#define MOCK_UNUSED __attribute__((unused))

/* A dispatchable handle: its first word is the dispatch key. */
typedef struct {
  const void *key;
} mock_handle_t;

static const int g_key_one = 1, g_key_two = 2, g_key_none = 3;
static MOCK_UNUSED mock_handle_t g_instance_one = {&g_key_one}, g_instance_two = {&g_key_two};
static MOCK_UNUSED mock_handle_t g_phys_one = {&g_key_one}, g_phys_two = {&g_key_two};
static MOCK_UNUSED mock_handle_t g_phys_unknown = {&g_key_none};
static MOCK_UNUSED mock_handle_t g_device_one = {&g_key_one}, g_device_two = {&g_key_two};
static MOCK_UNUSED mock_handle_t g_unregistered = {&g_key_none};

#define MOCK_INSTANCE(h) ((VkInstance)(h))
#define MOCK_PHYS(h) ((VkPhysicalDevice)(h))
#define MOCK_DEVICE(h) ((VkDevice)(h))

typedef struct mock_chain {
  /* what the next create returns */
  VkInstance instance;
  VkDevice device;
  VkResult create_result;
  /* run from inside the next layer's call */
  void (*during_create_instance)(void);
  void (*during_create_device)(void);
  void (*during_destroy_instance)(void);
  void (*during_destroy_device)(void);
  /* observations */
  const void *expected_next_link;
  int link_advanced;
  int create_instance_calls, create_device_calls;
  int destroy_instance_calls, destroy_device_calls;
  int enum_extension_calls, enum_layer_calls;
  VkInstance create_device_looked_up_with;
} mock_chain_t;

static mock_chain_t g_chain[2];

static VkResult mock_create_instance(int n, const VkInstanceCreateInfo *ci, VkInstance *out) {
  mock_chain_t *c = &g_chain[n];
  c->create_instance_calls++;
  c->link_advanced = 0;
  for (const VkBaseInStructure *p = ci->pNext; p != NULL; p = p->pNext) {
    const VkLayerInstanceCreateInfo *li = (const VkLayerInstanceCreateInfo *)p;
    if (p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO) {
      c->link_advanced = li->u.pLayerInfo == c->expected_next_link;
    }
  }
  if (c->during_create_instance) c->during_create_instance();
  if (c->create_result == VK_SUCCESS) *out = c->instance;
  return c->create_result;
}

static VkResult mock_create_device(int n, const VkDeviceCreateInfo *ci, VkDevice *out) {
  mock_chain_t *c = &g_chain[n];
  c->create_device_calls++;
  c->link_advanced = 0;
  for (const VkBaseInStructure *p = ci->pNext; p != NULL; p = p->pNext) {
    const VkLayerDeviceCreateInfo *li = (const VkLayerDeviceCreateInfo *)p;
    if (p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO) {
      c->link_advanced = li->u.pLayerInfo == c->expected_next_link;
    }
  }
  if (c->during_create_device) c->during_create_device();
  if (c->create_result == VK_SUCCESS) *out = c->device;
  return c->create_result;
}

/* The next layer reports two device extensions and three device layers. */
#define MOCK_DEVICE_EXTENSIONS 2
#define MOCK_DEVICE_LAYERS 3

#define MOCK_CHAIN_FUNCS(N)                                                                      \
  static VKAPI_ATTR void VKAPI_CALL mock_sentinel_##N(void) {}                                   \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_create_instance_##N(                                \
      const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out) {         \
    (void)a;                                                                                     \
    return mock_create_instance(N, ci, out);                                                     \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_destroy_instance_##N(VkInstance i,                      \
                                                             const VkAllocationCallbacks *a) {  \
    (void)i;                                                                                     \
    (void)a;                                                                                     \
    g_chain[N].destroy_instance_calls++;                                                         \
    if (g_chain[N].during_destroy_instance) g_chain[N].during_destroy_instance();                \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_create_device_##N(                                  \
      VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a,          \
      VkDevice *out) {                                                                           \
    (void)p;                                                                                     \
    (void)a;                                                                                     \
    return mock_create_device(N, ci, out);                                                       \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_destroy_device_##N(VkDevice d,                          \
                                                           const VkAllocationCallbacks *a) {    \
    (void)d;                                                                                     \
    (void)a;                                                                                     \
    g_chain[N].destroy_device_calls++;                                                           \
    if (g_chain[N].during_destroy_device) g_chain[N].during_destroy_device();                    \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_extensions_##N(                                \
      VkPhysicalDevice p, const char *layer, uint32_t *count, VkExtensionProperties *props) {    \
    (void)p;                                                                                     \
    (void)layer;                                                                                 \
    (void)props;                                                                                 \
    g_chain[N].enum_extension_calls++;                                                           \
    *count = MOCK_DEVICE_EXTENSIONS;                                                             \
    return VK_SUCCESS;                                                                           \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_layers_##N(VkPhysicalDevice p, uint32_t *count, \
                                                            VkLayerProperties *props) {          \
    (void)p;                                                                                     \
    (void)props;                                                                                 \
    g_chain[N].enum_layer_calls++;                                                               \
    *count = MOCK_DEVICE_LAYERS;                                                                 \
    return VK_SUCCESS;                                                                           \
  }                                                                                              \
  static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa_##N(VkInstance i, const char *name) { \
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)mock_create_instance_##N;  \
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)mock_destroy_instance_##N; \
    if (!strcmp(name, "vkCreateDevice")) {                                                       \
      g_chain[N].create_device_looked_up_with = i;                                               \
      return (PFN_vkVoidFunction)mock_create_device_##N;                                         \
    }                                                                                            \
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties"))                                   \
      return (PFN_vkVoidFunction)mock_enum_extensions_##N;                                       \
    if (!strcmp(name, "vkEnumerateDeviceLayerProperties"))                                       \
      return (PFN_vkVoidFunction)mock_enum_layers_##N;                                           \
    return (PFN_vkVoidFunction)mock_sentinel_##N;                                                \
  }                                                                                              \
  static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa_##N(VkDevice d, const char *name) {  \
    (void)d;                                                                                     \
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)mock_destroy_device_##N;    \
    return (PFN_vkVoidFunction)mock_sentinel_##N;                                                \
  }

MOCK_CHAIN_FUNCS(0)
MOCK_CHAIN_FUNCS(1)

#define SENTINEL(N) ((PFN_vkVoidFunction)mock_sentinel_##N)

static PFN_vkGetInstanceProcAddr mock_gipa(int n) { return n ? mock_gipa_1 : mock_gipa_0; }
static PFN_vkGetDeviceProcAddr mock_gdpa(int n) { return n ? mock_gdpa_1 : mock_gdpa_0; }

/* The layer, reached the way the loader reaches it. */
static PFN_vkGetInstanceProcAddr g_gipa;
static PFN_vkGetDeviceProcAddr g_gdpa;

static void layer_open(void) {
  VkNegotiateLayerInterface n = {.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT,
                                 .loaderLayerInterfaceVersion = 2};
  VkResult r = vkNegotiateLoaderLayerInterfaceVersion(&n);
  REQUIRE(r == VK_SUCCESS, "negotiate = %d", r);
  REQUIRE(n.pfnGetInstanceProcAddr && n.pfnGetDeviceProcAddr, "no GIPA / GDPA");
  g_gipa = n.pfnGetInstanceProcAddr;
  g_gdpa = n.pfnGetDeviceProcAddr;
}

#define LAYER_FN(instance, name) ((PFN_##name)g_gipa(instance, #name))

/* vkCreateInstance through the layer, with chain n below it. The pNext chain
 * starts with another loader structure of the same sType, so the layer has to
 * select by `function`. */
static MOCK_UNUSED VkResult layer_create_instance(int n, mock_handle_t *handle, VkResult result, VkInstance *out) {
  static VkLayerInstanceLink links[2];
  links[1] = (VkLayerInstanceLink){0};
  links[0] = (VkLayerInstanceLink){.pNext = &links[1], .pfnNextGetInstanceProcAddr = mock_gipa(n)};
  VkLayerInstanceCreateInfo link = {.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO,
                                    .function = VK_LAYER_LINK_INFO,
                                    .u.pLayerInfo = &links[0]};
  VkLayerInstanceCreateInfo other = {.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO,
                                     .pNext = &link,
                                     .function = VK_LOADER_DATA_CALLBACK};
  VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pNext = &other};
  g_chain[n].instance = MOCK_INSTANCE(handle);
  g_chain[n].create_result = result;
  g_chain[n].expected_next_link = &links[1];
  PFN_vkCreateInstance create = LAYER_FN(VK_NULL_HANDLE, vkCreateInstance);
  REQUIRE(create != NULL, "GIPA(NULL, vkCreateInstance) = NULL");
  VkInstance got = VK_NULL_HANDLE;
  VkResult r = create(&ci, NULL, &got);
  if (out) *out = got;
  return r;
}

static MOCK_UNUSED VkResult layer_create_device(int n, mock_handle_t *phys, mock_handle_t *handle, VkResult result,
                                    VkDevice *out) {
  static VkLayerDeviceLink links[2];
  links[1] = (VkLayerDeviceLink){0};
  links[0] = (VkLayerDeviceLink){.pNext = &links[1],
                                 .pfnNextGetInstanceProcAddr = mock_gipa(n),
                                 .pfnNextGetDeviceProcAddr = mock_gdpa(n)};
  VkLayerDeviceCreateInfo link = {.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO,
                                  .function = VK_LAYER_LINK_INFO,
                                  .u.pLayerInfo = &links[0]};
  VkDeviceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &link};
  g_chain[n].device = MOCK_DEVICE(handle);
  g_chain[n].create_result = result;
  g_chain[n].expected_next_link = &links[1];
  PFN_vkCreateDevice create = LAYER_FN(VK_NULL_HANDLE, vkCreateDevice);
  REQUIRE(create != NULL, "GIPA(NULL, vkCreateDevice) = NULL");
  VkDevice got = VK_NULL_HANDLE;
  VkResult r = create(MOCK_PHYS(phys), &ci, NULL, &got);
  if (out) *out = got;
  return r;
}

static MOCK_UNUSED void layer_destroy_instance(mock_handle_t *handle) {
  PFN_vkDestroyInstance destroy = LAYER_FN(MOCK_INSTANCE(handle), vkDestroyInstance);
  REQUIRE(destroy != NULL, "GIPA(instance, vkDestroyInstance) = NULL");
  destroy(MOCK_INSTANCE(handle), NULL);
}

static MOCK_UNUSED void layer_destroy_device(mock_handle_t *handle) {
  PFN_vkDestroyDevice destroy = (PFN_vkDestroyDevice)g_gdpa(MOCK_DEVICE(handle), "vkDestroyDevice");
  REQUIRE(destroy != NULL, "GDPA(device, vkDestroyDevice) = NULL");
  destroy(MOCK_DEVICE(handle), NULL);
}

/* Where a lookup the layer does not hook ends up. */
static MOCK_UNUSED PFN_vkVoidFunction via_gipa(mock_handle_t *h) { return g_gipa(MOCK_INSTANCE(h), "vkSomething"); }
static MOCK_UNUSED PFN_vkVoidFunction via_gdpa(mock_handle_t *h) { return g_gdpa(MOCK_DEVICE(h), "vkSomething"); }

#endif /* VGPU_VK_MOCK_CHAIN_H */
