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

/* The 64-bit registration data, the fdinfo parser, the cap and the registry
 * paths. No GPU. */
#include "include/hook.h"
#include "include/orphan.h"
#include "orphan_test.h"

static void codec(void) {
  uint64_t d = 0;
  orphan_registration_t r;
  CHECK(orphan_encode(0, 1, 1, &d) == 0, "1 byte");
  CHECK(orphan_decode(d, &r) == 1 && r.host_index == 0 && r.group == 1 && r.bytes == MIB,
        "1 byte rounds up to one MiB: %llx", (unsigned long long)d);
  CHECK(d >> 63 == 1, "magic bit");
  CHECK(orphan_encode(31, MIB, 7, &d) == 0 && orphan_decode(d, &r) == 1, "exactly 1 MiB");
  CHECK(r.host_index == 31 && r.bytes == MIB && r.group == 7, "fields");
  CHECK(orphan_encode(5, MIB + 1, 0xffffffffU, &d) == 0 && orphan_decode(d, &r) == 1, "MiB+1");
  CHECK(r.bytes == 2 * MIB && r.group == 0xffffffffU && r.host_index == 5, "rounding / max group");
  CHECK(orphan_encode(1, ORPHAN_MAX_PAGES * MIB, 2, &d) == 0 && orphan_decode(d, &r) == 1 &&
            r.bytes == ORPHAN_MAX_PAGES * MIB, "largest size");
  CHECK(orphan_encode(1, ORPHAN_MAX_PAGES * MIB + 1, 2, &d) == -1, "size too large");
  CHECK(orphan_encode(32, MIB, 2, &d) == -1, "host index 32");
  CHECK(orphan_encode(0, MIB, 0, &d) == -1, "group 0 is the sentinel's");
  CHECK(orphan_encode(0, 0, 3, &d) == -1, "empty");
  uint64_t s = orphan_sentinel(0x12345678);
  CHECK((s >> 63) == 0 && (s & 0xffffffffULL) == 0, "sentinel layout %llx", (unsigned long long)s);
  CHECK(orphan_decode(s, &r) == 0, "a sentinel is not a registration");
  CHECK(orphan_sentinel(1) != orphan_sentinel(2), "sentinels differ by tag");
}

static void fdinfo(void) {
  uint64_t d = 0;
  /* lines as the S0 spike read them */
  CHECK(orphan_parse_fdinfo_line("pos:\t0\n", &d) == 0, "pos line");
  CHECK(orphan_parse_fdinfo_line("flags:\t02000002\n", &d) == 0, "flags line");
  CHECK(orphan_parse_fdinfo_line("tfd:       59 events:       18 data:             1000  pos:0 ino:318 sdev:7\n", &d) == 1 && d == 0x1000, "tfd line %llx", (unsigned long long)d);
  CHECK(orphan_parse_fdinfo_line("tfd:       33 events:       18 data: 8000004000000001  pos:0 ino:318 sdev:7", &d) == 1 && d == 0x8000004000000001ULL, "high bit data %llx", (unsigned long long)d);
  CHECK(orphan_parse_fdinfo_line("tfd:       33 events:       18\n", &d) == -1, "tfd without data");
  CHECK(orphan_parse_fdinfo_line("tfd:       33 events:       18 data: zz\n", &d) == -1, "unreadable data");
  CHECK(orphan_parse_fdinfo_line("", &d) == 0, "empty line");
}

static void cap(void) {
  CHECK(orphan_cap(100, 1000, 800) == 100, "below unattributed");
  CHECK(orphan_cap(300, 1000, 800) == 200, "capped");
  CHECK(orphan_cap(300, 800, 1000) == 0, "nothing unattributed");
  CHECK(orphan_cap(0, 1000, 0) == 0, "no orphan");
}

static void paths(void) {
  unsetenv(SESSION_PATH_ENV);
  session_paths_reset();
  CHECK(strcmp(session_path(SESSION_ORPHAN_FILE), ORPHAN_FILE_PATH_LOCAL) == 0, "local file %s",
        session_path(SESSION_ORPHAN_FILE));
  CHECK(strncmp(session_path(SESSION_ORPHAN_FILE), session_path(SESSION_VMEM_DIR),
                strlen(session_path(SESSION_VMEM_DIR))) == 0,
        "not in the vmem directory: %s", session_path(SESSION_ORPHAN_FILE));
  setenv(SESSION_PATH_ENV, "/tmp/x/sess-a", 1);
  session_paths_reset();
  CHECK(strcmp(session_path(SESSION_ORPHAN_FILE),
               "/tmp/x/sess-a" VMEMORY_NODE_DIR "/" ORPHAN_FILE_NAME) == 0,
        "session file %s", session_path(SESSION_ORPHAN_FILE));
}

int main(void) {
  codec();
  fdinfo();
  cap();
  paths();
  return test_report("test_orphan_codec");
}
