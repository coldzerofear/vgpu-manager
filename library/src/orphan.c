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

#include <errno.h>

#include "include/orphan.h"

/* Not implemented yet. */
int orphan_encode(uint32_t host_index, uint64_t bytes, uint32_t group, uint64_t *data) {
  (void)host_index; (void)bytes; (void)group; (void)data;
  return -1;
}
int orphan_decode(uint64_t data, orphan_registration_t *out) {
  (void)data; (void)out;
  return 0;
}
uint64_t orphan_sentinel(uint32_t tag) {
  (void)tag;
  return ~0ULL;
}
int orphan_parse_fdinfo_line(const char *line, uint64_t *data) {
  (void)line; (void)data;
  return -1;
}
uint64_t orphan_cap(uint64_t orphan, uint64_t device_used, uint64_t attributed) {
  (void)orphan; (void)device_used; (void)attributed;
  return ~0ULL;
}
uint32_t orphan_new_group(void) { return 0; }
int orphan_export_register(int fd, uint32_t host_index, uint64_t bytes, uint32_t group) {
  (void)fd; (void)host_index; (void)bytes; (void)group;
  return -ENOSYS;
}
void orphan_export_released(uint32_t group) { (void)group; }
int orphan_registry_active(void) { return 0; }
uint64_t orphan_released_bytes(uint32_t host_index, orphan_member_fn member, void *ctx) {
  (void)host_index; (void)member; (void)ctx;
  return 0;
}
unsigned long orphan_fdinfo_reads(void) { return 0; }
