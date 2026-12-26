/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int gpu_check(const char *label) {
  void *ptr = NULL;
  unsigned char result = 0;
  cudaError_t ret = cudaMalloc(&ptr, sizeof(result));
  if (ret == cudaSuccess) ret = cudaMemset(ptr, 42, sizeof(result));
  if (ret == cudaSuccess) ret = cudaMemcpy(&result, ptr, sizeof(result), cudaMemcpyDeviceToHost);
  if (ptr != NULL) {
    cudaError_t cleanup = cudaFree(ptr);
    if (ret == cudaSuccess) ret = cleanup;
  }
  printf("%s: cuda=%d output=%u\n", label, ret, result);
  return ret != cudaSuccess || result != 42;
}

int main(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "exec-child") == 0) return gpu_check("exec child");
  if (argc != 2 || (strcmp(argv[1], "child-first") && strcmp(argv[1], "initialized") &&
                    strcmp(argv[1], "fork-exec"))) {
    fprintf(stderr, "usage: %s child-first|initialized|fork-exec\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, NULL, _IONBF, 0);
  const bool initialized = strcmp(argv[1], "initialized") == 0;
  const bool do_exec = strcmp(argv[1], "fork-exec") == 0;
  if ((initialized || do_exec) && gpu_check("parent before fork")) return 1;
  pid_t pid = fork();
  if (pid < 0) return 1;
  if (pid == 0) {
    if (do_exec) {
      execl("/proc/self/exe", argv[0], "exec-child", (char *)NULL);
      _exit(1);
    }
    if (initialized) {
      cudaError_t ret = cudaDeviceReset();
      printf("initialized child reset: cuda=%d\n", ret);
      if (ret == cudaErrorInitializationError) _exit(77);
      if (ret != cudaSuccess) _exit(1);
    }
    _exit(gpu_check("fork child"));
  }
  int status;
  if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || gpu_check("parent after fork")) return 1;
  return WEXITSTATUS(status);
}
