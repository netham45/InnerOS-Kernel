// exec_go: snap-exec in miniature.  A Go program (many OS threads, async-preemption SIGURG traffic) execs a #! script from whichever thread the
// scheduler picked, like snap-exec's syscall.Exec of the snap hook, optionally after unshare(CLONE_NEWNS) and a seccomp allow-all filter.
// usage: exec_go [ROUNDS] [FLAGS]   FLAGS bitmask: 1 unshare(CLONE_NEWNS) first, 2 seccomp allow-all filter, 4 spin goroutines (SIGURG preemption)
// The parent (no argument "child") runs `ROUNDS` children through os/exec (clone(CLONE_VFORK|CLONE_VM)+execve) and prints one JSON line.
package main

import (
	"fmt"
	"os"
	"os/exec"
	"runtime"
	"strconv"
	"syscall"
	"time"
	"unsafe"
)

type sockFilter struct {
	code uint16
	jt   uint8
	jf   uint8
	k    uint32
}
type sockFprog struct {
	len    uint16
	filter *sockFilter
}

func child(flags int) {
	script := os.Getenv("EXEC_GO_SCRIPT")
	for i := 0; i < 16; i++ {
		go func() {
			for flags&4 != 0 {
				x := 0
				for j := 0; j < 1000000; j++ {
					x += j
				}
				_ = x
			}
			select {}
		}()
	}
	time.Sleep(30 * time.Millisecond)
	if flags&1 != 0 {
		runtime.LockOSThread()
		if err := syscall.Unshare(syscall.CLONE_NEWNS); err != nil {
			fmt.Println("unshare:", err)
			os.Exit(5)
		}
	}
	if flags&2 != 0 {
		runtime.LockOSThread()
		if _, _, e := syscall.RawSyscall(syscall.SYS_PRCTL, 38, 1, 0); e != 0 { // PR_SET_NO_NEW_PRIVS
			os.Exit(6)
		}
		f := []sockFilter{{code: 0x06, k: 0x7fff0000}} // BPF_RET|BPF_K, SECCOMP_RET_ALLOW
		p := sockFprog{len: 1, filter: &f[0]}
		if _, _, e := syscall.RawSyscall(syscall.SYS_PRCTL, 22, 2, uintptr(unsafe.Pointer(&p))); e != 0 {
			os.Exit(7)
		}
	}
	err := syscall.Exec(script, []string{script}, os.Environ())
	fmt.Println("exec:", err)
	os.Exit(4)
}

func main() {
	if len(os.Args) > 2 && os.Args[1] == "child" {
		fl, _ := strconv.Atoi(os.Args[2])
		child(fl)
	}
	rounds, flags := 10, 5
	if len(os.Args) > 1 {
		rounds, _ = strconv.Atoi(os.Args[1])
	}
	if len(os.Args) > 2 {
		flags, _ = strconv.Atoi(os.Args[2])
	}
	dir := os.Getenv("TMPDIR")
	if dir == "" {
		dir = "/mnt"
	}
	script := dir + "/exec_go_hook.sh"
	if err := os.WriteFile(script, []byte("#!/bin/sh\necho EXEC_GO_OK\n"), 0o755); err != nil {
		fmt.Println("script:", err)
		os.Exit(2)
	}
	ok, bad := 0, 0
	for i := 0; i < rounds; i++ {
		c := exec.Command(os.Args[0], "child", strconv.Itoa(flags))
		c.Env = append(os.Environ(), "EXEC_GO_SCRIPT="+script)
		done := make(chan []byte, 1)
		go func() { out, _ := c.CombinedOutput(); done <- out }()
		select {
		case out := <-done:
			if string(out) == "EXEC_GO_OK\n" {
				ok++
			} else {
				bad++
				fmt.Printf("round %d output %q\n", i, out)
			}
		case <-time.After(20 * time.Second):
			bad++
			fmt.Printf("round %d TIMEOUT\n", i)
			c.Process.Kill()
		}
	}
	fmt.Printf("{\"fixture\":\"exec_go\",\"rounds\":%d,\"flags\":%d,\"ok\":%d,\"bad\":%d}\n", rounds, flags, ok, bad)
	if bad != 0 {
		os.Exit(1)
	}
}
