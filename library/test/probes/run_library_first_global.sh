#!/usr/bin/env bash
# Run inside a single-device, 1024 MiB, non-oversold test environment.
# Verdict 3 means a fitting request was refused.
# Exit 2 means at least one over-budget global was usable. Exit 1 is a test error.
set -euo pipefail
unset LD_PRELOAD PROBE_EVENTS PROBE_AUTO PROBE_CALIBRATE PROBE_FREE_EPOCH PROBE_RAW PROBE_RECHECK
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cp -r "$root/../.." "$work/library"
hook="$work/library/src/cuda_hook.c"
# Inject experiments only into the disposable build.
experiment=0
unset PROBE_RETIRED PROBE_RECOVERY PROBE_REGISTRY PROBE_POOL_PAIR PROBE_RELEASE_FIRST PROBE_FULL_WINDOW PROBE_FREE_FIRST
case "${1-}" in
  '') ;;
  --pool-overlap) experiment=-1 ;;
  --load-overlap) experiment=-2 ;;
  --lazy-symbol-floor) experiment=1 ;;
  --pool-delta) experiment=2 ;;
  --free-window) experiment=3 ;;
  --free-and-pool) experiment=4 ;;
  --release-first) experiment=5; export PROBE_RELEASE_FIRST=1 ;;
  --full-window) experiment=6; export PROBE_FULL_WINDOW=1 ;;
  --full-reverse) experiment=7; export PROBE_FULL_WINDOW=1 PROBE_FREE_FIRST=1 ;;
  --two-pools-base) experiment=8 ;;
  --two-pools) experiment=9; export PROBE_POOL_PAIR=1 ;;
  --registry-pools) experiment=10; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 ;;
  --registry-recovery) experiment=11; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 ;;
  --registry-retired) experiment=12; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 PROBE_RETIRED=1 ;;
  --registry-events) experiment=13; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 PROBE_RETIRED=1 PROBE_EVENTS=1 ;;
  --registry-auto) experiment=14; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 PROBE_RETIRED=1 PROBE_AUTO=1 ;;
  --registry-calibrate) experiment=15; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 PROBE_RETIRED=1 PROBE_AUTO=1 PROBE_CALIBRATE=1 ;;
  --registry-epoch) experiment=16; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 PROBE_RETIRED=1 PROBE_AUTO=1 PROBE_CALIBRATE=1 PROBE_FREE_EPOCH=1 ;;
  --registry-raw) experiment=17; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 PROBE_RETIRED=1 PROBE_AUTO=1 PROBE_CALIBRATE=1 PROBE_FREE_EPOCH=1 PROBE_RAW=1 ;;
  --registry-recheck) experiment=18; export PROBE_POOL_PAIR=1 PROBE_REGISTRY=1 PROBE_RECOVERY=1 PROBE_RETIRED=1 PROBE_AUTO=1 PROBE_CALIBRATE=1 PROBE_FREE_EPOCH=1 PROBE_RAW=1 PROBE_RECHECK=1 ;;
  *) echo "Usage: $0 [--load-overlap|--pool-overlap|--lazy-symbol-floor|--pool-delta|--free-window|--free-and-pool|--release-first|--full-window|--full-reverse|--two-pools-base|--two-pools|--registry-pools|--registry-recovery|--registry-retired|--registry-events|--registry-auto|--registry-calibrate|--registry-epoch|--registry-raw|--registry-recheck]" >&2; exit 1 ;;
esac
if (( $# > 1 )); then exit 1; fi
python3 - "$hook" "$experiment" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
s = p.read_text()
# Keep the historical learning experiments independent of PTX prediction.
if sys.argv[2] != '0':
    anchor = '    library_predict_ptx(*library, code, &cache_full, growth);'
    if s.count(anchor) != 1:
        raise SystemExit('Unexpected PTX prediction anchor')
    s = s.replace(anchor, '    (void)library_predict_ptx;')
start = s.index('CUresult cuLibraryGetGlobal(CUdeviceptr *dptr, size_t *bytes, CUlibrary library, const char *name) {')
end = s.index('\n}', start)
part = s[start:end]
anchor = '  library_call_finish(&c, ret);'
if part.count(anchor) != 1:
    raise SystemExit('Unexpected library finish path')
if sys.argv[2] == '1':
    call = '''CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, bytes, library, name);'''
    if part.count(call) != 1:
        raise SystemExit('Unexpected cuLibraryGetGlobal dispatch')
    part = part.replace(call, '''size_t local_bytes = 0;
  size_t *reported = bytes;
  if (c.lock_held && dptr && !reported) reported = &local_bytes;
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, reported, library, name);
  extern int probe_lazy_loading(void) __attribute__((weak));
  if (ret == CUDA_SUCCESS && c.lock_held && reported && *reported &&
      probe_lazy_loading && probe_lazy_loading()) {
    library_cost_update(library, device, *reported, 0);
  }''')
if sys.argv[2] in ('2', '4', '6', '7'):
    begin = '  CUresult ret = CUDA_ENTRY_CHECK('
    if part.count(begin) != 1:
        raise SystemExit('Unexpected library lookup path')
    part = part.replace(begin, '''  extern size_t probe_pool_reserved(void) __attribute__((weak));
  size_t pool_before = c.lock_held && probe_pool_reserved ? probe_pool_reserved() : 0;
''' + begin)
    # The peer can only trim this pool between the two snapshots. Adjust
    # the initial sample so the existing finish path learns the net cost.
    part = part.replace(anchor, '''  if (ret == CUDA_SUCCESS && c.before_ok && pool_before) {
    size_t pool_after = probe_pool_reserved();
    if (pool_after < pool_before && c.before >= pool_before - pool_after)
      c.before -= pool_before - pool_after;
  }
''' + anchor)
    anchor = '  if (ret == CUDA_SUCCESS && c.before_ok && pool_before) {'
part = part.replace(anchor, '''  extern void probe_global_window(void) __attribute__((weak));
  if (ret == CUDA_SUCCESS && probe_global_window) probe_global_window();
''' + anchor)
if sys.argv[2] in ('3', '4'):
    # Arm only after admission, before the driver can materialize data.
    begin = '  CUresult ret = CUDA_ENTRY_CHECK('
    finish = '  library_call_finish(&c, ret);'
    if part.count(begin) != 1 or part.count(finish) != 1:
        raise SystemExit('Unexpected sampling boundaries')
    part = part.replace(begin, '''  extern void probe_sample_begin(void) __attribute__((weak));
  extern void probe_sample_end(void) __attribute__((weak));
  if (probe_sample_begin) probe_sample_begin();
''' + begin)
    part = part.replace(finish, finish + '''
  if (probe_sample_end) probe_sample_end();''')
if sys.argv[2] == '5':
    begin = '  library_call_t c;'
    if part.count(begin) != 1:
        raise SystemExit('Unexpected pre-sample path')
    part = part.replace(begin, '''  extern void probe_reverse_before_sample(void) __attribute__((weak));
  if (probe_reverse_before_sample) probe_reverse_before_sample();
''' + begin)
s = s[:start] + part + s[end:]
if sys.argv[2] == '5':
    dispatch = '  return _cuMemFree(dptr, CUDA_ENTRY_ENUM(cuMemFree_v2));'
    if s.count(dispatch) != 1:
        raise SystemExit('Unexpected free dispatch')
    s = s.replace(dispatch, '''  extern int probe_reverse_free_begin(CUdeviceptr) __attribute__((weak));
  extern void probe_reverse_free_end(CUdeviceptr, CUresult) __attribute__((weak));
  int owner = probe_reverse_free_begin && probe_reverse_free_end && probe_reverse_free_begin(dptr);
  CUresult result = _cuMemFree(dptr, CUDA_ENTRY_ENUM(cuMemFree_v2));
  if (owner) probe_reverse_free_end(dptr, result);
  return result;''')
if sys.argv[2] in ('3', '4'):
    import re
    s, count = re.subn(r'(?m)^CUresult\s+(?:CUDAAPI\s+)?cuMemFree_v2\(CUdeviceptr\s+(\w+)\)\s*\{',
                       lambda m: m.group() + '''
  extern void probe_free_enter(CUdeviceptr) __attribute__((weak));
  if (probe_free_enter) probe_free_enter(''' + m.group(1) + ''');''', s)
    if count != 1:
        raise SystemExit('Unexpected cuMemFree_v2 definition')
def replace_one(source, key, replacement):
    if source.count(key) != 1:
        raise SystemExit('Unexpected hook anchor: ' + key)
    return source.replace(key, replacement)

if sys.argv[2] in ('6', '7'):

    # Use the device already queried by the real free path. Keep both ABI
    # dispatches and the internal UVA path, without a second driver query.
    first = s.index('static CUresult mem_free_with_sequence(')
    last = s.index('\n}', first)
    body = s[first:last]
    dispatch = '  __atomic_add_fetch(&g_free_active, 1, __ATOMIC_SEQ_CST);'
    done = '  if (likely(ret == CUDA_SUCCESS)) {'
    body = replace_one(body, dispatch, '  probe_gate_enter(device, 0);\n' + dispatch)
    body = replace_one(body, done, '  probe_gate_leave(device, 0);\n' + done)
    s = s[:first] + body + s[last:]
    before = '  c->release_quiet = library_release_snapshot(device, &c->release_version);'
    s = replace_one(s, before, '  probe_gate_enter(c->device, 1);\n' + before)
    refused = '  if (!known && !c->before_ok) {'
    s = replace_one(s, refused, refused + '\n    probe_gate_leave(c->device, 1);')
    refused = '  if (!room) {\n    unlock_gpu_device(&c->lock);'
    s = replace_one(s, refused, '  if (!room) {\n    probe_gate_leave(c->device, 1);\n    unlock_gpu_device(&c->lock);')
    unlock = '    unlock_gpu_device(&c->lock);\n    c->lock_held = 0;'
    pos = s.index('static void library_call_finish(')
    end = s.index('\n}', pos)
    s = s[:pos] + replace_one(s[pos:end], unlock, '    probe_gate_leave(c->device, 1);\n' + unlock) + s[end:]
    entry = 'static CUresult mem_free_with_sequence('
    s = replace_one(s, entry, '#include "../test/probes/library_sample_gate.h"\n' + entry)
if sys.argv[2] in ('9', '10', '11', '12', '13', '14', '15', '16', '17', '18'):
    def inject(key, replacement):
        global s
        if s.count(key) != 1:
            raise SystemExit('Unexpected pair snapshot anchor: ' + key)
        s = s.replace(key, replacement)

    inject('  int before_ok;\n  size_t before;', '''  unsigned pool_epoch;
  int before_ok;
  size_t before;''')
    before = '  c->before_ok = library_usage_snapshot(host_index, &c->before, NULL, &c->witness);'
    inject(before, '  c->before_ok = pair_usage(host_index, &c->before, &c->pool_epoch);')
    # This experiment supplies its own paired samples and recovery logic.
    after = '    int after_ok = library_after_sample(c, &after);'
    inject(after, '''    unsigned epoch;
    int after_ok = pair_usage(c->host_index, &after, &epoch) &&
                   c->before_ok && epoch == c->pool_epoch;''')
    record = '      library_cost_record(c, after - c->before);'
    inject(record, record + '''
      extern void probe_learned(size_t) __attribute__((weak));
      if (probe_learned) probe_learned(after - c->before);''')
    begin = 'static library_call_action_t library_call_begin('
    inject(begin, '''static int pair_usage(int host, size_t *out, unsigned *epoch) {
  extern int probe_pool_snapshot(size_t *, unsigned *) __attribute__((weak));
  if (!probe_pool_snapshot) return 0;
  for (int attempt = 0; attempt < 3; ++attempt) {
    size_t left[2], right[2], raw;
    unsigned first, last;
    if (!probe_pool_snapshot(left, &first) || !library_used_bytes(host, &raw) ||
        !probe_pool_snapshot(right, &last)) continue;
    if (first != last || left[0] != right[0] || left[1] != right[1]) continue;
    if (left[0] > raw || left[1] > raw - left[0]) continue;
    *out = raw - left[0] - left[1];
    *epoch = first;
    return 1;
  }
  return 0;
}

''' + begin)
    if sys.argv[2] in ('10', '11', '12', '13', '14', '15', '16', '17', '18'):
        # Only the experimental copy serializes destroy against attribute
        # reads. Any change of pool membership invalidates the interval.
        entry = 'static void pool_dev_reset_after_fork(void) {'
        inject(entry, '#include "../test/probes/library_pool_snapshot.h"\n' + entry)
        mark = 'if (created || new_pool) e->generation = ++g_pool_generation;'
        inject(mark, '''if (created || new_pool) {
      e->generation = ++g_pool_generation;
      ++probe_pool_revision;
    }''')
        remove = 'if (e && e->generation == generation) slot_table_remove(&g_pool_dev, e);'
        inject(remove, '''if (e && e->generation == generation) {
    ++probe_pool_revision;
    slot_table_remove(&g_pool_dev, e);
  }''')
        start = '  uint64_t generation = pool_dev_generation(pool);'
        inject(start, '  probe_destroy_enter();\n' + start)
        finish = '  if (ret == CUDA_SUCCESS && generation) pool_dev_forget(pool, generation);'
        inject(finish, finish + '\n  if (pthread_rwlock_unlock(&probe_pool_lifetime)) abort();')
        inject('pair_usage(int host,', 'pair_usage(CUdevice dev, int host,')
        inject('pair_usage(host_index,', 'pair_usage(device, host_index,')
        inject('pair_usage(c->host_index,', 'pair_usage(c->device, c->host_index,')
        inject('  extern int probe_pool_snapshot(size_t *, unsigned *) __attribute__((weak));\n'
               '  if (!probe_pool_snapshot) return 0;\n', '')
        inject('probe_pool_snapshot(left,', 'probe_registry_snapshot(dev, left,')
        inject('probe_pool_snapshot(right,', 'probe_registry_snapshot(dev, right,')
        # Distinguish the revision of an individual read from the cost
        # interval. Keep mode 10's conservative invalidation as a control.
        inject('    unsigned first, last;', '    unsigned first, last, cost_first, cost_last;')
        inject('dev, left, &first)', 'dev, left, &first, &cost_first)')
        inject('dev, right, &last)', 'dev, right, &last, &cost_last)')
        if sys.argv[2] in ('11', '12', '13', '14', '15', '16', '17', '18'):
            inject('      ++probe_pool_revision;', '      ++probe_pool_revision;\n      ++probe_cost_revision;')
            inject('static void pool_dev_forget(CUmemoryPool pool, uint64_t generation)',
                   'static void pool_dev_forget(CUmemoryPool pool, uint64_t generation, int empty)')
            inject('    ++probe_pool_revision;\n    slot_table_remove',
                   '    ++probe_pool_revision;\n    if (!empty) ++probe_cost_revision;\n    slot_table_remove')
            inject(start, start + '\n  int empty = generation && probe_pool_empty(pool);')
            inject('pool_dev_forget(pool, generation);', 'pool_dev_forget(pool, generation, empty);')
            inject('    *epoch = first;', '    *epoch = cost_first;')
            inject('    if (first != last || left[0]', '    if (first != last || cost_first != cost_last || left[0]')
            # One final post-sample inside the same admission window. Do not
            # carry the initial reading over unrelated allocations or frees.
            inject('static int pair_usage(CUdevice dev,', 'static int pair_usage(int post, CUdevice dev,')
            inject('pair_usage(device, host_index,', 'pair_usage(0, device, host_index,')
            inject('pair_usage(c->device, c->host_index,', 'pair_usage(1, c->device, c->host_index,')
            pos = s.index('static int pair_usage(')
            end = s.index('\n}', pos)
            s = s[:pos] + s[pos:end].replace('attempt < 3', 'attempt < (post ? 4 : 3)') + s[end:]
        if sys.argv[2] in ('12', '13', '14', '15', '16', '17', '18'):
            if sys.argv[2] in ('15', '16', '17', '18'):
                if sys.argv[2] in ('16', '17', '18'):
                    inject(entry, '#define PROBE_FREE_EPOCH 1\n' + entry)
                    inject('  return mem_free_with_sequence(dptr, sequence, entry);', '''  __atomic_add_fetch(&probe_active_frees, 1, __ATOMIC_SEQ_CST);
  CUresult result = mem_free_with_sequence(dptr, sequence, entry);
  extern void probe_free_returned(CUdeviceptr) __attribute__((weak));
  if (probe_free_returned) probe_free_returned(dptr);
  __atomic_add_fetch(&probe_free_epoch, 1, __ATOMIC_SEQ_CST);
  __atomic_sub_fetch(&probe_active_frees, 1, __ATOMIC_SEQ_CST);
  return result;''')
                inject(entry, '#define PROBE_CALIBRATE 1\n' + entry)
                sync = '  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxSynchronize);'
                inject(sync, '  probe_sync_sample(0);\n' + sync +
                       '\n  if (ret == CUDA_SUCCESS) probe_sync_sample(1);')
                inject(begin, '''static void probe_sync_sample(int after) {
  if (!tentative.library || tentative.owner != probe_current_ctx()) return;
#ifdef PROBE_FREE_EPOCH
  if (!after) {
    probe_sync_epoch = __atomic_load_n(&probe_free_epoch, __ATOMIC_SEQ_CST);
    probe_quiet_start = !__atomic_load_n(&probe_active_frees, __ATOMIC_SEQ_CST);
  }
#endif
  size_t used;
  unsigned epoch;
  int valid = pair_usage(1, tentative.dev, tentative.host, &used, &epoch) &&
              epoch == tentative.epoch;
  if (!after) {
    tentative.matched = valid && used == tentative.post;
    extern void probe_sync_window(void) __attribute__((weak));
    if (probe_sync_window) probe_sync_window();
    return;
  }
  extern void probe_calibrated(size_t) __attribute__((weak));
#ifdef PROBE_FREE_EPOCH
  valid = valid && probe_quiet_start && !__atomic_load_n(&probe_active_frees, __ATOMIC_SEQ_CST) &&
          probe_sync_epoch == __atomic_load_n(&probe_free_epoch, __ATOMIC_SEQ_CST);
#endif
  size_t confirmed = 0;
  if (tentative.matched && valid && used <= tentative.post &&
      tentative.post - used == tentative.bytes && tentative.growth > tentative.bytes) {
    confirmed = tentative.growth - tentative.bytes;
    library_cost_update(tentative.library, tentative.dev, confirmed, 0);
    tentative.library = NULL;
  }
  tentative.owner = NULL;
  if (probe_calibrated) probe_calibrated(confirmed);
}

''' + begin)
                lookup = '  *cost = e != NULL ? e->growth : 0;'
                inject(lookup, lookup + '''
  if (tentative.library == library && tentative.dev == device && tentative.growth > *cost) {
    *known = 1;
    *cost = tentative.growth;
  }''')
                inject(record, '''      int deferred = 0;
      for (int i = 0; i < 2; ++i) {
        probe_block_t *b = &probe_blocks[i];
        if (!b->pending || !b->retired) continue;
        if (tentative.library) abort();
        tentative.library = c->library;
        tentative.dev = c->device;
        tentative.owner = b->ctx;
        tentative.host = c->host_index;
        tentative.epoch = epoch;
        tentative.post = after;
        tentative.bytes = b->bytes;
        tentative.growth = after - c->before;
        deferred = 1;
      }
      if (!deferred) library_cost_record(c, after - c->before);''')
                if sys.argv[2] in ('17', '18'):
                    # The pre-sample excluded both pools. Retain all post-sample
                    # bytes when the pool correction is unavailable.
                    end_pair = '                   c->before_ok && epoch == c->pool_epoch;'
                    inject(end_pair, end_pair + '''
    if (!after_ok && c->before_ok && !tentative.library && !capture_reg_any()) {
      extern void probe_raw_budget(size_t) __attribute__((weak));
      size_t first, last, left[2], right[2];
      unsigned rev, end_rev, cost_rev, end_cost;
      int left_ok = probe_registry_snapshot(c->device, left, &rev, &cost_rev);
      if (library_used_bytes(c->host_index, &first) &&
          library_used_bytes(c->host_index, &last) && first == last && last > c->before) {
        tentative.library = c->library;
        tentative.dev = c->device;
        tentative.owner = NULL;
        size_t growth = last - c->before;
        if (probe_registry_snapshot(c->device, right, &end_rev, &end_cost) &&
            left_ok && rev == end_rev && cost_rev == end_cost && cost_rev == c->pool_epoch &&
            left[0] == right[0] && left[1] == right[1] &&
            left[0] < growth && left[1] < growth - left[0]) {
          growth -= left[0] + left[1];
        }
        tentative.growth = growth;
        if (probe_raw_budget) probe_raw_budget(tentative.growth);
      }
    }''')
                unload = 'static void library_unload_forget(CUlibrary library) {'
                inject(unload, unload + '\n  if (tentative.library == library) tentative.library = NULL;')
            if sys.argv[2] in ('14', '15', '16', '17', '18'):
                inject(entry, '#define PROBE_AUTO 1\n' + entry)
                inject('    unsigned epoch;\n    int after_ok = pair_usage(',
                       '    probe_finish_events();\n    unsigned epoch;\n    int after_ok = pair_usage(')
            if sys.argv[2] in ('13', '14', '15', '16', '17', '18'):
                inject(entry, '#define PROBE_EVENTS 1\n' + entry)
            inject(entry, '#include "../test/probes/library_pool_retired.h"\n' + entry)

            def observe(signature, call):
                global s
                begin = s.index(signature + ' {')
                end = s.index('\n}', begin)
                part = s[begin:end]
                if part.count('  return ret;') != 1:
                    raise SystemExit('Unexpected return path: ' + signature)
                s = s[:begin] + part.replace('  return ret;', '  ' + call + '\n  return ret;') + s[end:]

            observe('CUresult cuMemAllocFromPoolAsync(CUdeviceptr *dptr, size_t bytesize,\n'
                    '                                 CUmemoryPool pool, CUstream hStream)',
                    'if (ret == CUDA_SUCCESS && dptr) probe_allocated(pool, *dptr, bytesize);')
            observe('CUresult cuMemFreeAsync(CUdeviceptr dptr, CUstream hStream)',
                    'if (ret == CUDA_SUCCESS) probe_enqueued(dptr, hStream);')
            observe('CUresult cuCtxSynchronize(void)', 'if (ret == CUDA_SUCCESS) probe_synced();')
            empty = '  int empty = generation && probe_pool_empty(pool);'
            inject(empty, empty + '\n  probe_block_t *block = generation && !empty ? probe_live_block(pool) : NULL;')
            forget = '  if (ret == CUDA_SUCCESS && generation) pool_dev_forget(pool, generation, empty);'
            inject(forget, '''  if (ret == CUDA_SUCCESS && generation) {
    if (block) {
      block->retired = 1;
      if (probe_retired_state) probe_retired_state(block->bytes);
    }
    pool_dev_forget(pool, generation, empty || block);
  }''')
            adjust = '    if (left[0] > raw || left[1] > raw - left[0]) continue;'
            inject(adjust, '    if (!probe_retired_offset(&left[0], post)) return 0;\n' + adjust)
if sys.argv[2] in ('17', '18'):
    used = 'static int library_used_bytes(int host_index, size_t *used) {'
    inject(used, used + '''
  extern int probe_usage_missing(void) __attribute__((weak));
  if (probe_usage_missing && probe_usage_missing()) return 0;''')
if sys.argv[2] == '18':
    inject('  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemPoolTrimTo, pool, minBytesToKeep);',
           '''  extern CUresult probe_trim(CUmemoryPool, size_t);
  CUresult ret = probe_trim(pool, minBytesToKeep);''')
    sample = 'static void probe_sync_sample(int after) {'
    inject(sample, '#include "../test/probes/library_pool_recheck.h"\n' + sample +
           '\n  if (after) probe_retry_usage();')
    growth = '        tentative.growth = growth;'
    inject(growth, '''        if (growth == last - c->before && !left_ok) {
          raw_sample.library = c->library;
          raw_sample.revision = probe_pool_revision;
          raw_sample.usage = last;
        }
''' + growth)
    notify = '        if (probe_raw_budget) probe_raw_budget(tentative.growth);\n      }'
    inject(notify, notify + ''' else {
        unavailable.library = c->library;
        unavailable.device = c->device;
        unavailable.context = c->ctx;
        unavailable.host = c->host_index;
        unavailable.epoch = c->pool_epoch;
        unavailable.before = c->before;
      }''')
    check = '  if (admission != MEMORY_PATH_GPU) {'
    inject(check, '''  if ((unavailable.library == library && unavailable.device == device) ||
      admission != MEMORY_PATH_GPU) {''')
    # State is defined after the cache helpers, so clear it at the unload call.
    forget = 'library_unload_forget(library);'
    inject(forget, '''{
    if (raw_sample.library == library) raw_sample.library = NULL;
    if (unavailable.library == library) unavailable.library = NULL;
    library_unload_forget(library);
  }''')
if sys.argv[2] == '-2':
    start = 'static int load_growth_refused(const driver_growth_t *g) {'
    if start not in s:
        start = 'static int driver_growth_refused(const driver_growth_t *g) {'
    if s.count(start) != 1:
        raise SystemExit('Unexpected load quota check')
    s = s.replace(start, start + '''
  extern void probe_global_window(void) __attribute__((weak));
  if (g->limited && probe_global_window) probe_global_window();''')
if sys.argv[2] == '-1':
    dispatch = '  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, bytes, library, name);'
    if s.count(dispatch) != 1:
        raise SystemExit('Unexpected global dispatch')
    s = s.replace(dispatch, '''  extern void probe_before_lookup(void) __attribute__((weak));
  if (probe_before_lookup) probe_before_lookup();
''' + dispatch)
    anchor = '  int sampled = library_used_bytes(c->host_index, after);'
    if s.count(anchor) != 1:
        raise SystemExit('Unexpected device sample path')
    s = s.replace(anchor, '''  extern void probe_device_lag(uint64_t *) __attribute__((weak));
  if (comparable && c->witness && probe_device_lag) probe_device_lag(&device_after);
''' + anchor)
    start = s.index('static int library_after_sample(')
    end = s.index('static void library_call_finish(', start)
    read = 'library_used_bytes(c->host_index, after)'
    if read not in s[start:end]:
        raise SystemExit('Unexpected post-sample path')
    s = s[:start] + '''extern void probe_lag(size_t *) __attribute__((weak));
static int probe_post_read(int host, size_t *used) {
  int ok = library_used_bytes(host, used);
  if (ok && probe_lag) probe_lag(used);
  return ok;
}
''' + s[start:end].replace(read, 'probe_post_read(c->host_index, after)') + s[end:]
    free = '  ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuMemFreeAsync), dptr, hStream);'
    if s.count(free) != 1:
        raise SystemExit('Unexpected async free dispatch')
    s = s.replace(free, free + '''
  extern void probe_async_free_returned(void) __attribute__((weak));
  if (ret == CUDA_SUCCESS && probe_async_free_returned) probe_async_free_returned();''')
p.write_text(s)
PY
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
cc -O2 -Wall -Wextra -Werror -rdynamic -pthread -I/usr/local/cuda/include \
  "$root/probe_library_first_global.c" -o "$work/probe" -Wl,-l:libcuda.so.1
status=0
scenarios=(learned fresh release trim partial pointer-only size-only multi eager
           multi-control multi-release multi-trim multi-partial)
if (( experiment >= 8 )); then
  scenarios=(dual-trim dual-retry dual-drift dual-lost dual-empty dual-destroy)
fi
if (( experiment >= 10 )); then scenarios+=(dual-race dual-persistent dual-retire-miss dual-live dual-early dual-pending); fi
if (( experiment == 13 )); then scenarios+=(dual-tail dual-error dual-capture dual-wrong dual-busy
                                      dual-error-retry dual-capture-retry dual-wrong-retry dual-busy-retry); fi
if (( experiment >= 14 )); then scenarios+=(dual-tail dual-error dual-busy dual-headroom dual-busy-room); fi
if (( experiment >= 15 )); then scenarios+=(dual-already dual-shift dual-sample-miss dual-transition dual-equal-free); fi
if (( experiment >= 16 )); then scenarios+=(dual-equal-active); fi
if (( experiment >= 17 )); then scenarios+=(dual-miss-room dual-destroy-room dual-persistent-room dual-held-room dual-held-tight dual-held-offline dual-tight-offline); fi
if (( experiment >= 17 )); then scenarios+=(dual-usage-miss); fi
if (( experiment == 18 )); then scenarios+=(dual-trim-miss); fi
if (( experiment == -1 )); then scenarios=(learned release trim partial multi-control multi-release multi-trim multi-partial dual-trim dual-destroy async multi-async query-only event-query event-sync retire-stream retire-context lag-zero lag-partial lag-once late-pool multi-late-pool late-stream late-event both-lag-zero both-lag-partial both-lag-multi both-lag-blocked both-lag-tail); fi
if (( experiment == -2 )); then
  scenarios=(load-module-equal load-module-partial load-library-equal load-library-partial
             load-module-alloc load-module-alloc-partial load-library-alloc load-library-alloc-partial)
fi
for scenario in "${scenarios[@]}"; do
  export CUDA_MODULE_LOADING=LAZY
  if [[ $scenario == eager || $scenario == load-* ]]; then export CUDA_MODULE_LOADING=EAGER; fi
  rc=0
  timeout 55 env LD_PRELOAD="$work/build/libvgpu-control.so" "$work/probe" "$scenario" || rc=$?
  echo "verdict $scenario $rc"
  case $rc in
    0) ;;
    3) if [[ $status == 0 ]]; then status=3; fi ;;
    2) if [[ $status != 1 ]]; then status=2; fi ;;
    *) status=1 ;;
  esac
done
exit "$status"
