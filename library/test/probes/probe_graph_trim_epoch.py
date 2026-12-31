#!/usr/bin/env python3
"""Run isolated admission checks against a disposable copy of the library."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


def run(*args):
    subprocess.run(args, check=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('library', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='admission-', dir='.') as tmp:
        tree = Path(tmp).resolve()
        src = tree / 'library'
        shutil.copytree(args.library, src)
        hook = src / 'src/cuda_hook.c'
        source = hook.read_text()
        start = source.index('static CUresult graph_mem_admit_dev(')
        end = source.index('\n}', start) + 2
        original = source[start:end]
        assert original.count('uint64_t start = epoch ?') == 1
        assert original.count('size_t available = graph_pool_available') == 1
        signature = original[:original.index('{') + 1]
        assert 'const graph_mem_dev_t *d' in signature
        probe = r'''
static int graph_probe_mode;
static size_t graph_probe_reserved;
'''
        instrumented = original.replace('  cuuint64_t reserved = 0;', '''  if (graph_probe_mode == 2) __atomic_add_fetch(epoch, 2, __ATOMIC_ACQ_REL);
  cuuint64_t reserved = 0;''').replace('  size_t available = graph_pool_available', '''  if (graph_probe_mode) {
    graph_probe_reserved = reserved;
    return CUDA_SUCCESS;
  }
  size_t available = graph_pool_available''')
        args_count = signature[signature.index('('):].count(',') + 1
        invoke = 'graph_mem_admit_dev(&d' + ', NULL' * (args_count - 1) + ')'
        driver = '''
int graph_probe_epoch(int mode) {
  graph_mem_dev_t d = {0};
  d.need = 1;
  graph_probe_mode = mode;
  graph_probe_reserved = SIZE_MAX;
  __atomic_store_n(&g_capture_trim_epoch[0], mode == 3 ? 1 : 0, __ATOMIC_RELEASE);
  (void)''' + invoke + ''';
  __atomic_store_n(&g_capture_trim_epoch[0], 0, __ATOMIC_RELEASE);
  graph_probe_mode = 0;
  return mode == 1 ? graph_probe_reserved == 96 * 1024 * 1024 : graph_probe_reserved == 0;
}
'''
        hook.write_text(source[:start] + probe + instrumented + driver + source[end:])
        test = src / 'test/nogpu/test_driver_growth_limit.c'
        content = test.read_text()
        anchor = '  capture_trim_faults();'
        assert content.count(anchor) == 1
        test.write_text(content.replace(anchor, '''  extern int graph_probe_epoch(int mode);
  state(LIMIT - 16 * MIB, 0);
  g_pool = 96 * MIB;
  for (int mode = 1; mode <= 3; ++mode) {
    CHECK(graph_probe_epoch(mode), "graph trim epoch mode=%d", mode);
  }
''' + anchor))
        build = tree / 'build'
        run('cmake', '-S', str(src), '-B', str(build), '-DBUILD_TESTS=ON',
            '-DBUILD_SM_NODE_TESTS=ON', '-DVGPU_RUN_HOOK_CHECKS=OFF', '-DCMAKE_BUILD_TYPE=Release')
        run('cmake', '--build', str(build), '-j6', '--target', 'test_driver_growth_limit')
        binary = next(build.rglob('test_driver_growth_limit'))
        run(str(binary))
        guard = next(line for line in instrumented.splitlines() if 'if (epoch &&' in line)
        hook.write_text(hook.read_text().replace(guard, '  (void)start;'))
        run('cmake', '--build', str(build), '-j6', '--target', 'test_driver_growth_limit')
        bad = subprocess.run([str(binary)], capture_output=True, text=True)
        log = bad.stdout + bad.stderr
        if not bad.returncode or not all('graph trim epoch mode=' + str(i) in log for i in (2, 3)):
            raise RuntimeError('missing epoch guard escaped detection')
        print('PASS epoch stable, changed, active and negative control')


if __name__ == '__main__':
    main()
