#!/usr/bin/env python3
"""Analytical performance and sequence-space models for Experiments 1, 2, 3, and 5."""

import math
from typing import Dict, Tuple

# Baseline configuration constants (BLG 337E Project 1 Section 3.1)
FILE_SIZE_BYTES = 262144          # 256 KiB exact test payload
MAX_PAYLOAD_BYTES = 1024          # Payload per full DATA packet
HEADER_BYTES = 11                 # Packed binary header: type(1) + seq(4) + len(2) + crc32(4)
DATA_PACKET_BYTES = HEADER_BYTES + MAX_PAYLOAD_BYTES  # L_data = 1035 B
ACK_PACKET_BYTES = HEADER_BYTES                       # L_ack  = 11 B
NUM_DATA_PACKETS = (FILE_SIZE_BYTES + MAX_PAYLOAD_BYTES - 1) // MAX_PAYLOAD_BYTES  # N = 256

BASELINE_LINK_RATE_BPS = 1_000_000.0  # 1 Mbit/s per direction
BASELINE_PROP_DELAY_MS = 20.0         # 20 ms per direction
BASELINE_WINDOW = 16                  # W = 16 for GBN and SR
BASELINE_K = 7                        # k = 7 bits (seq space = 128)


def serialization_times_s(
    link_rate_bps: float = BASELINE_LINK_RATE_BPS,
    payload_bytes: int = MAX_PAYLOAD_BYTES,
) -> Tuple[float, float]:
    """Return (T_tx_data_s, T_tx_ack_s) for L_data and L_ack at rate R."""
    t_data = (8.0 * (HEADER_BYTES + payload_bytes)) / link_rate_bps
    t_ack = (8.0 * ACK_PACKET_BYTES) / link_rate_bps
    return t_data, t_ack


def base_rtt_s(
    prop_delay_ms: float = BASELINE_PROP_DELAY_MS,
    link_rate_bps: float = BASELINE_LINK_RATE_BPS,
    payload_bytes: int = MAX_PAYLOAD_BYTES,
) -> float:
    """Unloaded single-packet round-trip time RTT_0 = T_data + 2*d_prop + T_ack."""
    t_data, t_ack = serialization_times_s(link_rate_bps, payload_bytes)
    d_s = prop_delay_ms / 1000.0
    return t_data + 2.0 * d_s + t_ack


def ideal_asymptotic_utilization(
    window: int,
    prop_delay_ms: float = BASELINE_PROP_DELAY_MS,
    link_rate_bps: float = BASELINE_LINK_RATE_BPS,
) -> float:
    """Steady-state (infinite-file) link utilization U_inf = min(1, W * T_data / RTT_0)."""
    t_data, _ = serialization_times_s(link_rate_bps)
    rtt0 = base_rtt_s(prop_delay_ms, link_rate_bps)
    return min(1.0, (window * t_data) / rtt0)


def ideal_finite_completion_time_s(
    window: int,
    prop_delay_ms: float = BASELINE_PROP_DELAY_MS,
    link_rate_bps: float = BASELINE_LINK_RATE_BPS,
    num_packets: int = NUM_DATA_PACKETS,
) -> float:
    """Exact zero-loss completion time from first SEND_DATA to last DATA ACK_RECV for N packets."""
    t_data, _ = serialization_times_s(link_rate_bps)
    rtt0 = base_rtt_s(prop_delay_ms, link_rate_bps)
    if window * t_data >= rtt0:
        # Pipe remains continuously busy; completion occurs RTT_0 after the N-th packet starts.
        return (num_packets - 1) * t_data + rtt0
    # Window-limited: N - 1 = q * W + r rounds of period RTT_0 plus r * T_data offset in final round.
    q, r = divmod(num_packets - 1, window)
    return (q + 1) * rtt0 + r * t_data


def ideal_finite_utilization(
    window: int,
    prop_delay_ms: float = BASELINE_PROP_DELAY_MS,
    link_rate_bps: float = BASELINE_LINK_RATE_BPS,
    num_packets: int = NUM_DATA_PACKETS,
) -> float:
    """Exact finite-transfer link utilization matching metrics.py: (N * T_data) / T_comp."""
    t_data, _ = serialization_times_s(link_rate_bps)
    t_comp = ideal_finite_completion_time_s(window, prop_delay_ms, link_rate_bps, num_packets)
    return (num_packets * t_data) / t_comp


def ideal_finite_goodput_kbps(
    window: int,
    prop_delay_ms: float = BASELINE_PROP_DELAY_MS,
    link_rate_bps: float = BASELINE_LINK_RATE_BPS,
    file_size_bytes: int = FILE_SIZE_BYTES,
    num_packets: int = NUM_DATA_PACKETS,
) -> float:
    """Exact finite-transfer goodput in kbit/s matching metrics.py: (8 * file_size) / T_comp."""
    t_comp = ideal_finite_completion_time_s(window, prop_delay_ms, link_rate_bps, num_packets)
    return (8.0 * file_size_bytes) / (1000.0 * t_comp)


# --- Hooks used directly by plots.py ---

def exp1_utilization(window: int, num_packets: int = NUM_DATA_PACKETS) -> float:
    """Experiment 1 ideal-network link utilization for window size W."""
    return ideal_finite_utilization(
        window=int(window),
        prop_delay_ms=BASELINE_PROP_DELAY_MS,
        link_rate_bps=BASELINE_LINK_RATE_BPS,
        num_packets=num_packets,
    )


def exp1_goodput_kbps(window: int, num_packets: int = NUM_DATA_PACKETS) -> float:
    """Experiment 1 ideal-network goodput (kbit/s) for window size W."""
    file_bytes = num_packets * MAX_PAYLOAD_BYTES
    return ideal_finite_goodput_kbps(
        window=int(window),
        prop_delay_ms=BASELINE_PROP_DELAY_MS,
        link_rate_bps=BASELINE_LINK_RATE_BPS,
        file_size_bytes=file_bytes,
        num_packets=num_packets,
    )


def exp2_retrans_overhead(protocol: str, loss_prob: float, window: int = BASELINE_WINDOW) -> float:
    """Experiment 2 theoretical retransmission overhead (retrans_bytes / total_bytes).

    - SW and SR retransmit only lost packets: E[tx] = 1/(1-p) => overhead = p.
    - GBN with full window W retransmits all W in-flight packets per loss event:
      E[tx] = (1 + (W - 1)p)/(1 - p) => overhead = (W * p) / (1 + (W - 1) * p).
    """
    p = float(loss_prob)
    if p <= 0.0:
        return 0.0
    proto = protocol.upper()
    if proto in ("GO_BACK_N", "GBN"):
        w = int(window)
        return (w * p) / (1.0 + (w - 1) * p)
    return p


def exp3_window_to_fill_pipe(prop_delay_ms: float, link_rate_bps: float = BASELINE_LINK_RATE_BPS) -> float:
    """Continuous bandwidth-delay window W* = RTT_0 / T_data needed to reach 100% steady-state utilization."""
    t_data, _ = serialization_times_s(link_rate_bps)
    return base_rtt_s(prop_delay_ms, link_rate_bps) / t_data


def exp3_utilization(
    protocol: str,
    window: int,
    prop_delay_ms: float,
    num_packets: int = NUM_DATA_PACKETS,
) -> float:
    """Experiment 3 link utilization at one-way propagation delay d (ms)."""
    w = 1 if protocol.upper() in ("STOP_AND_WAIT", "SW") else int(window)
    return ideal_finite_utilization(
        window=w,
        prop_delay_ms=float(prop_delay_ms),
        link_rate_bps=BASELINE_LINK_RATE_BPS,
        num_packets=num_packets,
    )


def exp3_goodput_kbps(
    protocol: str,
    window: int,
    prop_delay_ms: float,
    num_packets: int = NUM_DATA_PACKETS,
) -> float:
    """Experiment 3 goodput (kbit/s) at one-way propagation delay d (ms)."""
    w = 1 if protocol.upper() in ("STOP_AND_WAIT", "SW") else int(window)
    file_bytes = num_packets * MAX_PAYLOAD_BYTES
    return ideal_finite_goodput_kbps(
        window=w,
        prop_delay_ms=float(prop_delay_ms),
        link_rate_bps=BASELINE_LINK_RATE_BPS,
        file_size_bytes=file_bytes,
        num_packets=num_packets,
    )


def exp5_max_window(protocol: str, k_bits: int) -> int:
    """Experiment 5 largest safe send window W_max for sequence space 2^k."""
    k = int(k_bits)
    proto = protocol.upper()
    if proto in ("GO_BACK_N", "GBN"):
        return (1 << k) - 1
    if proto in ("SELECTIVE", "SR", "SELECTIVE_REPEAT"):
        return 1 << (k - 1)
    return 1


def print_summary() -> None:
    t_data, t_ack = serialization_times_s()
    rtt0 = base_rtt_s()
    print("=== Theoretical Model Summary (256 KiB Baseline) ===")
    print(f"T_data = {t_data * 1000:.3f} ms, T_ack = {t_ack * 1000:.3f} ms, RTT_0(20 ms) = {rtt0 * 1000:.3f} ms\n")

    print("--- Experiment 1: Ideal Network (d = 20 ms, R = 1 Mbit/s, N = 256) ---")
    print(f"{'W':>4} | {'U_inf (%)':>10} | {'U_256 (%)':>10} | {'T_comp (s)':>10} | {'Goodput (kbps)':>14}")
    print("-" * 60)
    for w in (1, 2, 4, 8, 16, 32):
        u_inf = ideal_asymptotic_utilization(w) * 100.0
        u_fin = exp1_utilization(w) * 100.0
        t_c = ideal_finite_completion_time_s(w)
        gp = exp1_goodput_kbps(w)
        print(f"{w:>4} | {u_inf:>10.2f} | {u_fin:>10.2f} | {t_c:>10.4f} | {gp:>14.2f}")

    print("\n--- Experiment 2: Retransmission Overhead (%) vs Loss p (W = 16) ---")
    print(f"{'Loss (%)':>8} | {'SW (%)':>10} | {'SR (%)':>10} | {'GBN W=16 (%)':>14}")
    print("-" * 50)
    for pct in (0, 5, 10):
        p = pct / 100.0
        print(
            f"{pct:>8} | {exp2_retrans_overhead('SW', p) * 100:>10.2f} | "
            f"{exp2_retrans_overhead('SR', p) * 100:>10.2f} | "
            f"{exp2_retrans_overhead('GBN', p, 16) * 100:>14.2f}"
        )

    print("\n--- Experiment 3: Propagation Delay & Pipe-Filling Window W* ---")
    print(f"{'Delay (ms)':>10} | {'RTT_0 (ms)':>10} | {'W* (ceil)':>12} | {'SW U_256%':>10} | {'SR16 U_256%':>11} | {'SR64 U_256%':>11}")
    print("-" * 76)
    for d in (20, 50, 100, 200):
        w_star = exp3_window_to_fill_pipe(d)
        print(
            f"{d:>10} | {base_rtt_s(d) * 1000:>10.2f} | "
            f"{w_star:>6.2f} ({math.ceil(w_star):>2}) | "
            f"{exp3_utilization('SW', 1, d) * 100:>10.2f} | "
            f"{exp3_utilization('SR', 16, d) * 100:>11.2f} | "
            f"{exp3_utilization('SR', 64, d) * 100:>11.2f}"
        )

    print("\n--- Experiment 5: Sequence-Number Space Limits ---")
    for k in (3, 4, 7):
        print(f"k = {k} (2^k = {1 << k:>3}): GBN W_max = {exp5_max_window('GBN', k):>3}, SR W_max = {exp5_max_window('SR', k):>3}")


if __name__ == "__main__":
    print_summary()
