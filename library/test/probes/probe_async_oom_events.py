#!/usr/bin/env python3
"""Check quota, driver OOM and UVA events in a private test build."""
import pathlib
import shutil
import subprocess
import sys
import tempfile


def main():
    with tempfile.TemporaryDirectory(dir='.') as tmp:
        root = pathlib.Path(tmp).resolve()
        src = root / 'library'
        shutil.copytree(sys.argv[1], src)
        hook = src / 'src/cuda_hook.c'
        code = hook.read_text()
        start = code.index('CUresult cuMemAllocAsync(CUdeviceptr *dptr, size_t bytesize, CUstream hStream) {')
        end = code.index('\n}', start)
        body = code[start:end]
        for event, counter in [('METRICS_OOM_TOTAL_LIMIT', 'quota'),
                               ('METRICS_OOM_DRIVER_RETURN', 'driver')]:
            call = 'metrics_record_oom(host_index, ' + event + ');'
            if call not in body:
                raise RuntimeError('missing event site: ' + event)
            body = body.replace(call, 'do { ++observe_' + counter + '; ' + call + ' } while (0);')
        fallback = 'metrics_record_uva_fallback(host_index);'
        if fallback not in body:
            raise RuntimeError('missing UVA fallback site')
        body = body.replace(fallback, 'do { ++observe_fallback; ' + fallback + ' } while (0);')
        hook.write_text(code[:start] + 'int observe_quota, observe_driver, observe_fallback;\n' + body + code[end:])
        test = src / 'test/nogpu/test_driver_growth_limit.c'
        code = test.read_text()
        start = code.index('static void async_reclaim_faults(')
        end = code.index('\n}', start)
        body = code[start:end].replace('    CUdeviceptr ptr = 0;', '''    observe_quota = observe_driver = observe_fallback = 0;
    CUdeviceptr ptr = 0;''').replace('    int trims =', '''    CHECK(observe_quota == !cases[i].admitted && !observe_driver && !observe_fallback,
          "quota event %s: %d %d %d", cases[i].name, observe_quota, observe_driver, observe_fallback);
    int trims =''')
        assert 'quota event' in body
        setup = '''extern int observe_quota, observe_driver, observe_fallback;
static CUresult observe_managed(CUdeviceptr *ptr, size_t bytes, unsigned int flags) {
  (void)bytes; (void)flags;
  *ptr = 0x1a001;
  return CUDA_SUCCESS;
}
'''
        extra = '''
  CUDA_FAKE(cuMemAllocManaged, observe_managed);
  for (int oversold = 0; oversold <= 1; ++oversold) {
    state(0, 0);
    g_config.devices[0].memory_oversold = oversold;
    g_config.devices[0].real_memory = LIMIT;
    observe_quota = observe_driver = observe_fallback = 0;
    CUdeviceptr ptr = 0;
    CUresult ret = cuMemAllocAsync(&ptr, 7 * MIB, NULL);
    CHECK(ret == (oversold ? CUDA_SUCCESS : CUDA_ERROR_OUT_OF_MEMORY) &&
          !observe_quota && observe_driver == 1 && observe_fallback == oversold,
          "driver event oversold=%d ret=%d quota=%d driver=%d fallback=%d",
          oversold, ret, observe_quota, observe_driver, observe_fallback);
  }
  g_config.devices[0].memory_oversold = 0;
'''
        code = code[:start] + setup + body + extra + code[end:]
        assert code.count('  ++reclaim_allocs;') == 1
        code = code.replace('  ++reclaim_allocs;', '  if (bytes == 7 * MIB) return CUDA_ERROR_OUT_OF_MEMORY;\n  ++reclaim_allocs;')
        test.write_text(code)
        build = root / 'build'
        subprocess.run(['cmake', '-S', src, '-B', build, '-DBUILD_TESTS=ON', '-DBUILD_SM_NODE_TESTS=ON',
                        '-DVGPU_RUN_HOOK_CHECKS=OFF', '-DCMAKE_BUILD_TYPE=Release'], check=True)
        subprocess.run(['cmake', '--build', build, '-j6', '--target', 'test_driver_growth_limit'], check=True)
        subprocess.run([next(build.rglob('test_driver_growth_limit'))], check=True)
        print('PASS quota, trim success, driver OOM and UVA fallback')


if __name__ == '__main__':
    main()
