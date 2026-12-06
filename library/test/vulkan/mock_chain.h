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

#include "stubs.h"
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
  /* the extensions the next layer's vkCreateInstance received */
  uint32_t seen_extension_count;
  char seen_extensions[16][VK_MAX_EXTENSION_NAME_SIZE];
  int load_calls_at_create, mapping_calls_at_create;
  /* physical devices */
  uint32_t physical_count;
  VkPhysicalDevice physicals[4];
  uint32_t vendor[4];
  uint8_t uuid[4][VK_UUID_SIZE];
  int driver_writes_uuid[4];
  int properties_calls, properties2_calls, properties2_khr_calls;
  int uuid_was_zeroed; /* the ID struct arrived cleared */
  /* memory properties, the same for every device, and the budget the driver reports */
  VkPhysicalDeviceMemoryProperties memory;
  VkDeviceSize heap_budget[VK_MAX_MEMORY_HEAPS], heap_usage[VK_MAX_MEMORY_HEAPS];
  int memory_calls, memory2_calls, memory2_khr_calls;
  /* vkAllocateMemory */
  VkResult allocate_result;
  int allocate_calls;
  int locks_held_at_allocate; /* device locks held while the driver allocated */
  /* vkGetMemoryFdKHR, vkFreeMemory */
  VkResult get_fd_result;
  int get_fd_calls, free_calls;
  int no_get_fd; /* the device has no VK_KHR_external_memory_fd */
  /* VK_NV_shader_sm_builtins: listed as a device extension, and its
   * properties filled, only when sm_builtins is set */
  int sm_builtins;
  uint32_t sm_count, warps_per_sm;
  /* vkQueueSubmit, vkQueueSubmit2 (and its KHR alias): what they return, how
   * often they ran, and how many SM charges had been made when they did */
  VkResult submit_result;
  int submit_calls, submit2_calls, charges_at_submit;
  int no_submit2_khr; /* the device has vkQueueSubmit2 but not the KHR name */
} mock_chain_t;

/* The next layer reports two device extensions (three with the SM builtins)
 * and three device layers. */
#define MOCK_DEVICE_EXTENSIONS 2
#define MOCK_DEVICE_LAYERS 3

static mock_chain_t g_chain[2];

static VkResult mock_create_instance(int n, const VkInstanceCreateInfo *ci, VkInstance *out) {
  mock_chain_t *c = &g_chain[n];
  c->create_instance_calls++;
  c->link_advanced = 0;
  c->load_calls_at_create = g_stub.load_calls;
  c->mapping_calls_at_create = g_stub.mapping_calls;
  c->seen_extension_count = ci->enabledExtensionCount;
  for (uint32_t i = 0; i < ci->enabledExtensionCount && i < 16; i++) {
    snprintf(c->seen_extensions[i], VK_MAX_EXTENSION_NAME_SIZE, "%s", ci->ppEnabledExtensionNames[i]);
  }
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

static int mock_physical(const mock_chain_t *c, VkPhysicalDevice p) {
  for (uint32_t i = 0; i < c->physical_count; i++) {
    if (c->physicals[i] == p) return (int)i;
  }
  return -1;
}

static void mock_fill_properties2(mock_chain_t *c, VkPhysicalDevice p, VkPhysicalDeviceProperties2 *out) {
  int i = mock_physical(c, p);
  for (VkBaseOutStructure *s = (VkBaseOutStructure *)out->pNext; s != NULL; s = s->pNext) {
    if (s->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES) continue;
    VkPhysicalDeviceIDProperties *id = (VkPhysicalDeviceIDProperties *)s;
    static const uint8_t zero[VK_UUID_SIZE];
    c->uuid_was_zeroed = memcmp(id->deviceUUID, zero, VK_UUID_SIZE) == 0;
    if (i >= 0 && c->driver_writes_uuid[i]) memcpy(id->deviceUUID, c->uuid[i], VK_UUID_SIZE);
  }
  for (VkBaseOutStructure *s = (VkBaseOutStructure *)out->pNext; s != NULL; s = s->pNext) {
    if (s->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV || !c->sm_builtins) continue;
    VkPhysicalDeviceShaderSMBuiltinsPropertiesNV *sm = (VkPhysicalDeviceShaderSMBuiltinsPropertiesNV *)s;
    sm->shaderSMCount = c->sm_count;
    sm->shaderWarpsPerSM = c->warps_per_sm;
  }
}

/* The names behind mock_enum_extensions: two placeholders, then the SM
 * builtins extension when the chain has it. */
static VkResult mock_fill_extensions(const mock_chain_t *c, uint32_t *count, VkExtensionProperties *props) {
  static const char *const names[] = {"VK_KHR_mock_a", "VK_KHR_mock_b", "VK_NV_shader_sm_builtins"};
  uint32_t n = MOCK_DEVICE_EXTENSIONS + (c->sm_builtins ? 1 : 0);
  if (props == NULL) {
    *count = n;
    return VK_SUCCESS;
  }
  uint32_t k = *count < n ? *count : n;
  for (uint32_t i = 0; i < k; i++) {
    memset(&props[i], 0, sizeof(props[i]));
    snprintf(props[i].extensionName, sizeof(props[i].extensionName), "%s", names[i]);
  }
  *count = k;
  return k < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static void mock_fill_memory2(mock_chain_t *c, VkPhysicalDeviceMemoryProperties2 *out) {
  out->memoryProperties = c->memory;
  for (VkBaseOutStructure *s = (VkBaseOutStructure *)out->pNext; s != NULL; s = s->pNext) {
    if (s->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) continue;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT *b = (VkPhysicalDeviceMemoryBudgetPropertiesEXT *)s;
    memcpy(b->heapBudget, c->heap_budget, sizeof(b->heapBudget));
    memcpy(b->heapUsage, c->heap_usage, sizeof(b->heapUsage));
  }
}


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
    g_chain[N].enum_extension_calls++;                                                           \
    return mock_fill_extensions(&g_chain[N], count, props);                                      \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_layers_##N(VkPhysicalDevice p, uint32_t *count, \
                                                            VkLayerProperties *props) {          \
    (void)p;                                                                                     \
    (void)props;                                                                                 \
    g_chain[N].enum_layer_calls++;                                                               \
    *count = MOCK_DEVICE_LAYERS;                                                                 \
    return VK_SUCCESS;                                                                           \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_enum_physicals_##N(VkInstance i, uint32_t *count,   \
                                                               VkPhysicalDevice *out) {           \
    (void)i;                                                                                     \
    if (out == NULL) {                                                                           \
      *count = g_chain[N].physical_count;                                                        \
      return VK_SUCCESS;                                                                         \
    }                                                                                            \
    uint32_t n = *count < g_chain[N].physical_count ? *count : g_chain[N].physical_count;         \
    memcpy(out, g_chain[N].physicals, n * sizeof(*out));                                         \
    *count = n;                                                                                  \
    return n < g_chain[N].physical_count ? VK_INCOMPLETE : VK_SUCCESS;                           \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_properties_##N(VkPhysicalDevice p,                      \
                                                        VkPhysicalDeviceProperties *out) {       \
    g_chain[N].properties_calls++;                                                               \
    int i = mock_physical(&g_chain[N], p);                                                       \
    memset(out, 0, sizeof(*out));                                                                \
    out->vendorID = i >= 0 ? g_chain[N].vendor[i] : 0;                                           \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_properties2_##N(VkPhysicalDevice p,                     \
                                                         VkPhysicalDeviceProperties2 *out) {     \
    g_chain[N].properties2_calls++;                                                              \
    mock_fill_properties2(&g_chain[N], p, out);                                                  \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_properties2_khr_##N(VkPhysicalDevice p,                 \
                                                             VkPhysicalDeviceProperties2 *out) { \
    g_chain[N].properties2_khr_calls++;                                                          \
    mock_fill_properties2(&g_chain[N], p, out);                                                  \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_memory_##N(VkPhysicalDevice p,                         \
                                                    VkPhysicalDeviceMemoryProperties *out) {     \
    (void)p;                                                                                     \
    g_chain[N].memory_calls++;                                                                   \
    *out = g_chain[N].memory;                                                                    \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_memory2_##N(VkPhysicalDevice p,                        \
                                                     VkPhysicalDeviceMemoryProperties2 *out) {   \
    (void)p;                                                                                     \
    g_chain[N].memory2_calls++;                                                                  \
    mock_fill_memory2(&g_chain[N], out);                                                         \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_memory2_khr_##N(VkPhysicalDevice p,                    \
                                                         VkPhysicalDeviceMemoryProperties2 *out) { \
    (void)p;                                                                                     \
    g_chain[N].memory2_khr_calls++;                                                              \
    mock_fill_memory2(&g_chain[N], out);                                                         \
  }                                                                                              \
  static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa_##N(VkInstance i, const char *name) { \
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties"))                                    \
      return (PFN_vkVoidFunction)mock_memory_##N;                                                \
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties2"))                                   \
      return (PFN_vkVoidFunction)mock_memory2_##N;                                               \
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR"))                                \
      return (PFN_vkVoidFunction)mock_memory2_khr_##N;                                           \
    if (!strcmp(name, "vkEnumeratePhysicalDevices"))                                             \
      return (PFN_vkVoidFunction)mock_enum_physicals_##N;                                        \
    if (!strcmp(name, "vkGetPhysicalDeviceProperties"))                                          \
      return (PFN_vkVoidFunction)mock_properties_##N;                                            \
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2"))                                         \
      return (PFN_vkVoidFunction)mock_properties2_##N;                                           \
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2KHR"))                                      \
      return (PFN_vkVoidFunction)mock_properties2_khr_##N;                                       \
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
  static VKAPI_ATTR VkResult VKAPI_CALL mock_allocate_##N(VkDevice d, const VkMemoryAllocateInfo *i, \
                                                         const VkAllocationCallbacks *a,         \
                                                         VkDeviceMemory *m) {                    \
    (void)d;                                                                                     \
    (void)i;                                                                                     \
    (void)a;                                                                                     \
    g_chain[N].allocate_calls++;                                                                 \
    g_chain[N].locks_held_at_allocate = g_stub.lock_calls - g_stub.unlock_calls;                 \
    if (g_chain[N].allocate_result == VK_SUCCESS && m) *m = (VkDeviceMemory)(uintptr_t)0x1000;   \
    return g_chain[N].allocate_result;                                                           \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_get_fd_##N(VkDevice d, const VkMemoryGetFdInfoKHR *i, \
                                                       int *fd) {                                \
    (void)d;                                                                                     \
    (void)i;                                                                                     \
    g_chain[N].get_fd_calls++;                                                                   \
    if (g_chain[N].get_fd_result == VK_SUCCESS) *fd = 77;                                        \
    return g_chain[N].get_fd_result;                                                             \
  }                                                                                              \
  static VKAPI_ATTR void VKAPI_CALL mock_free_##N(VkDevice d, VkDeviceMemory m,                  \
                                                  const VkAllocationCallbacks *a) {              \
    (void)d;                                                                                     \
    (void)m;                                                                                     \
    (void)a;                                                                                     \
    g_chain[N].free_calls++;                                                                     \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_submit_##N(VkQueue q, uint32_t n, const VkSubmitInfo *s, \
                                                       VkFence f) {                              \
    (void)q;                                                                                     \
    (void)n;                                                                                     \
    (void)s;                                                                                     \
    (void)f;                                                                                     \
    g_chain[N].submit_calls++;                                                                   \
    g_chain[N].charges_at_submit = g_stub.charge_calls;                                          \
    return g_chain[N].submit_result;                                                             \
  }                                                                                              \
  static VKAPI_ATTR VkResult VKAPI_CALL mock_submit2_##N(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, \
                                                        VkFence f) {                             \
    (void)q;                                                                                     \
    (void)n;                                                                                     \
    (void)s;                                                                                     \
    (void)f;                                                                                     \
    g_chain[N].submit2_calls++;                                                                  \
    g_chain[N].charges_at_submit = g_stub.charge_calls;                                          \
    return g_chain[N].submit_result;                                                             \
  }                                                                                              \
  static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa_##N(VkDevice d, const char *name) {  \
    (void)d;                                                                                     \
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)mock_submit_##N;              \
    if (!strcmp(name, "vkQueueSubmit2KHR") && g_chain[N].no_submit2_khr) return NULL;            \
    if (!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR"))                  \
      return (PFN_vkVoidFunction)mock_submit2_##N;                                               \
    if (!strcmp(name, "vkGetMemoryFdKHR"))                                                       \
      return g_chain[N].no_get_fd ? NULL : (PFN_vkVoidFunction)mock_get_fd_##N;                  \
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)mock_free_##N;                 \
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)mock_destroy_device_##N;    \
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)mock_allocate_##N;         \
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

/* Like layer_create_device, with `chain` (may be NULL) after the link in pNext. */
static MOCK_UNUSED VkResult layer_create_device_with(int n, mock_handle_t *phys, mock_handle_t *handle,
                                                     VkResult result, const void *chain, VkDevice *out);

static MOCK_UNUSED VkResult layer_create_device(int n, mock_handle_t *phys, mock_handle_t *handle, VkResult result,
                                    VkDevice *out) {
  return layer_create_device_with(n, phys, handle, result, NULL, out);
}

static MOCK_UNUSED VkResult layer_create_device_with(int n, mock_handle_t *phys, mock_handle_t *handle,
                                                     VkResult result, const void *chain, VkDevice *out) {
  static VkLayerDeviceLink links[2];
  links[1] = (VkLayerDeviceLink){0};
  links[0] = (VkLayerDeviceLink){.pNext = &links[1],
                                 .pfnNextGetInstanceProcAddr = mock_gipa(n),
                                 .pfnNextGetDeviceProcAddr = mock_gdpa(n)};
  VkLayerDeviceCreateInfo link = {.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO,
                                  .pNext = chain,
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
