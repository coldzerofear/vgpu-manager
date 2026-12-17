/*
Copyright 2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

package collector

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"
	"unsafe"

	"github.com/coldzerofear/vgpu-manager/pkg/config/vmem"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
)

func TestLiveLedgerPIDNamespace(t *testing.T) {
	root := t.TempDir()
	for host, blob := range map[string]string{
		"901": "Name: app\nState: S (sleeping)\nNStgid: 901 10\nNSpid: 901 14\n",
		"902": "State: Z (zombie)\nNStgid: 902 11\nThreads: 1\n",
		"903": "State: T (stopped)\nNSpid: 903 12\n",
		"904": "State: S (sleeping)\nNStgid: 904\n",
		"905": "State: S (sleeping)\n",
		"906": "State: S (sleeping)\nNStgid: 77 13\n",
		"907": "State: Z (zombie)\nNStgid: 907 15\nThreads: 2\n",
		"908": "State: Z (zombie)\nNStgid: 908 16\nThreads: unknown\n",
		"909": "State: Z (zombie)\nNStgid: 909 17\n",
	} {
		dir := filepath.Join(root, host)
		if err := os.Mkdir(dir, 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, "status"), []byte(blob), 0600); err != nil {
			t.Fatal(err)
		}
	}
	entries := []vmem.ProcessUsedT{
		{Pid: 10, Used: 20}, {Pid: 11, Used: 40}, {Pid: 12, Used: 3}, {Pid: 904, Used: 5}, {Pid: 82, Used: 80},
		{Pid: 15, Used: 64}, {Pid: 16, Used: 8}, {Pid: 17, Used: 4},
	}
	live, err := liveLedgerPIDs(root, []uint32{901, 902, 903, 904, 907, 908, 909})
	if err != nil {
		t.Fatal(err)
	}
	if got := sumLedgerEntries(entries, live); got != 104 {
		t.Fatalf("live usage = %d, want 104", got)
	}
	for _, unknown := range []uint32{905, 906} {
		live, err = liveLedgerPIDs(root, []uint32{901, unknown})
		if err == nil || live != nil {
			t.Fatalf("partial namespace evidence should not filter PID %d", unknown)
		}
		if got := sumLedgerEntries(entries, live); got != 224 {
			t.Fatalf("fallback usage = %d, want 224", got)
		}
	}
}

func TestSessionLedgerPIDsRejectsIncompleteInput(t *testing.T) {
	path := filepath.Join(t.TempDir(), "pids.config")
	if err := os.WriteFile(path, []byte("123\npartial\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if got, err := sessionLedgerPIDs(path).read(); err == nil || got != nil {
		t.Fatalf("incomplete list cannot be used to filter ledger: %v, %v", got, err)
	}
	if err := os.WriteFile(path, []byte("123\n456\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if got, err := sessionLedgerPIDs(path).read(); err != nil || len(got) != 2 || got[0] != 123 || got[1] != 456 {
		t.Fatalf("valid membership: %v, %v", got, err)
	}
}

func TestVMemUsageChecksLivenessAfterTakingSnapshot(t *testing.T) {
	path := filepath.Join(t.TempDir(), "vmem_node")
	pid := uint32(os.Getpid())
	// The test uses a host-proc PID and the ledger value it maps to.
	proc, err := os.ReadFile("/proc/self/status")
	if err != nil {
		t.Fatal(err)
	}
	local, alive, err := parseLedgerPID(proc, pid)
	if err != nil || !alive {
		t.Skipf("host PID evidence unavailable: %v", err)
	}
	data := &vmem.DeviceVMemoryT{
		Magic: vmem.VMemNodeMagic, LayoutVersion: vmem.VMemNodeLayoutVersion,
		RegionSize: uint32(unsafe.Sizeof(vmem.DeviceVMemoryT{})), DeviceCount: util.MaxDeviceCount,
	}
	data.Devices[0].ProcessesSize = 2
	data.Devices[0].Processes[0] = vmem.ProcessUsedT{Pid: local, Used: 64}
	data.Devices[0].Processes[1] = vmem.ProcessUsedT{Pid: local + 1, Used: 128}
	image := make([]byte, vmem.VMemNodeFileSize)
	copy(image, unsafe.Slice((*byte)(unsafe.Pointer(data)), int(unsafe.Sizeof(*data))))
	if err := os.WriteFile(path, image, 0600); err != nil {
		t.Fatal(err)
	}
	mapping, err := vmem.NewMmapDeviceVMemory(path)
	if err != nil {
		t.Fatal(err)
	}
	defer mapping.Close()
	scrape := vmemScrape{waitRemaining: vmemScrapeLockBudget}
	liveSource := func() ([]uint32, error) {
		// Liveness collection is outside the ledger transaction. An exclusive
		// writer succeeds even though this call is part of vmem usage sampling.
		if err := util.WriteLockedRecordFile(path, 0600, func(*os.File) error { return nil }); err != nil {
			t.Fatalf("ledger lock still held: %v", err)
		}
		return []uint32{pid}, nil
	}
	if used, err := scrape.usage(mapping, 0, &ledgerPIDSource{read: liveSource}); err != nil || used != 64 {
		t.Fatalf("filtered usage = %d, err = %v", used, err)
	}
	if used, err := scrape.usage(mapping, 0, &ledgerPIDSource{read: func() ([]uint32, error) {
		return nil, errors.New("no namespace evidence")
	}}); err != nil || used != 192 {
		t.Fatalf("fallback usage = %d, err = %v", used, err)
	}

	locked := make(chan struct{})
	release := make(chan struct{})
	done := make(chan error, 1)
	go func() {
		done <- util.WriteLockedRecordFile(path, 0600, func(*os.File) error {
			close(locked)
			<-release
			return nil
		})
	}()
	select {
	case <-locked:
	case err := <-done:
		close(release)
		t.Fatalf("hold ledger lock: %v", err)
	}
	scrape.waitRemaining = 10 * time.Millisecond
	_, waitErr := scrape.usage(mapping, 0, nil)
	close(release)
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if !errors.Is(waitErr, util.ErrRecordLockTimeout) || scrape.waitRemaining != 0 {
		t.Fatalf("lock budget = %v, err = %v", scrape.waitRemaining, waitErr)
	}
	if used, err := scrape.usage(mapping, 0, nil); err != nil || used != 192 {
		t.Fatalf("uncontended usage with no wait left = %d, err = %v", used, err)
	}
}
