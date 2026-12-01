package n2transport

// Bounded in-memory instrumentation. Only SIGUSR1 triggers disk I/O; the
// experiment sends it after UE measurement, before shutting down the NFs.
import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"os/signal"
	"path/filepath"
	"sync"
	"syscall"
	"unsafe"
)

type TraceEvent struct {
	Kind        string `json:"kind"`
	Start       uint64 `json:"start_ns,omitempty"`
	End         uint64 `json:"end_ns"`
	Elapsed     int64  `json:"elapsed_ns,omitempty"`
	Digest      string `json:"sha256,omitempty"`
	Length      int    `json:"length,omitempty"`
	Stream      uint16 `json:"stream"`
	MessageType uint16 `json:"message_type,omitempty"`
	Generation  uint64 `json:"generation,omitempty"`
	Error       string `json:"error,omitempty"`
}

var trace struct {
	sync.Mutex
	path    string
	events  []TraceEvent
	dropped uint64
}

// MonotonicNS is the host-wide Linux CLOCK_MONOTONIC, shared across processes.
func MonotonicNS() uint64 {
	var ts syscall.Timespec
	_, _, err := syscall.Syscall(syscall.SYS_CLOCK_GETTIME, 1, uintptr(unsafe.Pointer(&ts)), 0)
	if err != 0 {
		panic(err)
	}
	return uint64(ts.Sec)*1000000000 + uint64(ts.Nsec)
}

func InitTrace() error {
	trace.Lock()
	defer trace.Unlock()
	path := os.Getenv("L25GC_CONTROL_TRACE")
	if path == "" {
		return nil
	}
	if trace.path != "" {
		if path != trace.path {
			return fmt.Errorf("control trace already initialized")
		}
		return nil
	}
	if !filepath.IsAbs(path) {
		return fmt.Errorf("control trace path must be absolute")
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		return fmt.Errorf("trace output must not already exist: %s", path)
	}
	trace.path, trace.events = path, make([]TraceEvent, 0, 8192)
	ch := make(chan os.Signal, 1)
	signal.Notify(ch, syscall.SIGUSR1)
	go func() {
		for range ch {
			if err := FlushTrace(); err != nil {
				fmt.Fprintln(os.Stderr, "control trace flush:", err)
			}
		}
	}()
	return nil
}

func appendTrace(e TraceEvent) {
	trace.Lock()
	defer trace.Unlock()
	if trace.path == "" {
		return
	}
	if len(trace.events) == cap(trace.events) {
		trace.dropped++
		return
	}
	trace.events = append(trace.events, e)
}

func RecordN2(kind string, pdu []byte, stream uint16, start, end uint64, err error) {
	trace.Lock()
	enabled := trace.path != ""
	trace.Unlock()
	if !enabled {
		return
	}
	digest := sha256.Sum256(pdu)
	e := TraceEvent{Kind: kind, Start: start, End: end, Digest: hex.EncodeToString(digest[:]), Length: len(pdu), Stream: stream}
	if err != nil {
		e.Error = err.Error()
	}
	appendTrace(e)
}

func RecordControl(kind uint16, generation uint64, elapsed int64, err error) {
	e := TraceEvent{Kind: "cp_up", End: MonotonicNS(), Elapsed: elapsed, MessageType: kind, Generation: generation}
	if err != nil {
		e.Error = err.Error()
	}
	appendTrace(e)
}

func FlushTrace() error {
	trace.Lock()
	path := trace.path
	data := struct {
		Clock   string       `json:"clock"`
		PID     int          `json:"pid"`
		Dropped uint64       `json:"dropped"`
		Events  []TraceEvent `json:"events"`
	}{"Linux CLOCK_MONOTONIC nanoseconds", os.Getpid(), trace.dropped, append([]TraceEvent(nil), trace.events...)}
	trace.Unlock()
	if path == "" {
		return nil
	}
	b, err := json.MarshalIndent(data, "", "  ")
	if err != nil {
		return err
	}
	if err = os.WriteFile(path+".tmp", append(b, '\n'), 0600); err != nil {
		return err
	}
	return os.Rename(path+".tmp", path)
}
