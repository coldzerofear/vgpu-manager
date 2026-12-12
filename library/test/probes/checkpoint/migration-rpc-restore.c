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

/* CRIU RPC restore transport for the local migration experiment. */
#include <criu.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int publish_pid(const char *path, int pid) {
  FILE *stream = fopen(path, "w");
  if (!stream) return -1;
  int written = fprintf(stream, "%d\n", pid);
  int closed = fclose(stream);
  return written > 0 && closed == 0 ? 0 : -1;
}

static int notify(char *action, criu_notify_arg_t data) {
  if (strcmp(action, "post-restore") != 0) return 0;
  int pid = criu_notify_pid(data);
  if (pid <= 0 || publish_pid("post-restore.pid", pid) != 0) return -1;
  for (int attempt = 0; attempt < 200; attempt++) {
    if (access("publish-rejected", F_OK) == 0) {
      fprintf(stderr, "post-restore publication rejected\n");
      return -1;
    }
    if (access("publish-ready", F_OK) == 0) return 0;
    usleep(100000);
  }
  return -1;
}

int main(int argc, char **argv) {
  if (argc != 2 || chdir(argv[1]) != 0) return 2;
  int images = open("images", O_RDONLY | O_DIRECTORY);
  int work = open(".", O_RDONLY | O_DIRECTORY);
  if (images < 0 || work < 0 || criu_init_opts() != 0) return 2;
  if (criu_set_service_binary("/lab/tool/criu") != 0 ||
      criu_set_config_file("restore-rpc.conf") != 0 ||
      criu_set_log_file("restore.log") != 0) return 2;
  criu_set_images_dir_fd(images);
  criu_set_work_dir_fd(work);
  criu_set_shell_job(true);
  criu_set_log_level(4);
  criu_set_notify_cb(notify);

  int pid = criu_restore();
  close(work);
  close(images);
  if (pid <= 0) {
    fprintf(stderr, "CRIU RPC restore failed: %d\n", pid);
    return 1;
  }
  return publish_pid("restore.pid", pid) == 0 ? 0 : 2;
}
