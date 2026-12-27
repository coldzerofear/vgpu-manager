/*
 * Copyright (c) 2026, vgpu-manager authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* B1 compute load for Vulkan SM limiting (docs/vulkan_sm_limit_design.md §5).
 *
 * Submits a busy compute shader in a loop and reports, once a second, how many
 * submits went through and how much GPU time each one took, measured with
 * timestamp queries around the submit's dispatches. Also prints the
 * VK_NV_shader_sm_builtins geometry, to compare with the CUDA one.
 *
 * Environment (all optional):
 *   ITERS       FMA steps per invocation             (default 20000)
 *   GROUPS      workgroups of 256 per dispatch       (default 272)
 *   DISPATCHES  dispatches per submit                (default 1)
 *   DEPTH       submits in flight, 1 = wait for each (default 2)
 *   GAP_US      host sleep between the retired submit and the next one;
 *               with DEPTH=1 the GPU idles that long (default 0)
 *   RUN_SECONDS run time                             (default 10)
 *   ITERS2      from half time on, use this ITERS    (default: unchanged)
 *   VERIFY_OUTPUT=1 reads a final known dispatch after timing ends
 *
 * Output: "SM ..." geometry, one "SEC ..." line per second, one "SUMMARY ...". */
#include "probe_vk.h"
#include "vk_sm_busy_spv.h"

#define SLOTS 8

/* A build that adds a second load (vk_mixed_probe.c) reports it per second. */
#ifndef PROBE_EXTRA_SEC
#define PROBE_EXTRA_SEC() 0UL
#endif
#define MAX_LAT (1u << 21)
static double g_lat_ms[MAX_LAT];
static unsigned long g_lat_n;

static int cmp_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

#define VK_FUNCS_COMPUTE(X)                                                     \
  X(vkCreateShaderModule)                                                       \
  X(vkDestroyShaderModule)                                                      \
  X(vkCreateDescriptorSetLayout)                                                \
  X(vkCreatePipelineLayout)                                                     \
  X(vkCreateComputePipelines)                                                   \
  X(vkCreateDescriptorPool)                                                     \
  X(vkAllocateDescriptorSets)                                                   \
  X(vkUpdateDescriptorSets)                                                     \
  X(vkCreateBuffer)                                                             \
  X(vkGetBufferMemoryRequirements)                                              \
  X(vkBindBufferMemory)                                                         \
  X(vkCreateCommandPool)                                                        \
  X(vkAllocateCommandBuffers)                                                   \
  X(vkBeginCommandBuffer)                                                       \
  X(vkEndCommandBuffer)                                                         \
  X(vkResetCommandBuffer)                                                       \
  X(vkCmdBindPipeline)                                                          \
  X(vkCmdBindDescriptorSets)                                                    \
  X(vkCmdPushConstants)                                                         \
  X(vkCmdDispatch)                                                              \
  X(vkCmdWriteTimestamp)                                                        \
  X(vkCmdResetQueryPool)                                                        \
  X(vkCreateQueryPool)                                                          \
  X(vkGetQueryPoolResults)                                                      \
  X(vkCreateFence)                                                              \
  X(vkWaitForFences)                                                            \
  X(vkResetFences)                                                              \
  X(vkMapMemory)                                                                \
  X(vkUnmapMemory)                                                              \
  X(vkCmdPipelineBarrier)

typedef struct {
#define X(n) PFN_##n n;
  VK_FUNCS_COMPUTE(X)
#undef X
} compute_fns_t;

static unsigned long env_ul(const char *name, unsigned long def) {
  const char *v = getenv(name);
  return v != NULL && *v != '\0' ? strtoul(v, NULL, 10) : def;
}

static void print_sm_builtins(probe_vk_t *v) {
  VkPhysicalDeviceShaderSMBuiltinsPropertiesNV sm = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV};
  VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                    .pNext = &sm};
  v->vkGetPhysicalDeviceProperties2(v->phys, &p2);
  printf("SM shaderSMCount=%u shaderWarpsPerSM=%u threads=%llu timestampPeriod=%.3f\n",
         sm.shaderSMCount, sm.shaderWarpsPerSM,
         (unsigned long long)sm.shaderSMCount * sm.shaderWarpsPerSM * 32ULL,
         p2.properties.limits.timestampPeriod);
}

int main(void) {
  unsigned long iters = env_ul("ITERS", 20000), groups = env_ul("GROUPS", 272);
  unsigned long dispatches = env_ul("DISPATCHES", 1), depth = env_ul("DEPTH", 2);
  unsigned long gap_us = env_ul("GAP_US", 0), seconds = env_ul("RUN_SECONDS", 10);
  unsigned long iters2 = env_ul("ITERS2", iters);
  if (depth < 1) depth = 1;
  if (depth > SLOTS) depth = SLOTS;
  if (dispatches < 1) dispatches = 1;

  probe_vk_t v;
  probe_vk_load(&v);
  probe_vk_instance(&v);
  print_sm_builtins(&v);
  probe_vk_device(&v, 0, NULL, 0);
  compute_fns_t f;
#define X(n)                                                                    \
  f.n = (PFN_##n)v.vkGetDeviceProcAddr(v.device, #n);                           \
  if (f.n == NULL) DIE("no %s", #n);
  VK_FUNCS_COMPUTE(X)
#undef X
  VkPhysicalDeviceProperties props;
  v.vkGetPhysicalDeviceProperties(v.phys, &props);
  double period_ns = props.limits.timestampPeriod;

  /* output buffer, 64 Ki floats */
  VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                            .size = 65536 * sizeof(float),
                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  VkBuffer buf;
  VKCHECK(f.vkCreateBuffer(v.device, &bci, NULL, &buf));
  VkMemoryRequirements req;
  f.vkGetBufferMemoryRequirements(v.device, buf, &req);
  VkDeviceMemory mem;
  int verify = env_ul("VERIFY_OUTPUT", 0) != 0;
  int memory_type = probe_vk_vram_type(&v);
  if (verify) {
    memory_type = -1;
    VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < v.mem.memoryTypeCount; i++) {
      if ((req.memoryTypeBits & (1u << i)) && (v.mem.memoryTypes[i].propertyFlags & host) == host) {
        memory_type = (int)i;
        if (v.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) break;
      }
    }
    if (memory_type < 0) DIE("no host-coherent memory for verification");
  }
  VKCHECK(probe_vk_alloc(&v, (uint32_t)memory_type, req.size, NULL, &mem));
  VKCHECK(f.vkBindBufferMemory(v.device, buf, mem, 0));

  VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                   .codeSize = sizeof(vk_sm_busy_spv),
                                   .pCode = vk_sm_busy_spv};
  VkShaderModule shader;
  VKCHECK(f.vkCreateShaderModule(v.device, &smci, NULL, &shader));
  VkDescriptorSetLayoutBinding bind = {.binding = 0,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       .descriptorCount = 1,
                                       .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
      .pBindings = &bind};
  VkDescriptorSetLayout dsl;
  VKCHECK(f.vkCreateDescriptorSetLayout(v.device, &dslci, NULL, &dsl));
  VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = 4};
  VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .setLayoutCount = 1,
                                     .pSetLayouts = &dsl,
                                     .pushConstantRangeCount = 1,
                                     .pPushConstantRanges = &pcr};
  VkPipelineLayout pl;
  VKCHECK(f.vkCreatePipelineLayout(v.device, &plci, NULL, &pl));
  VkComputePipelineCreateInfo cpci = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = shader,
                .pName = "main"},
      .layout = pl};
  VkPipeline pipe;
  VKCHECK(f.vkCreateComputePipelines(v.device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));
  VkDescriptorPoolSize ps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1};
  VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                     .maxSets = 1,
                                     .poolSizeCount = 1,
                                     .pPoolSizes = &ps};
  VkDescriptorPool dp;
  VKCHECK(f.vkCreateDescriptorPool(v.device, &dpci, NULL, &dp));
  VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                      .descriptorPool = dp,
                                      .descriptorSetCount = 1,
                                      .pSetLayouts = &dsl};
  VkDescriptorSet ds;
  VKCHECK(f.vkAllocateDescriptorSets(v.device, &dsai, &ds));
  VkDescriptorBufferInfo dbi = {.buffer = buf, .range = VK_WHOLE_SIZE};
  VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                              .dstSet = ds,
                              .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                              .pBufferInfo = &dbi};
  f.vkUpdateDescriptorSets(v.device, 1, &wds, 0, NULL);

  VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                 .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                 .queueFamilyIndex = v.queue_family};
  VkCommandPool pool;
  VKCHECK(f.vkCreateCommandPool(v.device, &cpi, NULL, &pool));
  VkCommandBuffer cb[SLOTS];
  VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                      .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                      .commandBufferCount = SLOTS};
  VKCHECK(f.vkAllocateCommandBuffers(v.device, &cbai, cb));
  VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                .queryCount = 2 * SLOTS};
  VkQueryPool qp;
  VKCHECK(f.vkCreateQueryPool(v.device, &qpci, NULL, &qp));
  VkFence fence[SLOTS];
  int busy[SLOTS] = {0};
  VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  for (int i = 0; i < SLOTS; i++) VKCHECK(f.vkCreateFence(v.device, &fci, NULL, &fence[i]));
  VkQueue queue;
  v.vkGetDeviceQueue(v.device, v.queue_family, 0, &queue);

  printf("CONFIG iters=%lu iters2=%lu groups=%lu dispatches=%lu depth=%lu gap_us=%lu seconds=%lu\n",
         iters, iters2, groups, dispatches, depth, gap_us, seconds);
  fflush(stdout);

  uint64_t start = probe_now_ns(), sec_start = start, end = start + seconds * 1000000000ULL;
  unsigned long sec_submits = 0, total_submits = 0, sec_n = 0;
  double sec_gpu_ms = 0, total_gpu_ms = 0, sec_max_ms = 0, sec_sub_max_ms = 0;
  unsigned long sec = 0, slot = 0;
  for (;;) {
    uint64_t now = probe_now_ns();
    int stopping = now >= end;
    /* retire the slot we are about to reuse (or every slot when stopping) */
    for (unsigned long k = 0; k < (stopping ? depth : 1); k++) {
      unsigned long s = stopping ? k : slot;
      if (!busy[s]) continue;
      VKCHECK(f.vkWaitForFences(v.device, 1, &fence[s], VK_TRUE, UINT64_MAX));
      uint64_t ts[2];
      VKCHECK(f.vkGetQueryPoolResults(v.device, qp, (uint32_t)(2 * s), 2, sizeof(ts), ts,
                                      sizeof(uint64_t),
                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
      double ms = (double)(ts[1] - ts[0]) * period_ns / 1e6;
      sec_gpu_ms += ms;
      sec_n++;
      if (ms > sec_max_ms) sec_max_ms = ms;
      busy[s] = 0;
    }
    now = probe_now_ns();
    if (now - sec_start >= 1000000000ULL || stopping) {
      double wall_ms = (double)(now - sec_start) / 1e6;
      printf("SEC t=%lu submits=%lu gpu_ms_avg=%.3f gpu_ms_max=%.3f busy=%.1f%% "
             "submit_ms_max=%.3f cuda_kernels=%lu\n",
             sec, sec_submits, sec_n ? sec_gpu_ms / (double)sec_n : 0.0, sec_max_ms,
             100.0 * sec_gpu_ms / wall_ms, sec_sub_max_ms, PROBE_EXTRA_SEC());
      sec_sub_max_ms = 0;
      fflush(stdout);
      total_gpu_ms += sec_gpu_ms;
      sec++;
      sec_start = now;
      sec_submits = sec_n = 0;
      sec_gpu_ms = sec_max_ms = 0;
    }
    if (stopping) break;
    if (gap_us) usleep((useconds_t)gap_us);

    uint32_t it = (uint32_t)(now - start >= seconds * 500000000ULL ? iters2 : iters);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VKCHECK(f.vkResetCommandBuffer(cb[slot], 0));
    VKCHECK(f.vkBeginCommandBuffer(cb[slot], &bi));
    f.vkCmdResetQueryPool(cb[slot], qp, (uint32_t)(2 * slot), 2);
    f.vkCmdWriteTimestamp(cb[slot], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, (uint32_t)(2 * slot));
    f.vkCmdBindPipeline(cb[slot], VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    f.vkCmdBindDescriptorSets(cb[slot], VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    f.vkCmdPushConstants(cb[slot], pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &it);
    for (unsigned long d = 0; d < dispatches; d++) f.vkCmdDispatch(cb[slot], (uint32_t)groups, 1, 1);
    f.vkCmdWriteTimestamp(cb[slot], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp,
                          (uint32_t)(2 * slot + 1));
    VKCHECK(f.vkEndCommandBuffer(cb[slot]));
    VKCHECK(f.vkResetFences(v.device, 1, &fence[slot]));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                       .commandBufferCount = 1,
                       .pCommandBuffers = &cb[slot]};
    uint64_t sub_t0 = probe_now_ns();
    VKCHECK(v.vkQueueSubmit(queue, 1, &si, fence[slot]));
    double sub_ms = (double)(probe_now_ns() - sub_t0) / 1e6;
    if (sub_ms > sec_sub_max_ms) sec_sub_max_ms = sub_ms;
    if (g_lat_n < MAX_LAT) g_lat_ms[g_lat_n++] = sub_ms;
    busy[slot] = 1;
    sec_submits++;
    total_submits++;
    slot = (slot + 1) % depth;
  }
  double wall_s = (double)(probe_now_ns() - start) / 1e9;
  qsort(g_lat_ms, g_lat_n, sizeof(double), cmp_double);
  printf("SUMMARY submits=%lu submits_per_s=%.1f gpu_busy=%.1f%% gpu_ms_per_submit=%.3f "
         "submit_ms_p50=%.3f submit_ms_p99=%.3f submit_ms_max=%.3f\n",
         total_submits, (double)total_submits / wall_s, 100.0 * total_gpu_ms / (wall_s * 1000.0),
         total_submits ? total_gpu_ms / (double)total_submits : 0.0,
         g_lat_n ? g_lat_ms[g_lat_n / 2] : 0.0, g_lat_n ? g_lat_ms[g_lat_n * 99 / 100] : 0.0,
         g_lat_n ? g_lat_ms[g_lat_n - 1] : 0.0);
  VKCHECK(v.vkDeviceWaitIdle(v.device));
  if (verify) {
    if (total_submits == 0) DIE("no timed Vulkan submits completed");
    void *mapped = NULL;
    VKCHECK(f.vkMapMemory(v.device, mem, 0, VK_WHOLE_SIZE, 0, &mapped));
    float *output = mapped;
    for (unsigned int i = 0; i < 256; i++) output[i] = -1.0f;

    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VKCHECK(f.vkResetCommandBuffer(cb[0], 0));
    VKCHECK(f.vkBeginCommandBuffer(cb[0], &bi));
    f.vkCmdBindPipeline(cb[0], VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    f.vkCmdBindDescriptorSets(cb[0], VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    uint32_t zero_iters = 0;
    f.vkCmdPushConstants(cb[0], pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &zero_iters);
    f.vkCmdDispatch(cb[0], 1, 1, 1);
    VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    f.vkCmdPipelineBarrier(cb[0], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &barrier, 0, NULL, 0, NULL);
    VKCHECK(f.vkEndCommandBuffer(cb[0]));
    VKCHECK(f.vkResetFences(v.device, 1, &fence[0]));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                           .commandBufferCount = 1, .pCommandBuffers = &cb[0]};
    VKCHECK(v.vkQueueSubmit(queue, 1, &submit, fence[0]));
    VKCHECK(f.vkWaitForFences(v.device, 1, &fence[0], VK_TRUE, UINT64_MAX));
    for (unsigned int i = 0; i < 256; i++) {
      float expected = (float)i * 1.0e-3f + 1.0f + 0.999f;
      if (!(output[i] >= expected - 1.0e-5f && output[i] <= expected + 1.0e-5f)) {
        DIE("Vulkan output %u: got %.8f expected %.8f", i, output[i], expected);
      }
    }
    f.vkUnmapMemory(v.device, mem);
    puts("Vulkan compute readback: PASS (256 words)");
  }

  probe_vk_close(&v);
  return 0;
}
