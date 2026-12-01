package n2transport

import (
	"errors"
	"syscall"
	"testing"
)

func TestConfigValidation(t *testing.T) {
	valid := Config{Name: "N2_TEST", PeerServiceID: 11,
		LocalIPs: []string{"192.0.2.1"}, PeerIPs: []string{"192.0.2.2"}, Port: 38412}
	if err := valid.Validate(); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"", "bad\x00name", "bad\rname", "bad/name", "abcdefghijklmnopq"} {
		cfg := valid
		cfg.Name = name
		if cfg.Validate() == nil {
			t.Errorf("accepted name %q", name)
		}
	}
	for _, ip := range []string{"0.0.0.0", "::1", "224.0.0.1", "192.0.2.1", "bad"} {
		cfg := valid
		cfg.PeerIPs = []string{ip}
		if cfg.Validate() == nil {
			t.Errorf("accepted %s", ip)
		}
	}
}

func TestXIOConfigValidation(t *testing.T) {
	cfg := Config{Name: "N2_XIO", Link: "xio", PeerServiceID: 11,
		LocalIPs: []string{"192.0.2.1"}, PeerIPs: []string{"192.0.2.2"}, Port: 38412}
	if err := cfg.Validate(); err != nil {
		t.Fatal(err)
	}
	for _, link := range []string{"", "xio"} {
		for _, id := range []uint16{0, 32, 65535} {
			invalid := cfg
			invalid.Link = link
			invalid.PeerServiceID = id
			if invalid.Validate() == nil {
				t.Errorf("accepted X-IO service %d with link %q", id, link)
			}
		}
	}
	for _, link := range []string{"direct", "unknown"} {
		cfg.Link = link
		if cfg.Validate() == nil {
			t.Errorf("accepted unsupported N2 link %q", link)
		}
	}
}

func TestXIOUnavailableDoesNotFallback(t *testing.T) {
	cfg := Config{Name: "N2_XIO", PeerServiceID: 11,
		LocalIPs: []string{"192.0.2.1"}, PeerIPs: []string{"192.0.2.2"}, Port: 38412,
		Classify: func([]byte) (bool, error) { return false, nil }}
	ep, err := Open(cfg, true)
	if err == nil {
		ep.Close()
		t.Fatal("X-IO endpoint opened without a linked/initialized X-IO runtime")
	}
	if !errors.Is(err, syscall.ENOTSUP) && !errors.Is(err, syscall.ENODEV) {
		t.Fatalf("expected X-IO unavailable error, got %v", err)
	}
}
func TestUEAssociated(t *testing.T) {
	type identity struct{ Value int64 }
	type value struct {
		AMFUENGAPID *identity
		RANUENGAPID *identity
		NASPDU      []byte
	}
	type ie struct{ Value value }
	type pdu struct{ List []ie }
	if UEAssociated(pdu{[]ie{{value{NASPDU: []byte{1, 2, 3}}}}}) {
		t.Fatal("NAS bytes are not an identity")
	}
	if !UEAssociated(pdu{[]ie{{value{RANUENGAPID: &identity{0}}}}}) {
		t.Fatal("UE ID zero is valid")
	}
}
