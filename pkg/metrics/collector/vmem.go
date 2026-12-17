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
	"bufio"
	"bytes"
	"context"
	"errors"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/coldzerofear/vgpu-manager/pkg/config/vmem"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"golang.org/x/sys/unix"
)

// A scrape can contain many ledgers. After the budget is spent, still try
// uncontended locks immediately and continue collecting the physical metrics.
const vmemScrapeLockBudget = time.Second

type vmemScrape struct {
	waitRemaining time.Duration
}

func (s *vmemScrape) open(path string) (*vmem.MmapDeviceVMemory, error) {
	start := time.Now()
	mapping, err := vmem.NewMmapDeviceVMemoryContext(context.Background(), path, min(s.waitRemaining, util.RecordLockTimeout))
	s.waitRemaining = max(0, s.waitRemaining-time.Since(start))
	return mapping, err
}

type ledgerPIDSource struct {
	read        func() ([]uint32, error)
	live        map[int32]struct{}
	unavailable bool
}

func cgroupLedgerPIDs(read func() []int) *ledgerPIDSource {
	return &ledgerPIDSource{read: func() ([]uint32, error) {
		pids := read()
		if pids == nil {
			return nil, errors.New("container PID list unavailable")
		}
		hostPIDs := make([]uint32, 0, len(pids))
		for _, pid := range pids {
			if pid <= 0 || pid > math.MaxInt32 {
				return nil, fmt.Errorf("invalid host PID %d", pid)
			}
			hostPIDs = append(hostPIDs, uint32(pid))
		}
		return hostPIDs, nil
	}}
}

func sessionLedgerPIDs(path string) *ledgerPIDSource {
	return &ledgerPIDSource{read: func() (pids []uint32, err error) {
		f, err := os.Open(path)
		if err != nil {
			return nil, err
		}
		defer func() { _ = f.Close() }()
		unlock, err := lockPidsConfigShared(f)
		if err != nil {
			return nil, err
		}
		defer func() { err = errors.Join(err, unlock()) }()
		scanner := bufio.NewScanner(f)
		for scanner.Scan() {
			line := strings.TrimSpace(scanner.Text())
			if line == "" {
				continue
			}
			pid, err := strconv.ParseUint(line, 10, 31)
			if err != nil || pid == 0 {
				return nil, fmt.Errorf("invalid PID list %q", path)
			}
			pids = append(pids, uint32(pid))
		}
		return pids, scanner.Err()
	}}
}

func (s *vmemScrape) usage(mapping *vmem.MmapDeviceVMemory, deviceIndex int, source *ledgerPIDSource) (uint64, error) {
	start := time.Now()
	unlock, err := mapping.RLockTimeout(deviceIndex, min(s.waitRemaining, util.RecordLockTimeout))
	s.waitRemaining = max(0, s.waitRemaining-time.Since(start))
	if err != nil {
		return 0, err
	}
	device, err := mapping.GetDeviceMemory(deviceIndex)
	if err != nil {
		return 0, errors.Join(err, unlock())
	}
	entries := slices.Clone(device.Processes[:min(device.ProcessesSize, uint32(len(device.Processes)))])
	if err := unlock(); err != nil {
		return 0, err
	}
	if len(entries) == 0 {
		return 0, nil
	}

	// Gather PID evidence after copying the ledger. A process that joins
	// between the earlier NVML/cgroup collection and the copy can own a charge.
	return sumLedgerEntries(entries, source.current(entries)), nil
}

func (s *ledgerPIDSource) current(entries []vmem.ProcessUsedT) map[int32]struct{} {
	if s == nil || s.unavailable {
		return nil
	}
	// A positive PID observation can be reused over this scrape. Refresh
	// misses against the newer ledger copy before excluding any charge.
	for _, entry := range entries {
		if _, ok := s.live[entry.Pid]; ok {
			continue
		}
		pids, err := s.read()
		if err == nil {
			s.live, err = liveLedgerPIDs("/proc", pids)
		}
		if err != nil {
			s.unavailable = true
			return nil
		}
		break
	}
	return s.live
}

// A nil map means the namespace membership could not be established.
func sumLedgerEntries(entries []vmem.ProcessUsedT, live map[int32]struct{}) uint64 {
	var used uint64
	for _, entry := range entries {
		if _, ok := live[entry.Pid]; live == nil || ok {
			used += entry.Used
		}
	}
	return used
}

func liveLedgerPIDs(procRoot string, hostPIDs []uint32) (map[int32]struct{}, error) {
	live := make(map[int32]struct{}, len(hostPIDs))
	visible := false
	for _, pid := range hostPIDs {
		if pid == 0 || pid > math.MaxInt32 {
			return nil, fmt.Errorf("invalid host PID %d", pid)
		}
		status, err := os.ReadFile(filepath.Join(procRoot, strconv.FormatUint(uint64(pid), 10), "status"))
		if os.IsNotExist(err) && errors.Is(unix.Kill(int(pid), 0), unix.ESRCH) {
			continue
		}
		if err != nil {
			return nil, err
		}
		localPID, alive, err := parseLedgerPID(status, pid)
		if err != nil {
			return nil, err
		}
		visible = true
		if alive {
			live[localPID] = struct{}{}
		}
	}
	if len(hostPIDs) > 0 && !visible {
		return nil, errors.New("none of the listed PIDs are visible in procfs")
	}
	return live, nil
}

func parseLedgerPID(status []byte, hostPID uint32) (pid int32, alive bool, err error) {
	var tgid, tid []string
	var state byte
	var threads string
	for _, line := range bytes.Split(status, []byte{'\n'}) {
		key, value, found := bytes.Cut(line, []byte{':'})
		if !found {
			continue
		}
		switch string(key) {
		case "NStgid":
			tgid = strings.Fields(string(value))
		case "NSpid":
			tid = strings.Fields(string(value))
		case "Threads":
			threads = strings.TrimSpace(string(value))
		case "State":
			if fields := bytes.Fields(value); len(fields) != 0 {
				state = fields[0][0]
			}
		}
	}
	if len(tgid) == 0 {
		tgid = tid
	}
	if state == 0 || len(tgid) == 0 || tgid[0] != strconv.FormatUint(uint64(hostPID), 10) {
		return 0, false, fmt.Errorf("PID namespace or process state unavailable for PID %d", hostPID)
	}
	local, err := strconv.ParseUint(tgid[len(tgid)-1], 10, 31)
	if err != nil || local == 0 {
		return 0, false, fmt.Errorf("invalid namespace PID for PID %d", hostPID)
	}
	switch state {
	case 'Z':
		// The thread-group leader can be a zombie while workers still use
		// the GPU. Like the C ledger reaper, retain the charge if unsure.
		count, err := strconv.ParseUint(threads, 10, 32)
		return int32(local), err != nil || count > 1, nil
	case 'X', 'x':
		return int32(local), false, nil
	default:
		return int32(local), true, nil
	}
}
