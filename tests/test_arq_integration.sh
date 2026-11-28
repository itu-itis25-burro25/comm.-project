#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
RUN_ONE="$REPO_ROOT/scripts/run_one.sh"
METRICS="$REPO_ROOT/scripts/analysis/metrics.py"
INPUT="$REPO_ROOT/data/testfile_16k.bin"
RUN_ROOT="$(mktemp -d /tmp/comm-arq-check.XXXXXX)"
trap 'rm -rf "$RUN_ROOT"' EXIT

CHECKS=0

run_case() {
    local name="$1"
    local protocol="$2"
    local window="$3"
    local k_bits="$4"
    local scenario="$5"
    local seed="$6"
    local expected_match="$7"
    local run_dir="$RUN_ROOT/$name"
    local allow_args=()
    local rc=0
    local linger=0.2

    # Give the receiver its documented post-FIN window to re-ACK packets whose
    # ACKs were lost, including packets still on the sender's initial RTO.
    if [[ "$scenario" == "exp4_ackloss5.scn" ]]; then
        linger=1.5
    fi

    if [[ "$expected_match" == "false" ]]; then
        allow_args+=(--allow-hash-mismatch)
    fi

    if "$RUN_ONE" \
        --protocol "$protocol" \
        --window "$window" \
        --k "$k_bits" \
        --scenario "$REPO_ROOT/scenarios/$scenario" \
        --seed "$seed" \
        --input "$INPUT" \
        --run-dir "$run_dir" \
        --min-rto 0.05 \
        --max-rto 2.0 \
        --max-retries 8 \
        --linger "$linger" \
        --timeout 3 \
        "${allow_args[@]}" >/dev/null; then
        rc=0
    else
        rc=$?
    fi

    local actual_match
    actual_match="$(python3 -c 'import json,sys; print("true" if json.load(open(sys.argv[1])).get("match") else "false")' "$run_dir/sha256.json")"
    if [[ "$actual_match" != "$expected_match" ]]; then
        echo "FAIL $name: expected sha256_match=$expected_match, got $actual_match" >&2
        return 1
    fi
    if [[ "$expected_match" == "true" && $rc -ne 0 ]]; then
        echo "FAIL $name: run_one.sh exited with status $rc" >&2
        return 1
    fi

    python3 "$METRICS" "$run_dir" >/dev/null
    python3 - "$run_dir/metrics.json" <<'PYEOF'
import json, sys
metrics = json.load(open(sys.argv[1]))
util = metrics.get("link_utilization")
if util is not None and not (0.0 <= util <= 1.01):
    raise SystemExit(f"link utilization outside [0, 1.01]: {util}")
PYEOF

    CHECKS=$((CHECKS + 1))
    echo "PASS $name (sha256_match=$actual_match)"
}

# Ideal-network transfers for all three protocols.
run_case baseline_sw SW 1 7 baseline.scn 4201 true
run_case baseline_gbn GBN 8 7 baseline.scn 4202 true
run_case baseline_sr SR 8 7 baseline.scn 4203 true

# Experiment 2: 5% data loss for each protocol.
run_case loss5_sw SW 1 7 exp2_loss5.scn 202 true
run_case loss5_gbn GBN 16 7 exp2_loss5.scn 202 true
run_case loss5_sr SR 16 7 exp2_loss5.scn 202 true

# Experiment 3: long RTT for Stop-and-Wait and a large SR window.
run_case delay200_sw SW 1 7 exp3_delay200.scn 303 true
run_case delay200_sr_w64 SR 64 7 exp3_delay200.scn 303 true

# Experiment 4: each impairment for all three protocols.
for scenario in corrupt5 reorder5 duplicate5 ackloss5; do
    run_case "${scenario}_sw" SW 1 7 "exp4_${scenario}.scn" 404 true
    run_case "${scenario}_gbn" GBN 16 7 "exp4_${scenario}.scn" 404 true
    run_case "${scenario}_sr" SR 16 7 "exp4_${scenario}.scn" 404 true
done

# Experiment 5: verify both sides of the sequence-space limits at k=3 and k=4.
run_case gbn_k3_limit GBN 7 3 exp5_gbn_k3.scn 505 true
run_case gbn_k3_over GBN 8 3 exp5_gbn_k3.scn 505 false
run_case gbn_k4_limit GBN 15 4 exp5_gbn_k4.scn 505 true
run_case gbn_k4_over GBN 16 4 exp5_gbn_k4.scn 505 false
run_case sr_k3_limit SR 4 3 exp5_sr_k3.scn 505 true
run_case sr_k3_over SR 5 3 exp5_sr_k3.scn 505 false
run_case sr_k4_limit SR 8 4 exp5_sr_k4.scn 505 true
run_case sr_k4_over SR 9 4 exp5_sr_k4.scn 505 false

echo "ARQ integration checks passed: $CHECKS"
