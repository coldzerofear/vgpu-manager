#!/usr/bin/env python3
"""Run a real exec creation inside capture-time Trim using a disposable build."""
import pathlib
import shutil
import subprocess
import sys
import tempfile


CALLBACK = r'''
#include <pthread.h>
static CUgraph probe_graph;
static CUcontext probe_context;
static CUgraphExec probe_exec;
static int probe_hits;
static CUresult probe_result;
static CUresult instantiate_in_context(void) {
  CHECK_DRV_API(cuCtxSetCurrent(probe_context));
  CUresult result = cuGraphInstantiateWithFlags(&probe_exec, probe_graph, 0);
  CHECK_DRV_API(cuCtxSetCurrent(NULL));
  return result;
}
static void *probe_create(void *unused) {
  (void)unused;
  probe_result = instantiate_in_context();
  return NULL;
}
void probe_trim_window(void) {
  if (!probe_graph) return;
  pthread_t thread;
  if (pthread_create(&thread, NULL, probe_create, NULL) || pthread_join(thread, NULL)) abort();
  if (probe_result != CUDA_SUCCESS || !probe_exec) {
    fprintf(stderr, "exec creation failed: %d\n", probe_result);
    abort();
  }
  ++probe_hits;
}
'''


def main():
    source = pathlib.Path(sys.argv[1]).resolve()
    launcher = pathlib.Path(sys.argv[2]).resolve()
    with tempfile.TemporaryDirectory(dir='.') as tmp:
        root = pathlib.Path(tmp).resolve()
        src = root / 'library'
        shutil.copytree(source, src)
        hook = src / 'src/cuda_hook.c'
        code = hook.read_text()
        anchor = '  CUresult result = CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGraphMemTrim, device);'
        assert code.count(anchor) == 1
        code = code.replace(anchor, '''  extern void probe_trim_window(void) __attribute__((weak));
  if (capturing && probe_trim_window) probe_trim_window();
''' + anchor)
        hook.write_text(code)
        test = src / 'test/test_graph_mem_admission.c'
        code = test.read_text()
        start = code.index('static int capture_trim_case(')
        end = code.index('static int capture_trim_cases(', start)
        case = code[start:end]
        destroy = next(line for line in case.splitlines() if 'cuGraphDestroy(warm)' in line)
        case = case.replace(destroy, '''    probe_context = ctx;
    probe_graph = warm;
    probe_exec = NULL;
    probe_hits = 0;''')
        pos = case.rindex('  return ')
        case = case[:pos] + '''  if (probe_hits != 1 || !probe_exec) abort();
  CHECK_DRV_API(cuGraphExecDestroy(probe_exec));
  CHECK_DRV_API(cuGraphDestroy(warm));
  probe_graph = NULL;
  if (!failed) puts("PASS real exec created during trim");
''' + case[pos:]
        tail = code[end:]
        finish = tail.index('\n}')
        tail = tail[:tail.index('{') + 1] + '''
  return capture_trim_case(ctx, CU_STREAM_CAPTURE_MODE_RELAXED, 0, 0, 0);
''' + tail[finish:]
        test.write_text(code[:start] + CALLBACK + case + tail)
        build = root / 'build'
        subprocess.run(['cmake', '-S', src, '-B', build, '-DVGPU_RUN_HOOK_CHECKS=OFF',
                        '-DCMAKE_BUILD_TYPE=Release'], check=True)
        subprocess.run(['cmake', '--build', build, '-j6', '--target', 'vgpu-control'], check=True)
        launch = root / 'launch.sh'
        launch.write_text(launcher.read_text().replace('"./$1"\n', '"./$1" --capture-trim\n'))
        for abi in ('std', 'ptsz'):
            flags = ['-DCUDA_API_PER_THREAD_DEFAULT_STREAM'] if abi == 'ptsz' else []
            binary = root / abi
            subprocess.run(['cc', '-O2', '-rdynamic', '-pthread', '-I/usr/local/cuda/include',
                            '-DTEST_DEVICE_ID=0', *flags, test, '-o', binary, '-ldl',
                            '-Wl,-l:libcuda.so.1,-l:libnvidia-ml.so.1'], check=True)
            subprocess.run(['unshare', '-m', '--propagation', 'private', 'bash', launch,
                            binary.relative_to(pathlib.Path.cwd()), build / 'libvgpu-control.so'],
                           check=True, timeout=70)


if __name__ == '__main__':
    main()
