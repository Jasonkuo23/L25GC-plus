# N2 SCTP over the X-IO packet-I/O layer

`n2Transport: sctp-shm` carries native SCTP/IPv4 packets through X-IO's ONVM
NF runtime. It uses usrsctp and preserves the NGAP read/write adapter.
Deployments using kernel SCTP select `n2Transport: sctp` explicitly.

## Packet path

```text
N3IWF-CP NGAP → usrsctp → X-IO SCTP packet API
    → ONVM CP mbuf pool / NF TX ring → ONVM manager → AMF NF RX ring
    → X-IO SCTP dispatcher → usrsctp → AMF NGAP
```

The reverse direction uses the same path. X-IO encapsulates the intact native
IPv4 packet in its internal Ethernet frame and addresses the peer's ONVM
service ID. It does not wrap SCTP in TCP/UDP or send it to a physical NIC.
Existing X-IO TCP/UDP dispatch remains unchanged.

The N2 memzone tracks the two endpoints' ownership, readiness and epoch.
Both peers use the same memzone name and exchange packets through the
X-IO/ONVM NF queues.

This is an extension of X-IO's packet layer, not a claim that the original
X-IO socket implementation provided SCTP. Inter-NF delivery moves ONVM mbuf
pointers, but stack/mbuf conversion and the bounded local receive queue still
copy packet bytes. It is not end-to-end zero-copy N2.

## Configuration and startup

The default `config/amfcfg.yaml` and `config/n3iwfcfg.yaml` use X-IO for N2.
For other deployments, see the snippets in `config/n2-xio.example.yaml`.
Set `peerServiceID` on each endpoint to the other endpoint's ONVM service ID.
`link` may be omitted or set to `xio`. Migrate a configuration using
`link: direct` by changing it to `xio` and adding `peerServiceID`.

- AMF's peer is ONVM service **15** (N3IWF-CP).
- N3IWF-CP's peer is ONVM service **11** (AMF).
- Both processes must use the same ONVM primary/memory domain. Start the
  manager, UPF/N3IWF-UP as usual, then the X-IO-enabled AMF, then N3IWF-CP.
- The AMF already uses X-IO when started with the normal L25GC+ CP launch
  environment. Its `ONVM_NF_JSON`, IPID and NFIP environment variables must
  point to the matching configuration directory.
- Start N3IWF-CP with `sudo -E scripts/run/run_n3iwf_cp_xio.sh -c <n3iwf-config.yaml>`
  under the same privileges/environment used for other ONVM NFs. The script
  registers CP as service/instance 15 using `onvm_nf_configs/n3iwf.json`.
  Core 15 and the service/instance must be available in that deployment.
- X-IO initializes CP's DPDK secondary once; the CP-UP client explicitly reuses
  it for shared-memory control. In this mode the X-IO NF JSON
  owns EAL options; CP-UP `n3iwfUpEalArgs` does not initialize EAL again.

`sctp-shm` requires an initialized X-IO NF runtime and supports one association
per NF process. Recovery after endpoint loss requires restarting both endpoints.

The N2 memzone ABI is version 4. When upgrading both endpoints, start them
in a fresh ONVM domain or configure a new, matching N2 memzone name.

## Build and isolated checks

Build both endpoints with the ordinary `make amf n3iwf` targets. They now track
the X-IO C/Go/header files as dependencies. Build outputs must not replace
running deployments until the usual controlled restart.

The packet adapter has an isolated C test that uses real DPDK mbufs and stubs
only the ONVM TX submission boundary; it never attaches to the live manager:

```bash
gcc -O2 -std=c11 -Wall -Wextra -Werror \
  NFs/xio/packetio.c NFs/xio/tests/packetio_test.c \
  -I NFs/onvm-upf/onvm/onvm_nflib -I NFs/onvm-upf/onvm/lib \
  $(pkg-config --cflags --libs libdpdk) -pthread \
  -o /tmp/xio-packetio-test
/tmp/xio-packetio-test
```

It checks SCTP packet contents and TONF service routing, peer filtering,
TCP/UDP fall-through, queue overflow, FIFO delivery, reopening, and mbuf
ownership on success and TX failure. A second isolated test connects the real
usrsctp stack to this adapter and verifies a CRC-valid INIT produces an
INIT-ACK submitted to the peer ONVM service, without direct packet rings:

```bash
gcc -O2 -std=c11 -Wall -Wextra -Werror \
  NFs/xio/packetio.c lib/n2-transport/bridge.c NFs/xio/tests/n2_sctp_test.c \
  -I NFs/onvm-upf/onvm/onvm_nflib -I NFs/onvm-upf/onvm/lib \
  -I build/n2-usrsctp/install/include build/n2-usrsctp/install/lib/libusrsctp.a \
  $(pkg-config --cflags --libs libdpdk) -pthread \
  -o /tmp/n2-xio-sctp-test
/tmp/n2-xio-sctp-test
```

N2 Go tests also check configuration and rejection when X-IO is unavailable.
The earlier EAL-only Direct integration fixture has been retired. The
AMF and N3IWF NGAP classifier tests still use the shared NGAP vectors.
The CP-UP reuse test rejects a missing secondary. These tests do not establish live
AMF/N3IWF interoperability or performance; that requires a separate end-to-end
run with both endpoints using this backend.

## Paper wording

After enabling and verifying this backend in the evaluated deployment:

> Its N2 interface to the co-located AMF uses userspace SCTP over an SCTP
> packet-I/O extension to the shared-memory X-IO layer, bypassing kernel
> SCTP/IP processing.

Previously archived `sctp-shm` measurements used direct rings. They do not
become X-IO measurements by rebuilding the software; do not attribute them to
the new backend or assume it improves latency without measurement.
