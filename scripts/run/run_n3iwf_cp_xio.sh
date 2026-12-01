#!/usr/bin/env bash
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$repo"

# X-IO registers N3IWF-CP as ONVM service/instance 15 and initializes EAL once.
# CP-UP then explicitly reuses that secondary for shared-memory control.
export ONVM_NF_JSON="${ONVM_NF_JSON:-$repo/onvm_nf_configs/}"
export ONVMPOLLER_IPID_YAML="${ONVMPOLLER_IPID_YAML:-$repo/onvm_nf_configs/ipid.yaml}"
export ONVMPOLLER_NFIP_YAML="${ONVMPOLLER_NFIP_YAML:-$repo/onvm_nf_configs/NFip.yaml}"
export ONVMPOLLER_IPID_TXT="${ONVMPOLLER_IPID_TXT:-$repo/onvm_nf_configs/ipid.txt}"
export ONVMPOLLER_ENABLE=1
export NF_NAME=n3iwf
exec "$repo/bin/n3iwf" "$@"
