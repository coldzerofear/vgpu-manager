/*
 * Copyright (c) 2024, vgpu-manager Authors. All Rights Reserved.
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

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

/* Lab-only observation of the named CUDA symbols. No CUDA state changes here. */
typedef int (*checkpoint_fn)(int, void *);

#define TRACE_CHECKPOINT(name)                                     \
  int name(int target, void *args) {                               \
    checkpoint_fn real = (checkpoint_fn)dlsym(RTLD_NEXT, #name);    \
    fprintf(stderr, "checkpoint_hook %s self=%ld target=%d\n",       \
            #name, (long)getpid(), target);                         \
    return real ? real(target, args) : 801;                         \
  }

TRACE_CHECKPOINT(cuCheckpointProcessLock)
TRACE_CHECKPOINT(cuCheckpointProcessCheckpoint)
TRACE_CHECKPOINT(cuCheckpointProcessRestore)
TRACE_CHECKPOINT(cuCheckpointProcessUnlock)
