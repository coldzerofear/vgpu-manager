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

package util

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

func tryOFDRecordLock(fd uintptr, typ int16, offset int64) error {
	return unix.FcntlFlock(fd, unix.F_OFD_SETLK, &unix.Flock_t{Type: typ, Whence: unix.SEEK_SET, Start: offset, Len: 1})
}

// TestFcntlRecordLockOFD verifies the two OFD properties the shared-memory
// locks rely on, both of which classic POSIX record locks lack:
//  1. A lock survives the close of an *unrelated* fd on the same inode
//     (classic locks would all be dropped by that close).
//  2. Locks from different fds of the same process still conflict
//     (classic same-process locks never conflict, giving no exclusion).
func TestFcntlRecordLockOFD(t *testing.T) {
	f, err := os.CreateTemp(t.TempDir(), "ofd")
	if err != nil {
		t.Fatal(err)
	}
	path := f.Name()
	if err = f.Truncate(4096); err != nil {
		t.Fatal(err)
	}
	_ = f.Close()

	open := func() *os.File {
		fd, err := os.OpenFile(path, os.O_RDWR, 0644)
		if err != nil {
			t.Fatal(err)
		}
		return fd
	}

	fd1 := open()
	defer fd1.Close()
	fd2 := open()
	defer fd2.Close()

	// Two write locks on two different bytes, via two separate fds.
	if err = tryOFDRecordLock(fd1.Fd(), unix.F_WRLCK, 0); err == unix.EINVAL {
		t.Skip("kernel lacks OFD locks")
	} else if err != nil {
		t.Fatalf("lock @0 via fd1: %v", err)
	}
	if err = tryOFDRecordLock(fd2.Fd(), unix.F_WRLCK, 100); err != nil {
		t.Fatalf("lock @100 via fd2: %v", err)
	}

	// Property 1: closing fd1 must NOT drop fd2's lock at offset 100.
	_ = fd1.Close()

	// Property 2: a third fd write-locking offset 100 must still conflict.
	fd3 := open()
	defer fd3.Close()
	if err = tryOFDRecordLock(fd3.Fd(), unix.F_WRLCK, 100); err == nil {
		t.Fatal("offset 100 acquired after fd1 close: fd2's OFD lock was not preserved")
	}

	// Sanity: a free offset is still lockable, and releasing fd2's lock frees @100.
	if err = tryOFDRecordLock(fd3.Fd(), unix.F_WRLCK, 200); err != nil {
		t.Fatalf("free offset 200 should lock: %v", err)
	}
	if err = tryOFDRecordLock(fd2.Fd(), unix.F_UNLCK, 100); err != nil {
		t.Fatalf("unlock @100 via fd2: %v", err)
	}
	if err = tryOFDRecordLock(fd3.Fd(), unix.F_WRLCK, 100); err != nil {
		t.Fatalf("offset 100 should be free after fd2 unlock: %v", err)
	}
}

// TestFcntlPerFdReadLockIndependent validates the guarantee the vmem
// per-reader-fd model depends on: two readers holding a read lock on the SAME
// byte via SEPARATE fds are independent, so one reader unlocking (and closing)
// does not expose the byte while the other is still reading. A shared fd would
// fail this (see TestFcntlNotRefcountedSameFd logic, proven separately).
func TestFcntlPerFdReadLockIndependent(t *testing.T) {
	f, err := os.CreateTemp(t.TempDir(), "perfd")
	if err != nil {
		t.Fatal(err)
	}
	path := f.Name()
	if err = f.Truncate(64); err != nil {
		t.Fatal(err)
	}
	_ = f.Close()
	open := func() *os.File {
		fd, err := os.OpenFile(path, os.O_RDWR, 0644)
		if err != nil {
			t.Fatal(err)
		}
		return fd
	}

	readerA := open()
	defer readerA.Close()
	readerB := open()
	defer readerB.Close()
	if err = tryOFDRecordLock(readerA.Fd(), unix.F_RDLCK, 0); err == unix.EINVAL {
		t.Skip("kernel lacks OFD locks")
	} else if err != nil {
		t.Fatalf("reader A lock: %v", err)
	}
	if err = tryOFDRecordLock(readerB.Fd(), unix.F_RDLCK, 0); err != nil {
		t.Fatalf("reader B lock: %v", err)
	}

	// Reader A finishes: unlock then close its fd.
	if err = tryOFDRecordLock(readerA.Fd(), unix.F_UNLCK, 0); err != nil {
		t.Fatalf("reader A unlock: %v", err)
	}
	_ = readerA.Close()

	// A writer must STILL be blocked by reader B's independent lock.
	w := open()
	defer w.Close()
	if err = tryOFDRecordLock(w.Fd(), unix.F_WRLCK, 0); err == nil {
		t.Fatal("writer acquired while reader B still holds its own-fd read lock")
	}

	// Once reader B releases, the writer can proceed.
	if err = tryOFDRecordLock(readerB.Fd(), unix.F_UNLCK, 0); err != nil {
		t.Fatalf("reader B unlock: %v", err)
	}
	if err = tryOFDRecordLock(w.Fd(), unix.F_WRLCK, 0); err != nil {
		t.Fatalf("writer should acquire after reader B unlock: %v", err)
	}
}

// A separate process proves that a POSIX lock is still visible to peers.
func TestRecordLockPeer(t *testing.T) {
	path := os.Getenv("VGPU_TEST_RECORD_LOCK_PATH")
	if path == "" {
		return
	}
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	fl := unix.Flock_t{Type: unix.F_WRLCK, Whence: unix.SEEK_SET, Start: 64, Len: 1}
	err = unix.FcntlFlock(f.Fd(), unix.F_SETLK, &fl)
	switch os.Getenv("VGPU_TEST_RECORD_LOCK_MODE") {
	case "probe":
		if err != unix.EAGAIN && err != unix.EACCES {
			t.Fatalf("expected external conflict, got %v", err)
		}
	case "hold":
		if err != nil {
			t.Fatal(err)
		}
		fmt.Println("locked")
		if _, err := bufio.NewReader(os.Stdin).ReadByte(); err == nil {
			t.Fatal("expected pipe EOF")
		}
	case "free":
		if err != nil {
			t.Fatal(err)
		}
	}
}

func recordLockPeer(ctx context.Context, path, mode string) *exec.Cmd {
	cmd := exec.CommandContext(ctx, os.Args[0], "-test.run=^TestRecordLockPeer$")
	cmd.Env = append(os.Environ(), "VGPU_TEST_RECORD_LOCK_PATH="+path, "VGPU_TEST_RECORD_LOCK_MODE="+mode)
	return cmd
}

func testRecordMapping(t *testing.T) (*MmapFile, string) {
	t.Helper()
	path := filepath.Join(t.TempDir(), "mapping")
	if err := os.WriteFile(path, make([]byte, 4096), 0600); err != nil {
		t.Fatal(err)
	}
	m, err := OpenMmap(path, DefaultReadOnlyMmap)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = m.Close() })
	return m, path
}

func forcePOSIXRecordLocks(t *testing.T) {
	t.Helper()
	previous := recordFcntl
	recordFcntl = func(fd uintptr, cmd int, fl *unix.Flock_t) error {
		if cmd == unix.F_OFD_SETLK || cmd == unix.F_OFD_SETLKW {
			return unix.EINVAL
		}
		return unix.FcntlFlock(fd, cmd, fl)
	}
	t.Cleanup(func() { recordFcntl = previous })
}

func TestPOSIXRecordLockTimeoutPreservesPeerExclusion(t *testing.T) {
	forcePOSIXRecordLocks(t)
	m, path := testRecordMapping(t)
	alias := filepath.Join(filepath.Dir(path), "alias")
	if err := os.Link(path, alias); err != nil {
		t.Fatal(err)
	}
	other, err := OpenMmap(alias, DefaultReadOnlyMmap)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = other.Close() })
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	unlock, err := m.LockRecord(ctx, RecordLockTimeout, unix.F_WRLCK, 64)
	if err != nil {
		t.Fatal(err)
	}
	defer unlock()

	if release, err := other.LockRecord(ctx, 5*time.Millisecond, unix.F_WRLCK, 65); !errors.Is(err, ErrRecordLockTimeout) {
		_ = release()
		t.Fatalf("other slot of the same inode must time out in POSIX mode: %v", err)
	}
	if err := other.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := OpenMmap(alias, DefaultReadOnlyMmap); !errors.Is(err, ErrRecordLockTimeout) {
		t.Fatalf("mapping open must time out behind a POSIX holder: %v", err)
	}
	if out, err := recordLockPeer(ctx, alias, "probe").CombinedOutput(); err != nil {
		t.Fatalf("the first lock did not survive the other opens/closes: %v\n%s", err, out)
	}
	if err := unlock(); err != nil {
		t.Fatal(err)
	}
	if out, err := recordLockPeer(ctx, path, "free").CombinedOutput(); err != nil {
		t.Fatalf("the lock was not released: %v\n%s", err, out)
	}
}

func TestRecordRangeAndMappingRelease(t *testing.T) {
	for _, mode := range []string{"native", "forced-POSIX"} {
		t.Run(mode, func(t *testing.T) {
			if mode == "forced-POSIX" {
				forcePOSIXRecordLocks(t)
			}
			_, path := testRecordMapping(t)
			ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
			defer cancel()
			probe := func(mode string) {
				t.Helper()
				if out, err := recordLockPeer(ctx, path, mode).CombinedOutput(); err != nil {
					t.Fatalf("peer %s: %v\n%s", mode, err, out)
				}
			}
			// A lock from byte 32 through EOF includes the peer's byte 64.
			region := RecordRange{Offset: 32}
			if err := WithRecordLock(ctx, path, 0, unix.F_WRLCK, region, func(*os.File) error {
				probe("probe")
				return nil
			}); err != nil {
				t.Fatal(err)
			}
			mapping, err := OpenMmapWithRecordLock(ctx, path, DefaultReadOnlyMmap, 0, region, func(*MmapFile) error {
				probe("probe")
				return nil
			})
			if err != nil {
				t.Fatal(err)
			}
			defer mapping.Close()
			probe("free")
			if _, err := OpenMmapWithRecordLock(ctx, path, DefaultReadOnlyMmap, 0, region, func(*MmapFile) error {
				return unix.EIO
			}); !errors.Is(err, unix.EIO) {
				t.Fatalf("validation error = %v", err)
			}
			probe("free")
		})
	}
}

func TestFcntlRecordLockCompatibility(t *testing.T) {
	_, path := testRecordMapping(t)
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	ctx := context.Background()
	if err := FcntlRecordLock(f.Fd(), unix.F_WRLCK, false, 64); errors.Is(err, unix.EOPNOTSUPP) {
		t.Log("kernel did not provide OFD locks")
	} else if err != nil {
		t.Fatal(err)
	} else {
		checkCtx, cancel := context.WithTimeout(ctx, 5*time.Second)
		defer cancel()
		if out, err := recordLockPeer(checkCtx, path, "probe").CombinedOutput(); err != nil {
			t.Fatalf("native lock: %v\n%s", err, out)
		}
		if err := FcntlRecordLock(f.Fd(), unix.F_UNLCK, false, 64); err != nil {
			t.Fatal(err)
		}
	}
	forcePOSIXRecordLocks(t)
	if err := FcntlRecordLock(f.Fd(), unix.F_WRLCK, true, 64); !errors.Is(err, unix.EOPNOTSUPP) {
		t.Fatalf("caller-owned fd must not silently take a POSIX lock: %v", err)
	}
}

func TestLockFlockBoundAndRelease(t *testing.T) {
	_, path := testRecordMapping(t)
	first, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	second, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer second.Close()
	ctx := context.Background()
	unlock, err := LockFlock(ctx, int(first.Fd()), unix.LOCK_EX, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer unlock()
	if _, err := LockFlock(ctx, int(second.Fd()), unix.LOCK_SH, time.Millisecond); !errors.Is(err, ErrFlockTimeout) {
		t.Fatalf("shared flock acquired before exclusive release: %v", err)
	}
	if err := unlock(); err != nil {
		t.Fatal(err)
	}
	release, err := LockFlock(ctx, int(second.Fd()), unix.LOCK_SH, 0)
	if err != nil {
		t.Fatal(err)
	}
	if err := release(); err != nil {
		t.Fatal(err)
	}
}

func TestGPUDeviceLockMatchesLibraryRange(t *testing.T) {
	dir := t.TempDir()
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
	defer cancel()
	path := filepath.Join(dir, "vgpu_2.lock")
	if err := WithGPUDeviceLock(ctx, dir, 2, 0, func() error {
		info, err := os.Stat(path)
		if err != nil || info.Mode().Perm() != 0666 {
			t.Fatalf("GPU lock file mode: %v, %v", info, err)
		}
		if out, err := recordLockPeer(ctx, path, "probe").CombinedOutput(); err != nil {
			t.Fatalf("whole-file GPU lock: %v\n%s", err, out)
		}
		return WithGPUDeviceLock(ctx, dir, 3, 0, func() error { return nil })
	}); err != nil {
		t.Fatal(err)
	}
	if out, err := recordLockPeer(ctx, path, "free").CombinedOutput(); err != nil {
		t.Fatalf("GPU lock release: %v\n%s", err, out)
	}
}

func TestExternalRecordLockWaitBounded(t *testing.T) {
	m, path := testRecordMapping(t)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	cmd := recordLockPeer(ctx, path, "hold")
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	in, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		_ = in.Close()
		_ = cmd.Wait()
	}()
	if event, err := bufio.NewReader(out).ReadString('\n'); err != nil || event != "locked\n" {
		t.Fatalf("peer did not take its lock: %q, %v", event, err)
	}

	if release, err := m.LockRecord(ctx, 20*time.Millisecond, unix.F_RDLCK, 64); !errors.Is(err, ErrRecordLockTimeout) {
		_ = release()
		t.Fatalf("read lock should time out: %v", err)
	}
	unlock, err := m.LockRecord(ctx, 0, unix.F_RDLCK, 65)
	if err != nil {
		t.Fatalf("uncontended slot should remain available with zero wait: %v", err)
	}
	defer unlock()
	if err := m.Close(); err != nil {
		t.Fatalf("mapping close while external lock is still held: %v", err)
	}
}

func TestMappedRecordLockRefusesPathReplacement(t *testing.T) {
	m, path := testRecordMapping(t)
	if err := os.Rename(path, path+".old"); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, make([]byte, 4096), 0600); err != nil {
		t.Fatal(err)
	}
	unlock, err := m.LockRecord(context.Background(), RecordLockTimeout, unix.F_RDLCK, 0)
	if !errors.Is(err, unix.ESTALE) {
		_ = unlock()
		t.Fatalf("replacement inode must be rejected: %v", err)
	}
}
