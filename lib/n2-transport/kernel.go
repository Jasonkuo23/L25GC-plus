package n2transport

import (
	"fmt"
	"io"
	"net"
	"sync"
	"syscall"
)

// KernelConn shares the SHM path's NGAP classifier and ordered stream policy.
// The caller supplies SCTPWrite from its pinned SCTP library version.
type KernelConn struct {
	net.Conn
	mu       sync.Mutex
	classify func([]byte) (bool, error)
	send     func([]byte, uint16) (int, error)
}

func NewKernelConn(conn net.Conn, classify func([]byte) (bool, error), send func([]byte, uint16) (int, error)) *KernelConn {
	return &KernelConn{Conn: conn, classify: classify, send: send}
}

func (c *KernelConn) Write(b []byte) (int, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if len(b) == 0 || len(b) > MaxPDU {
		return 0, syscall.EMSGSIZE
	}
	ue, err := c.classify(b)
	if err != nil {
		return 0, err
	}
	var stream uint16
	if ue {
		stream = 1
	}
	start := MonotonicNS()
	n, err := c.send(b, stream)
	end := MonotonicNS()
	if err == nil && n != len(b) {
		err = io.ErrShortWrite
	}
	RecordN2("n2_tx", b, stream, start, end, err)
	return n, err
}

func ValidateKernelReceive(classify func([]byte) (bool, error), b []byte, ppid uint32, stream uint16, end uint64) error {
	if ppid != 60 {
		return fmt.Errorf("N2 PPID must be 60, got %d", ppid)
	}
	ue, err := classify(b)
	if err != nil {
		return err
	}
	var expected uint16
	if ue {
		expected = 1
	}
	if stream != expected {
		return fmt.Errorf("invalid N2 stream: got %d expected %d", stream, expected)
	}
	RecordN2("n2_rx", b, stream, 0, end, nil)
	return nil
}
