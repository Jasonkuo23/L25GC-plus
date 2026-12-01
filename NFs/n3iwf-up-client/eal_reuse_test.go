package n3iwfup

import (
	"errors"
	"os"
	"syscall"
	"testing"
)

func TestReuseEALRequiresAnExistingSecondary(t *testing.T) {
	if os.Getenv("N3DP_INTEGRATION_EAL_ARGS") != "" {
		t.Skip("the multiprocess runner supplies a real secondary")
	}
	if err := prepareEAL(Options{ReuseEAL: true}); !errors.Is(err, syscall.ENODEV) {
		t.Fatalf("reused missing DPDK secondary: %v", err)
	}
}
