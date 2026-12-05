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

/* Stands in for a Vulkan driver (ICD) for test_vk_icd_dlsym: what makes a
 * library a driver is that it exports the ICD interface. The bodies are never
 * called; the test only asks where the symbols resolve. */
void vk_icdNegotiateLoaderICDInterfaceVersion(void) {}
void vk_icdGetInstanceProcAddr(void) {}
void vk_icdGetPhysicalDeviceProcAddr(void) {}
void vkGetInstanceProcAddr(void) {}
void vkCreateInstance(void) {}
void vkEnumerateInstanceVersion(void) {}
