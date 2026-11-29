# BLG 337E — Project 1 Technical Report: Reliable Data Transfer over UDP

**Course:** BLG 337E — Principles of Computer Communications (Istanbul Technical University)  
**Team Members:** Abdulvahab Burro (`150250042`) & Ahmet Yasir Göktepe (`150220036`)

---

## 1. System Overview & Baseline Configuration

### 1.1 System Architecture

Our implementation realizes a reliable, unidirectional file transfer system over UDP sockets on Linux (`POSIX` C11, standard C library + `-lm` only) decomposed into three isolated processes communicating exclusively over `127.0.0.1`:

1. **`bin/sender` (`sender_folder/`):** Segments the input binary file into fixed-maximum-payload chunks, prepends an 11-byte packed binary header protected by a custom IEEE 802.3 CRC-32 (`common_folder/crc32.c`), executes the selected ARQ state machine (**Stop-and-Wait**, **Go-Back-N**, or **Selective Repeat**) over sequence space $\mathbb{Z}_{2^k}$ ($3 \le k \le 8$), adapts its retransmission timeout (RTO) via RFC 6298 + Karn's rule (`common_folder/utilities.c`), and logs microsecond-resolution events (`CLOCK_MONOTONIC`) to `sender.csv`.
2. **`bin/emulator` (`emulator_folder/`):** Full-duplex user-space impairment relay driven by a `pselect()` event loop and a binary min-heap delivery scheduler (`event_queue.c`). Each direction (`S2R`: port `5000 -> 7000`, `R2S`: port `8000 -> sender ephemeral port`) maintains its own serialization link rate $R$ ($L/R$ seconds per $L$-byte UDP payload), 128-packet FIFO tail-drop queue, propagation delay $d_{\text{prop}}$, order-preserving uniform jitter $[-j, +j]$, probabilistic impairments (data loss, ACK loss, 1-bit corruption, duplication, and 1-packet hold reordering with lone-packet timeout release), and deterministic per-packet `action` rules. Randomness is isolated across 12 independent `xoshiro256**` PRNG streams (`prng.c`) seeded via SplitMix64 from a single runtime `--seed`.
3. **`bin/receiver` (`receiver_folder/`):** Validates framing and IEEE 802.3 CRC-32, enforces protocol-specific duplicate/out-of-order rules (including a $W$-slot circular reorder buffer in Selective Repeat), emits cumulative (`GBN`) or individual (`SW`/`SR`) `ACK_PACKET` frames, reconstructs the output binary file, lingers after `FIN_PACKET` to re-acknowledge trailing retransmissions, and logs events to `receiver.csv`.

Companion protocol details and state-machine diagrams are provided in [docs/protocol_spec.md](protocol_spec.md).

### 1.2 Baseline Parameters

All experiments start from the baseline configuration mandated in Section 3.1 of the assignment specification, varying only the parameters under study:

| Parameter | Baseline Value | Wire / Implementation Detail |
|---|---|---|
| Input test file | `data/testfile_256k.bin` (`262,144 B` = `256 KiB`) | SHA-256: `2dd0334c371fd1e59c16adaf2e070596dd947b2015ef64bf941b96cb9abbfd80` |
| Max payload size | `1,024 B` | $N = 256$ full `DATA_PACKET` frames + $1$ zero-payload `FIN_PACKET` |
| Binary header size | `11 B` (`__attribute__((packed))`) | `L_data = 1,035 B` (`8,280 bits`), `L_ack = L_fin = 11 B` (`88 bits`) |
| Link rate ($R$) | `1,000,000 bit/s` (`1 Mbit/s`) per direction | $T_{\text{data}} = \frac{8 \times 1035}{10^6} = 8.280\text{ ms}$, $T_{\text{ack}} = \frac{8 \times 11}{10^6} = 0.088\text{ ms}$ |
| Emulator FIFO capacity ($C$) | `128 packets` per direction | Tail-drop if in-flight serialized queue exceeds $C$ |
| Propagation delay ($d_{\text{prop}}$) | `20 ms` per direction | Unloaded base $\text{RTT}_0 = T_{\text{data}} + 2 d_{\text{prop}} + T_{\text{ack}} = 48.368\text{ ms}$ |
| Impairments & jitter | `0` | `jitter = data_loss = ack_loss = corrupt = duplicate = reorder = 0` |
| Sequence-number width ($k$) | `7 bits` | Modulus $2^7 = 128$ (`0..127`) |
| Window size ($W$) | `16` (`GBN`, `SR`); `1` (`SW`) | Runtime configurable via `-w`; automated runs use $\text{RTO}_{\min}=0.10\text{ s}$, $\text{RTO}_{\max}=10.0\text{ s}$, `linger=2.0 s` |

---

## 2. Metric Definitions & Emulator Timing Verification

All reported metrics are computed directly from the generated CSV logs and `params.json` / `sha256.json` by `scripts/analysis/metrics.py`:

1. **Completion Time ($T_{\text{comp}}$):** Elapsed monotonic time from the first `SEND_DATA` event (`t_start_us`) to the earliest `ACK_RECV` acknowledging the final data packet (`last_data_seq = (N - 1) mod 2^k` sent at or after its initial transmission; for Go-Back-N, a cumulative `ACK_RECV` for `fin_seq` also satisfies this if the final data ACK was lost):
   $$T_{\text{comp}} = \frac{t_{\text{end,us}} - t_{\text{start,us}}}{10^6}\;\text{[s]}$$
   Post-transfer `FIN` handshaking and receiver `linger` duration are excluded.
2. **Goodput ($G$):** Original application file size divided by completion time:
   $$G_{\text{Bps}} = \frac{\text{file\_size\_bytes}}{T_{\text{comp}}}, \qquad G_{\text{kbps}} = \frac{8 \cdot \text{file\_size\_bytes}}{1000 \cdot T_{\text{comp}}}$$
3. **Retransmission Overhead ($\Omega_{\text{retrans}}$):** Fraction of total transmitted `SEND_DATA` UDP payload bytes (`header + payload`) belonging to retransmissions (`is_retransmission == 1`):
   $$\Omega_{\text{retrans}} = \frac{\sum_{e \in \text{SEND\_DATA},\;\text{retrans}=1} \text{bytes}(e)}{\sum_{e \in \text{SEND\_DATA}} \text{bytes}(e)}$$
4. **Link Utilization ($U$):** Fraction of `T_comp` during which the forward bottleneck link ($R\text{ bit/s}$) transmits **new** (non-retransmitted) `SEND_DATA` frames:
   $$U = \frac{\frac{8}{R} \sum_{e \in \text{SEND\_DATA},\;\text{retrans}=0} \text{bytes}(e)}{T_{\text{comp}}}$$
5. **Integrity:** Exact 256-bit SHA-256 digest equality between `data/testfile_256k.bin` and `<run_dir>/received.bin`.
6. **RTT, SRTT & RTO Series:** Extracted from sender `RTT_SAMPLE` (`rtt_us`, `srtt_us`, `rto_us`) and `TIMEOUT` log entries.

**Emulator Timing Calibration:** On the unloaded `exp1/SW_W1_k7` baseline (`257` forward packets, `257` reverse ACKs), `emulator.csv` recorded a mean `S2R` one-way delay of **`28.38 ms`** against the theoretical $d_{\text{prop}} + T_{\text{data}} = 20.000 + 8.280 = \mathbf{28.280\text{ ms}}$ (`+0.10 ms` kernel `pselect` wakeup overhead) and a mean `R2S` delay of **`20.22 ms`** against $d_{\text{prop}} + T_{\text{ack}} = 20.000 + 0.088 = \mathbf{20.088\text{ ms}}$ (`+0.13 ms`).

---

## 3. Experiment 1: Ideal Network

### 3.1 Parameters & Methodology

* **Scenario:** `scenarios/baseline.scn` (`seed = 101`, $R = 1\text{ Mbit/s}$, $d_{\text{prop}} = 20\text{ ms}$, $0\%$ impairments, $k = 7$, `256 KiB` file).
* **Sweep:** Stop-and-Wait ($W = 1$), Go-Back-N with $W \in \{1, 2, 4, 8, 16, 32\}$, and Selective Repeat with $W \in \{1, 2, 4, 8, 16, 32\}$ (13 runs).

### 3.2 Mathematical Derivation (`scripts/analysis/theory.py`)

Each full data frame carries $L_{\text{data}} = 1035\text{ B}$ ($T_{\text{data}} = 8.280\text{ ms}$) and each ACK carries $L_{\text{ack}} = 11\text{ B}$ ($T_{\text{ack}} = 0.088\text{ ms}$), yielding an unloaded round-trip time:

$$\text{RTT}_0 = T_{\text{data}} + 2 d_{\text{prop}} + T_{\text{ack}} = 8.280 + 40.000 + 0.088 = 48.368\text{ ms}$$

In asymptotic steady state ($N \to \infty$), up to $W$ frames can be transmitted per $\text{RTT}_0$ until the forward link saturates at $W^* = \frac{\text{RTT}_0}{T_{\text{data}}} = \frac{48.368}{8.280} = 5.842$ ($\lceil W^* \rceil = 6$ packets):

$$U_{\infty}(W) = \min\!\left(1,\; \frac{W \cdot T_{\text{data}}}{\text{RTT}_0}\right)$$

For a **finite transfer of $N = 256$ data packets**, exact pipeline timing from first `SEND_DATA` to final `ACK_RECV` gives:

* **Window-limited regime ($W < W^*$, i.e. $W \in \{1, 2, 4\}$):** Writing $N - 1 = q W + r$ with $q = \lfloor (N-1)/W \rfloor$ and $r = (N-1) \bmod W$, the $(N-1)$-th packet's ACK returns after $(q + 1)$ rounds plus $r$ serialization slots:
  $$T_{\text{comp}}(W) = (q + 1)\,\text{RTT}_0 + r\,T_{\text{data}}$$
* **Link-saturated regime ($W \ge \lceil W^* \rceil = 6$, i.e. $W \in \{8, 16, 32\}$):** All $N$ packets serialize back-to-back without idle gaps in $N \cdot T_{\text{data}} = 2.1197\text{ s}$, and the final ACK arrives $2 d_{\text{prop}} + T_{\text{ack}} = 40.088\text{ ms}$ later:
  $$T_{\text{comp}}(W) = (N - 1)\,T_{\text{data}} + \text{RTT}_0 = 256 \times 0.00828 + 0.040088 = 2.1598\text{ s}$$

Hence finite-transfer utilization and goodput are $U_{256}(W) = \frac{N \cdot T_{\text{data}}}{T_{\text{comp}}(W)}$ (peaking at $\frac{2.1197}{2.1598} = 98.14\%$) and $G_{256}(W) = \frac{8 \times 262144}{1000 \cdot T_{\text{comp}}(W)} = 1000 \cdot U_{256}(W) \cdot \frac{1024}{1035}\text{ kbit/s}$ (peaking at $971.01\text{ kbit/s}$ due to the $11 / 1035 = 1.06\%$ header overhead and $40.09\text{ ms}$ final-ACK drain).

### 3.3 Raw Data & Theory Comparison

| Protocol | $W$ | Theory $T_{\text{comp}}$ (s) | Measured $T_{\text{comp}}$ (s) | Theory $U_{256}$ (%) | Measured $U$ (%) | Theory Goodput (kbps) | Measured Goodput (kbps) | Mean RTT (ms) | Timeouts | SHA-256 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `SW` | 1 | 12.3822 | 12.5370 | 17.12 | 16.91 | 169.37 | 167.28 | 48.92 | 0 | MATCH |
| `GBN` | 1 | 12.3822 | 12.5224 | 17.12 | 16.93 | 169.37 | 167.47 | 48.86 | 0 | MATCH |
| `GBN` | 2 | 6.1994 | 6.2733 | 34.19 | 33.79 | 338.28 | 334.30 | 48.92 | 0 | MATCH |
| `GBN` | 4 | 3.1204 | 3.1544 | 67.93 | 67.20 | 672.08 | 664.83 | 49.03 | 0 | MATCH |
| `GBN` | 8 | 2.1598 | 2.1607 | 98.14 | 98.10 | 971.01 | 970.60 | 66.56 | 0 | MATCH |
| `GBN` | 16 | 2.1598 | 2.1606 | 98.14 | 98.11 | 971.01 | 970.64 | 131.12 | 0 | MATCH |
| `GBN` | 32 | 2.1598 | 2.1605 | 98.14 | 98.11 | 971.01 | 970.69 | 253.99 | 0 | MATCH |
| `SR` | 1 | 12.3822 | 12.5706 | 17.12 | 16.86 | 169.37 | 166.83 | 49.05 | 0 | MATCH |
| `SR` | 2 | 6.1994 | 6.2910 | 34.19 | 33.69 | 338.28 | 333.36 | 49.06 | 0 | MATCH |
| `SR` | 4 | 3.1204 | 3.1673 | 67.93 | 66.92 | 672.08 | 662.12 | 49.22 | 0 | MATCH |
| `SR` | 8 | 2.1598 | 2.1604 | 98.14 | 98.12 | 971.01 | 970.73 | 66.55 | 0 | MATCH |
| `SR` | 16 | 2.1598 | 2.1605 | 98.14 | 98.11 | 971.01 | 970.66 | 131.10 | 0 | MATCH |
| `SR` | 32 | 2.1598 | 2.1687 | 98.14 | 97.74 | 971.01 | 967.00 | 254.96 | 1 | MATCH |

![Experiment 1: Ideal Network Utilization and Goodput](../runs/plots/exp1_ideal_utilization_goodput.png)

### 3.4 Interpretation

1. **Exact Linear Scaling & Saturation Knee:** For $W \in \{1, 2, 4\}$, measured utilization doubles with each doubling of $W$ (`16.9% -> 33.8% -> 67.2%`), matching theory within `< 0.8%` (the tiny residual ~`0.5 ms`/round difference comes from user-space socket scheduling). Once $W \ge 8 > W^* = 5.84$, utilization plateaus sharply at **`98.11%`** (`970.7 kbit/s`), matching the exact finite-file ceiling `98.14%` (`971.01 kbit/s`) to **0.03 percentage points**.
2. **GBN vs. SR Equivalence on Lossless Links:** With zero packet loss or reordering, Go-Back-N and Selective Repeat produce virtually identical completion times across all windows (`2.1605 s` at $W=16$).
3. **Self-Clocking Queue Buildup ($W > W^*$):** Increasing $W$ beyond $W^* = 5.84$ yields **zero additional throughput** while inflating standing FIFO queue occupancy and measured RTT: mean RTT stays flat at `~48.9 ms` for $W \le 4$, then climbs to `66.6 ms` ($W=8 \approx 8 \times 8.28\text{ ms}$), `131.1 ms` ($W=16 \approx 16 \times 8.28\text{ ms}$), and `254.0 ms` ($W=32 \approx 31 \times 8.28\text{ ms}$) — classical bufferbloat once $W$ exceeds the bandwidth-delay product.

---

## 4. Experiment 2: Packet Loss

### 4.1 Parameters & Methodology

* **Scenarios:** `scenarios/exp2_loss{0,5,10}.scn` (`seed = 202`, forward `data_loss` $p \in \{0, 0.05, 0.10\}$, `ack_loss = 0`, $W = 16$ for `GBN`/`SR`, $W = 1$ for `SW`, $k = 7$).

### 4.2 Mathematical Derivation

Let $p$ denote the independent forward `DATA` packet loss probability (with lossless ACKs):

1. **Stop-and-Wait (`SW`) and Selective Repeat (`SR`):** Only the lost packet itself is retransmitted. Each packet requires $M \sim \text{Geometric}(1 - p)$ transmissions with expectation $E[M] = \frac{1}{1 - p}$ and expected retransmissions $E[M] - 1 = \frac{p}{1 - p}$. Thus the theoretical retransmission byte overhead is:
   $$\Omega_{\text{SW}}(p) = \Omega_{\text{SR}}(p) = \frac{E[M] - 1}{E[M]} = \frac{\frac{p}{1 - p}}{\frac{1}{1 - p}} = p$$
   giving **`0.00%`**, **`5.00%`**, and **`10.00%`** at $p = 0, 0.05, 0.10$.
2. **Go-Back-N (`GBN`, window $W = 16$):** Because the GBN receiver has no reorder buffer ($W_r = 1$) and the sender keeps its window full by sliding past in-order ACKs before the timer on the first lost packet `base` expires, every loss at `base` forces all $W - 1$ subsequent packets transmitted in that window to be discarded (`RECV_DUP`) and all $W$ packets to be retransmitted together. Each failure event therefore costs $W$ packet transmissions rather than $1$:
   $$E[M_{\text{GBN}}] = 1 + \frac{W p}{1 - p} = \frac{1 + (W - 1)p}{1 - p} \implies \Omega_{\text{GBN}}(p, W) = \frac{E[M_{\text{GBN}}] - 1}{E[M_{\text{GBN}}]} = \frac{W p}{1 + (W - 1)p}$$
   For $W = 16$, this predicts **`0.00%`** ($p=0$), **`45.71%`** ($p=0.05$), and **`64.00%`** ($p=0.10$).

### 4.3 Raw Data & Theory Comparison

| Protocol | $W$ | Loss $p$ (%) | Theory Retrans (%) | Measured Retrans (%) | Timeouts | Completion Time (s) | Goodput (kbps) | Link Util (%) | Mean RTT (ms) | SHA-256 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `SW` | 1 | 0 | 0.00 | 0.00 | 0 | 12.5709 | 166.83 | 16.86 | 49.06 | MATCH |
| `SW` | 1 | 5 | 5.00 | 5.54 | 15 | 14.2220 | 147.46 | 14.90 | 48.95 | MATCH |
| `SW` | 1 | 10 | 10.00 | 9.54 | 27 | 15.6055 | 134.39 | 13.58 | 49.02 | MATCH |
| `GBN` | 16 | 0 | 0.00 | 0.00 | 0 | 2.1605 | 970.68 | 98.11 | 131.10 | MATCH |
| `GBN` | 16 | 5 | 45.71 | 42.86 | 13 | 12.5596 | 166.98 | 16.88 | 129.77 | MATCH |
| `GBN` | 16 | 10 | 64.00 | 62.57 | 28 | 106.0331 | 19.78 | 2.00 | 116.98 | MATCH |
| `SR` | 16 | 0 | 0.00 | 0.00 | 0 | 2.1603 | 970.76 | 98.12 | 131.09 | MATCH |
| `SR` | 16 | 5 | 5.00 | 5.54 | 15 | 4.3809 | 478.71 | 48.38 | 111.79 | MATCH |
| `SR` | 16 | 10 | 10.00 | 9.54 | 27 | 7.5162 | 279.02 | 28.20 | 101.89 | MATCH |

![Experiment 2: Goodput and Retransmission Overhead vs Packet Loss](../runs/plots/exp2_packet_loss.png)

### 4.4 Interpretation

1. **Exact Match on Retransmission Overhead:** Measured overhead for `SW` and `SR` (`5.54%` at 5% loss, `9.54%` at 10% loss on the 256-packet finite sample with `seed=202`) tracks $\Omega = p$ closely, while `GBN` jumps to **`42.86%`** (theory `45.71%`) and **`62.57%`** (theory `64.00%`) — slightly below the infinite-stream formula only because end-of-file windows contain fewer than 16 remaining packets and secondary losses inside an already-discarded 16-packet burst are recovered within the same Go-Back-N retransmission.
2. **Why GBN Collapses Below SW at 10% Loss:** At `5%` loss, `SR` delivers **`2.87x`** the goodput of `GBN` (`478.71` vs `166.98 kbps`). At `10%` loss, `SR` (`279.02 kbps`) outperforms `GBN` (`19.78 kbps`) by **`14.1x`**, and even `SW` (`134.39 kbps`) beats `GBN`! In `GBN`, when a retransmitted window of 16 packets suffers another `10%` loss (`1 - 0.9^{16} = 81.5%` chance that *at least one* of the 16 retransmitted packets drops!), the sender repeatedly hits consecutive timeouts on `base_seq` without any un-retransmitted ACK to reset its backed-off `RTO` (`RTO` doubles up toward `10.0 s` under Karn's rule). Selective Repeat avoids this amplification because in-order buffered packets stay cached at the receiver and only the single lost sequence number is resent.

---

## 5. Experiment 3: Propagation Delay & RTO Tracking

### 5.1 Parameters & Methodology

* **Scenarios:** `scenarios/exp3_delay{20,50,100,200}.scn` (`seed = 303`, one-way $d_{\text{prop}} \in \{20, 50, 100, 200\}\text{ ms}$ with order-preserving uniform jitter $j = 0.10 \cdot d_{\text{prop}} \in \{2, 5, 10, 20\}\text{ ms}$, $0\%$ loss, $k = 7$).
* **Protocols:** Stop-and-Wait ($W = 1$), Selective Repeat ($W = 16$), and Selective Repeat ($W = 64$) — 12 runs total.

### 5.2 Mathematical Derivation

With $\text{RTT}_0(d) = T_{\text{data}} + 2 d + T_{\text{ack}} = 8.368\text{ ms} + 2d$, the continuous window size required to keep the `1 Mbit/s` forward link 100% busy in steady state is:

$$W^*(d) = \frac{\text{RTT}_0(d)}{T_{\text{data}}} = \frac{8.368 + 2d\text{ [ms]}}{8.280\text{ [ms]}}$$

| $d_{\text{prop}}$ (ms) | Jitter $\pm j$ (ms) | $\text{RTT}_0$ (ms) | $W^*$ (exact) | $\lceil W^* \rceil$ (pkts) | Theory `SW` $U_{256}$ (%) | Measured `SW` $U$ (%) | Theory `SR16` $U_{256}$ (%) | Measured `SR16` $U$ (%) | Theory `SR64` $U_{256}$ (%) | Measured `SR64` $U$ (%) |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 20 | $\pm 2$ | 48.37 | 5.84 | 6 | 17.12 | 16.88 | 98.14 | 98.06 | 98.14 | 98.07 |
| 50 | $\pm 5$ | 108.37 | 13.09 | 14 | 7.64 | 7.59 | 95.49 | 95.34 | 95.49 | 95.35 |
| 100 | $\pm 10$ | 208.37 | 25.17 | 26 | 3.97 | 3.96 | 61.30 | 58.64 | 91.37 | 91.13 |
| 200 | $\pm 20$ | 408.37 | 49.32 | 50 | 2.03 | 2.02 | 31.84 | 30.41 | 84.12 | 83.56 |

*(All 12 runs completed with **`0` timeouts** and **`100%` SHA-256 MATCH**; full per-run raw metrics—including completion times, goodput, and mean RTTs—are tabulated in Section 10.4.)*

![Experiment 3: Link Utilization and Goodput vs Propagation Delay](../runs/plots/exp3_propagation_delay.png)

![Experiment 3: Adaptive RTT, SRTT, and RTO Tracking](../runs/plots/exp3_rtt_rto_tracking.png)

### 5.3 Interpretation & Expected Go-Back-N Behaviour

1. **Bandwidth-Delay Product ($W^*$) Dictates Utilization:**
   * `SW` ($W = 1$) degrades inversely with $\text{RTT}_0$, falling from `16.88%` (`167.0 kbps`) at $20\text{ ms}$ down to **`2.02%`** (`19.99 kbps`, taking `104.9 s`) at $200\text{ ms}$.
   * `SR` with $W = 16$ saturates the pipe at $d = 20\text{ ms}$ ($16 > 5.84$) and $d = 50\text{ ms}$ ($16 > 13.09$, `95.34%`), but becomes **window-starved** once $W^* > 16$: at $d = 100\text{ ms}$ ($W^* = 25.17$) utilization drops to `58.64%`, and at $d = 200\text{ ms}$ ($W^* = 49.32$) to `30.41%`.
   * Widening `SR` to $W = 64 > 49.32$ keeps the link continuously saturated even at $d = 200\text{ ms}$! Notice why finite-transfer utilization at $d = 200\text{ ms}$ is **`83.56%`** (matching finite-$N$ theory **`84.12%`**) rather than `100%`: serializing 256 packets takes $2.12\text{ s}$, while draining the final ACK across the $400\text{ ms}$ round-trip pipe adds $0.40\text{ s}$ ($\frac{2.12}{2.12 + 0.40} = 84.1\%$).
2. **Adaptive RTO Tracking Without Spurious Timeouts:** As shown in `exp3_rtt_rto_tracking.png`, RFC 6298 smoothly tracks both the initial FIFO queue ramp-up ($d = 20, 50\text{ ms}$) and the high-variance uniform jitter ($\pm 10\text{ ms}$ at $d=100\text{ ms}$, $\pm 20\text{ ms}$ at $d=200\text{ ms}$). `SRTT` centers tightly on the true mean RTT (`131.1, 134.8, 218.8, 424.5 ms` for `SR W=16`), while `RTO = SRTT + 4 * RTTVAR` maintains a responsive safety cushion above jitter peaks — yielding **`0` false timeouts across all 12 runs**.
3. **Expected Go-Back-N Behaviour (Not Run per Spec Section 3.2.3):**
   * Because our emulator implements **order-preserving jitter** (`departure_time = max(prev_departure, arrival + delay + jitter)` in `link.c`) and `data_loss = 0`, packets never arrive out of order in Experiment 3. Consequently, for $W = 16$, **Go-Back-N would achieve virtually identical completion time, link utilization, and goodput to Selective Repeat ($W = 16$)** across all four delays (`~98.1%, 95.3%, 58.6%, 30.4%`).
   * At $W = 64$ with $k = 7$ ($2^7 = 128$), $W = 64 \le 2^7 - 1 = 127$ is well within GBN's sequence-space limit, so lossless GBN ($W=64$) would likewise match SR ($W=64$) at `~83.6%` utilization (`~827 kbps`) at $d = 200\text{ ms}$. However, if even a *single* packet loss or bit error occurred on that $200\text{ ms}$ BDP link at $W = 64$, GBN would discard and retransmit up to **64 packets (`530 ms` of link time)** plus a `> 600 ms` timeout stall, whereas SR would retransmit only the single lost packet.

---

## 6. Experiment 4: Corruption, Reordering, Duplication & ACK Loss

### 6.1 Parameters & Methodology

* **Scenarios:** `scenarios/exp4_{corrupt5,reorder5,duplicate5,ackloss5}.scn` (`seed = 404`, baseline $d = 20\text{ ms}$, $R = 1\text{ Mbit/s}$, $k = 7$, $W = 1$ for `SW`, $W = 16$ for `GBN` and `SR`; 12 runs).

### 6.2 Raw Data & SHA-256 Integrity Verification

Every single received file (`12/12`) matched the original `testfile_256k.bin` SHA-256 (`2dd0334c371fd1e59c16adaf2e070596dd947b2015ef64bf941b96cb9abbfd80`):

| Impairment (5%) | Protocol | $W$ | Time (s) | Goodput (kbps) | Retrans (%) | Link Util (%) | Timeouts | Key Emulator / Receiver Events | SHA-256 |
|---|---|---:|---:|---:|---:|---:|---:|---|---|
| **Corruption** | `SW` | 1 | 15.6272 | 134.20 | 7.58 | 13.56 | 21 | `CORRUPT: 21`, `RECV_CORRUPT: 11`, `RECV_DUP: 10` | **MATCH** |
| **Corruption** | `GBN` | 16 | 6.1118 | 343.13 | 38.90 | 34.68 | 12 | `CORRUPT: 34`, `RECV_CORRUPT: 19`, `RECV_DUP: 147` | **MATCH** |
| **Corruption** | `SR` | 16 | 6.1321 | 341.99 | 7.58 | 34.57 | 21 | `CORRUPT: 21`, `RECV_CORRUPT: 11`, `RECV_DUP: 10` | **MATCH** |
| **Reordering** | `SW` | 1 | 14.1526 | 148.18 | 0.00 | 14.98 | 0 | `REORDER_HOLD: 32`, `REORDER_TIMEOUT: 32` | **MATCH** |
| **Reordering** | `GBN` | 16 | 38.6628 | 54.24 | 48.39 | 5.48 | 15 | `REORDER_HOLD: 54`, `REORDER_RELEASE: 52`, `RECV_DUP: 240` | **MATCH** |
| **Reordering** | `SR` | 16 | 2.1604 | 970.72 | 0.00 | 98.11 | 0 | `REORDER_HOLD: 30`, `REORDER_RELEASE: 30`, `RECV_DUP: 0` | **MATCH** |
| **Duplication** | `SW` | 1 | 12.5513 | 167.09 | 0.00 | 16.89 | 0 | `DUPLICATE: 35`, `RECV_DUP: 19` | **MATCH** |
| **Duplication** | `GBN` | 16 | 2.1602 | 970.81 | 0.00 | 98.12 | 0 | `DUPLICATE: 35`, `RECV_DUP: 19` | **MATCH** |
| **Duplication** | `SR` | 16 | 2.1605 | 970.66 | 0.00 | 98.11 | 0 | `DUPLICATE: 35`, `RECV_DUP: 19` | **MATCH** |
| **ACK Loss** | `SW` | 1 | 14.3036 | 146.62 | 5.88 | 14.82 | 16 | `DROP_LOSS (R2S): 16`, `RECV_DUP: 16` | **MATCH** |
| **ACK Loss** | `GBN` | 16 | 2.1603 | 970.78 | 0.00 | 98.12 | 0 | `DROP_LOSS (R2S): 14`, `RECV_DUP: 0` | **MATCH** |
| **ACK Loss** | `SR` | 16 | 5.1666 | 405.91 | 5.88 | 41.03 | 16 | `DROP_LOSS (R2S): 16`, `RECV_DUP: 16` | **MATCH** |

![Experiment 4: Goodput, Integrity, and Retransmission Overhead Under Impairments](../runs/plots/exp4_impairments.png)

### 6.3 Comparative Analysis by Impairment

1. **5% Single-Bit Corruption (`exp4_corrupt5.scn`):**
   * Corruption flips 1 random bit in `5%` of both `S2R` (`DATA`) and `R2S` (`ACK`) datagrams. Because the OS computes UDP checksums *after* the emulator modifies the buffer, only our custom IEEE 802.3 CRC-32 catches these errors (`100%` caught via `RECV_CORRUPT` / `ACK_CORRUPT`, preserving SHA-256 integrity).
   * In `SW` and `SR`, corrupting either `DATA(i)` (`11` frames) or `ACK(i)` (`10` frames) triggers a single-packet timeout (`21` retransmissions = `7.58%` overhead). In `GBN`, corrupting `ACK(i)` is harmlessly masked by cumulative `ACK(i+1)`, **but** corrupting `DATA(i)` causes all 15 following frames to be discarded (`147` `RECV_DUP` events, **`38.90%` retransmission overhead**).
2. **5% Reordering (`exp4_reorder5.scn`):**
   * This experiment exposes the sharpest architectural contrast between `SR` and `GBN`:
     * **`SR` (`970.72 kbps`, `0%` overhead, `0` timeouts):** When packet $i$ is held behind packet $i+1$ (`30` times), `SR` buffers $i+1$ in its reorder buffer (`offset = 1 < 16`), delivers `[i, i+1]` together as soon as $i$ arrives `8.28 ms` later, and runs at **full ideal line speed**!
     * **`GBN` (`54.24 kbps`, `48.39%` overhead, `15` timeouts):** Because `GBN` only accepts `exp_seq`, packet $i+1$ arrives early and is **discarded**! Packet $i$ arrives next and is accepted (`exp_seq` becomes $i+1$), leaving a permanent hole at $i+1$ that discards the rest of the window (`240` `RECV_DUP` drops!) until timeout. Thus 1-packet reordering behaves identically to packet loss for GBN!
     * **`SW` (`148.18 kbps`, `0%` overhead, `0` timeouts):** Since `SW` never has a second packet in flight, a held packet triggers the emulator's `50 ms` lone-packet release timer (`REORDER_TIMEOUT: 32`), inflating mean RTT from `48.9 ms` to `55.2 ms` without exceeding `min_rto = 100 ms`.
3. **5% Duplication (`exp4_duplicate5.scn`):**
   * All three protocols achieve **zero timeouts and zero retransmission overhead** (`SW: 167.09 kbps`, `GBN: 970.81 kbps`, `SR: 970.66 kbps`). Duplicate `DATA` copies (`19` forward duplicates) are suppressed via sequence-number comparison (`RECV_DUP`), and duplicate `ACK` copies (`16` reverse duplicates) are ignored as `ACK_STALE` without corrupting `SRTT`.
4. **5% ACK Loss (`exp4_ackloss5.scn`):**
   * Here **Go-Back-N (`970.78 kbps`, `0.00%` overhead, `0` timeouts)** dramatically outperforms **Selective Repeat (`405.91 kbps`, `5.88%` overhead, `16` timeouts)**! Why? In `GBN`, `ACK`s are **cumulative**: when `ACK(i)` is dropped (`14` drops), `ACK(i+1)` arrives just `8.28 ms` later (long before `RTO = 140 ms`) and cumulatively acknowledges both $i$ and $i+1$. In `SR` (and `SW`), `ACK`s are **individual**: losing `ACK(i)` leaves slot $i$ unacknowledged, stalling `base_seq` once the window fills until slot $i$'s timer expires and packet $i$ is resent (`RECV_DUP: 16`, re-ACKed via SR's backward window `[exp_seq - W, exp_seq - 1]`).

---

## 7. Experiment 5: Sequence-Number Space Limits

### 7.1 Mathematical Derivation of Safe Window Limits

With $k$-bit sequence numbers counted modulo $M = 2^k$, aliasing occurs whenever the set of sequence numbers that the receiver is willing to accept as *new* overlaps with sequence numbers of *old, already-accepted* frames that the sender may still retransmit if ACKs are lost. In general, a sliding-window protocol with send window $W_s$ and receive window $W_r$ avoids wrap-around ambiguity iff $W_s + W_r \le 2^k$:

1. **Go-Back-N ($W_s = W,\; W_r = 1$):**
   Suppose the sender transmits a full window `0, 1, ..., W-1`, the receiver accepts all $W$ packets in order (`exp_seq = W mod 2^k`), and **all $W$ ACKs are lost**. Upon timeout, the sender retransmits `0, 1, ..., W-1`. For the receiver to reject retransmitted `seq 0` as a duplicate rather than accepting it as the next expected packet `exp_seq`, we require:
   $$W \bmod 2^k \neq 0 \quad \text{for all } 1 \le m \le W \iff W + 1 \le 2^k \iff W_{\max,\text{GBN}}(k) = 2^k - 1$$
   * For $k = 3$ ($2^3 = 8$): **$W_{\max,\text{GBN}} = 7$** (fails at $W = 8$).
   * For $k = 4$ ($2^4 = 16$): **$W_{\max,\text{GBN}} = 15$** (fails at $W = 16$).

2. **Selective Repeat ($W_s = W,\; W_r = W$):**
   Suppose the sender transmits `0, 1, ..., W-1`, the receiver accepts and delivers all $W$ packets (advancing its forward receive window to `[W, (2W - 1) mod 2^k]`), and **`ACK(0)` is lost** while `ACK(1..W-1)` arrive. The sender retains `base_seq = 0` and retransmits `seq 0` on timeout. For `seq 0` NOT to fall inside the receiver's new forward window `[W, (2W - 1) mod 2^k]`, the forward window of width $W$ and backward re-ACK window `[0, W-1]` of width $W$ must be disjoint modulo $2^k$:
   $$W + W \le 2^k \iff W_{\max,\text{SR}}(k) = 2^{k-1}$$
   * For $k = 3$ ($2^3 = 8$): **$W_{\max,\text{SR}} = 4$** (fails at $W = 5$).
   * For $k = 4$ ($2^4 = 16$): **$W_{\max,\text{SR}} = 8$** (fails at $W = 9$).

### 7.2 Deterministic Scenario Design & Experimental Confirmation

To make Experiment 5 **100% deterministic** (`seed = 505`, `0%` random loss), we use per-packet `action` rules in `scenarios/`:

* **`exp5_gbn_k3.scn` / `exp5_gbn_k4.scn`:** Drops the first reverse `ACK` occurrence (`action R2S seq <s> occ 1 drop`) for every sequence number $s \in \{0 \dots 2^k - 1\}$.
* **`exp5_sr_k3.scn` / `exp5_sr_k4.scn`:** Drops the very first reverse `ACK` (`action R2S pkt 1 drop`, i.e., `ACK(0)`).

| Protocol & $k$ | Modulus $2^k$ | Theoretical $W_{\max}$ | Tested Safe Windows ($W \le W_{\max}$) | Safe Runs Integrity | Failing Window ($W = W_{\max}+1$) | Received Bytes (`input = 262,144`) | Failing `received.bin` SHA-256 | Integrity |
|---|---:|---:|---|---|---|---|---|---|
| `GBN`, $k=3$ | 8 | **7** | $W \in \{1,2,3,4,5,6,7\}$ | **7/7 MATCH** | **$W = 8$** | `270,336 B` (`+8,192 B`) | `8a56bfaba66a80fa...` | **FAIL** |
| `GBN`, $k=4$ | 16 | **15** | $W \in \{1,2,\dots,15\}$ | **15/15 MATCH** | **$W = 16$** | `278,528 B` (`+16,384 B`) | `48eeb23a2ca551c9...` | **FAIL** |
| `SR`, $k=3$ | 8 | **4** | $W \in \{1,2,3,4\}$ | **4/4 MATCH** | **$W = 5$** | `262,144 B` (slot overwrite) | `1d77ebf3fa79a6c5...` | **FAIL** |
| `SR`, $k=4$ | 16 | **8** | $W \in \{1,2,\dots,8\}$ | **8/8 MATCH** | **$W = 9$** | `262,144 B` (slot overwrite) | `545d1306b0e6325c...` | **FAIL** |

![Experiment 5: Sequence-Number Space Window Limits](../runs/plots/exp5_seqnum_limits.png)

### 7.3 Anatomy of the Two Failure Modes

* **Go-Back-N Wrap-Around Duplication (`GBN_k3_W8`, `GBN_k4_W16`):** At $W = 2^k$, after packets `0..2^k-1` are written to disk, `exp_seq` wraps around to `(0 + 2^k) mod 2^k = 0`. Because all $2^k$ initial ACKs were dropped, the sender retransmits old `seq 0..2^k-1`, which the receiver mistakes for the *next* window (`packets 2^k .. 2^{k+1}-1`) and appends a second time — inflating `received.bin` by exactly $2^k \times 1024\text{ B}$ (`+8 KiB` at $k=3$, `+16 KiB` at $k=4$)! For any $W \le 2^k - 1$, `exp_seq` stops at $W \not\equiv 0 \pmod{2^k}$, so retransmitted `seq 0..W-1` are cleanly rejected as `RECV_DUP` and re-ACKed cumulatively.
* **Selective Repeat Silent Slot Aliasing (`SR_k3_W5`, `SR_k4_W9`):** At $W = 2^{k-1} + 1$, after packets `0..W-1` are delivered (`exp_seq = W`), the receiver's forward window `[W, (2W - 1) mod 2^k]` wraps around to include **`seq 0`** (`offset = (0 - 5 + 8) mod 8 = 3 < 5` for $k=3$; `offset = (0 - 9 + 16) mod 16 = 7 < 9` for $k=4$)! When the sender retransmits unacknowledged packet #0 (`seq 0`), the receiver stores old chunk #0 into the buffer slot reserved for future chunk #$2^k$ (`seq 0`), and later rejects the *real* chunk #$2^k$ as a duplicate — producing a silently corrupted `262,144`-byte file with a mismatched SHA-256!

---

## 8. Failure Conditions & Design Limitations

1. **Sequence-Number Wrap-Around ($W > W_{\max}$):** As proven in Experiment 5, configuring $W > 2^k - 1$ (`GBN`) or $W > 2^{k-1}$ (`SR`) causes undetected sequence-number aliasing under ACK loss or delayed duplicates. While the sender prints a warning for unsafe SR windows so Experiment 5 can execute, production deployments must enforce $W \le W_{\max}(k)$.
2. **Severe Consecutive Loss & `FIN` Termination Ambiguity:** If consecutive losses on a single packet exceed `--max-retries` (`25` in automated runs), the sender aborts with a non-zero exit code. Similarly, if every `ACK(FIN)` is lost across the receiver's post-`FIN` `--linger` window (`2.0 s`), the receiver closes its socket cleanly with an intact file while the sender eventually exhausts `FIN` retries and reports a `WARNING`.
3. **CRC-32 Error-Detection Bound:** IEEE 802.3 CRC-32 detects 100% of single-bit, two-bit, odd-weight, and $\le 32$-bit burst errors (verified across all single-bit flips in `test_crc32`), but adversarial or multi-bit random corruption carries a theoretical $2^{-32} \approx 2.3 \times 10^{-10}$ undetected collision probability per frame, mitigated end-to-end by external SHA-256 verification.
4. **Zero-Jitter `RTTVAR` Collapse:** Our RFC 6298 implementation computes $\text{RTO} = \text{clamp}(\text{SRTT} + 4\,\text{RTTVAR}, \text{RTO}_{\min}, \text{RTO}_{\max})$ without a separate clock-granularity floor $G$ (`max(G, 4*RTTVAR)`). On a strictly deterministic zero-jitter link where `SRTT > min_rto` (e.g., $W = 32$, $\text{SRTT} \approx 254\text{ ms}$), `RTTVAR` converges below `0.2 ms`, making `RTO` sensitive to `~1–2 ms` OS scheduler preemption spikes (`1` isolated timeout observed in `exp1/SR_W32_k7`).
5. **Loopback & Path Length Assumptions:** Packet headers use native host byte order (valid because all three processes run on `127.0.0.1` on the same machine per specification; cross-architecture network deployment would add `htonl`/`ntohl`). Endpoint CLI filename buffers are fixed at `char[100]`, which `run_one.sh` enforces and mitigates via relative paths (`< 96` chars).

---

## 9. Division of Work & AI Use Statement

### 9.1 Division of Work

Both team members (**Abdulvahab Burro — `150250042`** and **Ahmet Yasir Göktepe — `150220036`**) collaborated on shared contracts (packet header, port map, CSV log schemas, metric definitions) and cross-reviewed each other's modules:

| Area / Deliverable | Primary Owner | Reviewer | Summary of Contributions |
|---|---|---|---|
| Binary packet format, endpoint CLI & socket helpers (`common_folder/packet.h`, `utilities.[ch]`, `*_config.[ch]`, `*_helpers.[ch]`) | **Abdulvahab Burro (`150250042`)** | **Ahmet Yasir Göktepe (`150220036`)** | Packed 11-byte header, RFC 6298 RTO estimator, socket timeout/linger helpers. |
| ARQ Senders & Receivers (`SW_*`, `GBN_*`, `SR_*`, `sender.c`, `receiver.c`) | **Abdulvahab Burro (`150250042`)** | **Ahmet Yasir Göktepe (`150220036`)** | Stop-and-Wait, Go-Back-N, Selective Repeat state machines, reorder buffer, integration tests (`tests/test_arq_integration.sh`), plus joint SR queue-buildup deadline fix. |
| IEEE 802.3 CRC-32 & CSV Logger (`common_folder/crc32.[ch]`, `logger.[ch]`, `tests/test_crc32.c`) | **Ahmet Yasir Göktepe (`150220036`)** | **Abdulvahab Burro (`150250042`)** | Custom table-driven CRC-32 (`0xCBF43926`) and microsecond monotonic endpoint/emulator CSV loggers. |
| Full-Duplex Impairment Emulator (`emulator_folder/*`, `tests/test_emulator_unit.c`) | **Ahmet Yasir Göktepe (`150220036`)** | **Abdulvahab Burro (`150250042`)** | 12-stream `xoshiro256**` PRNG, `.scn` parser & per-packet actions, min-heap event queue, $L/R$ FIFO link, order-preserving jitter, all impairments, `pselect` loop. |
| Scenarios, Automation, Metrics, Theory & Plots (`scenarios/*`, `scripts/*`, `README.md`) | **Ahmet Yasir Göktepe (`150220036`)** | **Abdulvahab Burro (`150250042`)** | 18 `.scn` scenarios (incl. deterministic Exp 5), `run_one.sh`, 84-run `run_experiments.sh`, `logparse.py`, `metrics.py`, `theory.py`, `plots.py`. |
| Protocol Specification & Technical Report (`docs/protocol_spec.md`, `docs/report.md`) | **Abdulvahab Burro & Ahmet Yasir Göktepe** | **Abdulvahab Burro & Ahmet Yasir Göktepe** | State-machine spec, mathematical derivations, full 84-run 256 KiB execution, analysis, and reproducibility documentation. |

### 9.2 AI Use Statement

In accordance with Section 5 of the assignment specification, AI coding assistants (**ChatGPT** and **Google Gemini / Antigravity**) were used during development for debugging edge cases (such as `pselect`/timer deadline interactions, `-Wsign-compare` warnings, and Selective Repeat queue-buildup deadline adaptation), reviewing RFC 6298 / ARQ edge cases, assisting with Python `matplotlib` plotting boilerplate, and structuring documentation tables. All C protocol/emulator implementations, mathematical derivations, scenario designs, experimental runs, and SHA-256 verifications were inspected, executed, and validated end-to-end by both team members, who take full responsibility for the correctness, reproducibility, and originality of the submission.

---

## 10. Appendix: Reproducibility Guide

Every run directory (`runs/exp1/*` .. `runs/exp5/*`) stores its exact `params.json`, `scenario.scn`, `sender.csv`, `receiver.csv`, `emulator.csv`, `sha256.json`, and `metrics.json`.

### 10.1 Clean Build, Unit Tests & Integration Checks

```bash
make clean && make check
```

### 10.2 Full 84-Run 256 KiB Experiment Suite & Plot Regeneration

```bash
# Re-execute all 84 runs across Experiments 1-5 with fixed seeds (101, 202, 303, 404, 505)
./scripts/run_experiments.sh all

# Recompute summary tables (results_summary.csv, results_summary.md) and all 6 PNG figures from logs
python3 scripts/analysis/plots.py runs --out-dir runs/plots

# Print analytical values for Experiments 1, 2, 3, and 5
python3 scripts/analysis/theory.py
```

### 10.3 Deterministic Seed Verification

Re-running `exp2/SR_loss5` (`seed = 202`) and `exp5/GBN_k3_W8` (`seed = 505`) independently produced **100% identical emulator impairment event sequences** (`15/15` identical `DROP_LOSS` packet/sequence decisions in `SR_loss5` and `8/8` identical `ACTION_DROP` decisions in `GBN_k3_W8`, reproducing the exact same corrupted `270,336`-byte SHA-256 `8a56bfaba66a80fa...`). Complete raw summary metrics for all 84 runs are archived in [runs/plots/results_summary.md](../runs/plots/results_summary.md) and [runs/plots/results_summary.csv](../runs/plots/results_summary.csv).

### 10.4 Complete 84-Run Raw Metrics Summary

| Exp | Run ID | Protocol | $W$ | $k$ | Seed | Time (s) | Goodput (kbps) | Retrans (%) | Link Util (%) | Mean RTT (ms) | Timeouts | SHA-256 |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `exp1` | `SW_W1_k7` | `STOP_AND_WAIT` | 1 | 7 | 101 | 12.5370 | 167.28 | 0.00 | 16.91 | 48.92 | 0 | MATCH |
| `exp1` | `GBN_W1_k7` | `GO_BACK_N` | 1 | 7 | 101 | 12.5224 | 167.47 | 0.00 | 16.93 | 48.86 | 0 | MATCH |
| `exp1` | `GBN_W2_k7` | `GO_BACK_N` | 2 | 7 | 101 | 6.2733 | 334.30 | 0.00 | 33.79 | 48.92 | 0 | MATCH |
| `exp1` | `GBN_W4_k7` | `GO_BACK_N` | 4 | 7 | 101 | 3.1544 | 664.83 | 0.00 | 67.20 | 49.03 | 0 | MATCH |
| `exp1` | `GBN_W8_k7` | `GO_BACK_N` | 8 | 7 | 101 | 2.1607 | 970.60 | 0.00 | 98.10 | 66.56 | 0 | MATCH |
| `exp1` | `GBN_W16_k7` | `GO_BACK_N` | 16 | 7 | 101 | 2.1606 | 970.64 | 0.00 | 98.11 | 131.12 | 0 | MATCH |
| `exp1` | `GBN_W32_k7` | `GO_BACK_N` | 32 | 7 | 101 | 2.1605 | 970.69 | 0.00 | 98.11 | 253.99 | 0 | MATCH |
| `exp1` | `SR_W1_k7` | `SELECTIVE` | 1 | 7 | 101 | 12.5706 | 166.83 | 0.00 | 16.86 | 49.05 | 0 | MATCH |
| `exp1` | `SR_W2_k7` | `SELECTIVE` | 2 | 7 | 101 | 6.2910 | 333.36 | 0.00 | 33.69 | 49.06 | 0 | MATCH |
| `exp1` | `SR_W4_k7` | `SELECTIVE` | 4 | 7 | 101 | 3.1673 | 662.12 | 0.00 | 66.92 | 49.22 | 0 | MATCH |
| `exp1` | `SR_W8_k7` | `SELECTIVE` | 8 | 7 | 101 | 2.1604 | 970.73 | 0.00 | 98.12 | 66.55 | 0 | MATCH |
| `exp1` | `SR_W16_k7` | `SELECTIVE` | 16 | 7 | 101 | 2.1605 | 970.66 | 0.00 | 98.11 | 131.10 | 0 | MATCH |
| `exp1` | `SR_W32_k7` | `SELECTIVE` | 32 | 7 | 101 | 2.1687 | 967.00 | 0.39 | 97.74 | 254.96 | 1 | MATCH |
| `exp2` | `SW_loss0` | `STOP_AND_WAIT` | 1 | 7 | 202 | 12.5709 | 166.83 | 0.00 | 16.86 | 49.06 | 0 | MATCH |
| `exp2` | `SW_loss5` | `STOP_AND_WAIT` | 1 | 7 | 202 | 14.2220 | 147.46 | 5.54 | 14.90 | 48.95 | 15 | MATCH |
| `exp2` | `SW_loss10` | `STOP_AND_WAIT` | 1 | 7 | 202 | 15.6055 | 134.39 | 9.54 | 13.58 | 49.02 | 27 | MATCH |
| `exp2` | `GBN_loss0` | `GO_BACK_N` | 16 | 7 | 202 | 2.1605 | 970.68 | 0.00 | 98.11 | 131.10 | 0 | MATCH |
| `exp2` | `GBN_loss5` | `GO_BACK_N` | 16 | 7 | 202 | 12.5596 | 166.98 | 42.86 | 16.88 | 129.77 | 13 | MATCH |
| `exp2` | `GBN_loss10` | `GO_BACK_N` | 16 | 7 | 202 | 106.0331 | 19.78 | 62.57 | 2.00 | 116.98 | 28 | MATCH |
| `exp2` | `SR_loss0` | `SELECTIVE` | 16 | 7 | 202 | 2.1603 | 970.76 | 0.00 | 98.12 | 131.09 | 0 | MATCH |
| `exp2` | `SR_loss5` | `SELECTIVE` | 16 | 7 | 202 | 4.3809 | 478.71 | 5.54 | 48.38 | 111.79 | 15 | MATCH |
| `exp2` | `SR_loss10` | `SELECTIVE` | 16 | 7 | 202 | 7.5162 | 279.02 | 9.54 | 28.20 | 101.89 | 27 | MATCH |
| `exp3` | `SW_W1_d20` | `STOP_AND_WAIT` | 1 | 7 | 303 | 12.5581 | 167.00 | 0.00 | 16.88 | 49.00 | 0 | MATCH |
| `exp3` | `SW_W1_d50` | `STOP_AND_WAIT` | 1 | 7 | 303 | 27.9399 | 75.06 | 0.00 | 7.59 | 109.08 | 0 | MATCH |
| `exp3` | `SW_W1_d100` | `STOP_AND_WAIT` | 1 | 7 | 303 | 53.6006 | 39.13 | 0.00 | 3.96 | 209.31 | 0 | MATCH |
| `exp3` | `SW_W1_d200` | `STOP_AND_WAIT` | 1 | 7 | 303 | 104.9016 | 19.99 | 0.00 | 2.02 | 409.68 | 0 | MATCH |
| `exp3` | `SR_W16_d20` | `SELECTIVE` | 16 | 7 | 303 | 2.1616 | 970.20 | 0.00 | 98.06 | 131.09 | 0 | MATCH |
| `exp3` | `SR_W16_d50` | `SELECTIVE` | 16 | 7 | 303 | 2.2232 | 943.29 | 0.00 | 95.34 | 134.83 | 0 | MATCH |
| `exp3` | `SR_W16_d100` | `SELECTIVE` | 16 | 7 | 303 | 3.6148 | 580.16 | 0.00 | 58.64 | 218.77 | 0 | MATCH |
| `exp3` | `SR_W16_d200` | `SELECTIVE` | 16 | 7 | 303 | 6.9692 | 300.92 | 0.00 | 30.41 | 424.54 | 0 | MATCH |
| `exp3` | `SR_W64_d20` | `SELECTIVE` | 64 | 7 | 303 | 2.1615 | 970.24 | 0.00 | 98.07 | 475.01 | 0 | MATCH |
| `exp3` | `SR_W64_d50` | `SELECTIVE` | 64 | 7 | 303 | 2.2231 | 943.36 | 0.00 | 95.35 | 489.99 | 0 | MATCH |
| `exp3` | `SR_W64_d100` | `SELECTIVE` | 64 | 7 | 303 | 2.3259 | 901.65 | 0.00 | 91.13 | 515.37 | 0 | MATCH |
| `exp3` | `SR_W64_d200` | `SELECTIVE` | 64 | 7 | 303 | 2.5368 | 826.71 | 0.00 | 83.56 | 566.75 | 0 | MATCH |
| `exp4` | `SW_ackloss5` | `STOP_AND_WAIT` | 1 | 7 | 404 | 14.3036 | 146.62 | 5.88 | 14.82 | 48.91 | 16 | MATCH |
| `exp4` | `SW_corrupt5` | `STOP_AND_WAIT` | 1 | 7 | 404 | 15.6272 | 134.20 | 7.58 | 13.56 | 48.98 | 21 | MATCH |
| `exp4` | `SW_duplicate5` | `STOP_AND_WAIT` | 1 | 7 | 404 | 12.5513 | 167.09 | 0.00 | 16.89 | 48.98 | 0 | MATCH |
| `exp4` | `SW_reorder5` | `STOP_AND_WAIT` | 1 | 7 | 404 | 14.1526 | 148.18 | 0.00 | 14.98 | 55.21 | 0 | MATCH |
| `exp4` | `GBN_ackloss5` | `GO_BACK_N` | 16 | 7 | 404 | 2.1603 | 970.78 | 0.00 | 98.12 | 130.40 | 0 | MATCH |
| `exp4` | `GBN_corrupt5` | `GO_BACK_N` | 16 | 7 | 404 | 6.1118 | 343.13 | 38.90 | 34.68 | 128.84 | 12 | MATCH |
| `exp4` | `GBN_duplicate5` | `GO_BACK_N` | 16 | 7 | 404 | 2.1602 | 970.81 | 0.00 | 98.12 | 131.09 | 0 | MATCH |
| `exp4` | `GBN_reorder5` | `GO_BACK_N` | 16 | 7 | 404 | 38.6628 | 54.24 | 48.39 | 5.48 | 128.57 | 15 | MATCH |
| `exp4` | `SR_ackloss5` | `SELECTIVE` | 16 | 7 | 404 | 5.1666 | 405.91 | 5.88 | 41.03 | 117.95 | 16 | MATCH |
| `exp4` | `SR_corrupt5` | `SELECTIVE` | 16 | 7 | 404 | 6.1321 | 341.99 | 7.58 | 34.57 | 114.92 | 21 | MATCH |
| `exp4` | `SR_duplicate5` | `SELECTIVE` | 16 | 7 | 404 | 2.1605 | 970.66 | 0.00 | 98.11 | 131.10 | 0 | MATCH |
| `exp4` | `SR_reorder5` | `SELECTIVE` | 16 | 7 | 404 | 2.1604 | 970.72 | 0.00 | 98.11 | 131.12 | 0 | MATCH |
| `exp5` | `GBN_k3_W1` | `GO_BACK_N` | 1 | 3 | 505 | 68.9020 | 30.44 | 3.03 | 3.08 | 48.99 | 8 | MATCH |
| `exp5` | `GBN_k3_W2` | `GO_BACK_N` | 2 | 3 | 505 | 21.7172 | 96.57 | 3.03 | 9.76 | 49.12 | 4 | MATCH |
| `exp5` | `GBN_k3_W3` | `GO_BACK_N` | 3 | 3 | 505 | 7.3378 | 285.80 | 2.29 | 28.89 | 49.20 | 2 | MATCH |
| `exp5` | `GBN_k3_W4` | `GO_BACK_N` | 4 | 3 | 505 | 6.2746 | 334.23 | 3.03 | 33.78 | 49.18 | 2 | MATCH |
| `exp5` | `GBN_k3_W5` | `GO_BACK_N` | 5 | 3 | 505 | 3.5977 | 582.92 | 1.92 | 58.92 | 49.49 | 1 | MATCH |
| `exp5` | `GBN_k3_W6` | `GO_BACK_N` | 6 | 3 | 505 | 3.2369 | 647.89 | 2.29 | 65.48 | 50.39 | 1 | MATCH |
| `exp5` | `GBN_k3_W7` | `GO_BACK_N` | 7 | 3 | 505 | 3.1733 | 660.88 | 2.66 | 66.80 | 58.57 | 1 | MATCH |
| `exp5` | `GBN_k3_W8` | `GO_BACK_N` | 8 | 3 | 505 | 3.1893 | 657.56 | 3.03 | 66.46 | 66.19 | 1 | **FAIL** |
| `exp5` | `GBN_k4_W1` | `GO_BACK_N` | 1 | 4 | 505 | 150.0542 | 13.98 | 5.88 | 1.41 | 49.00 | 16 | MATCH |
| `exp5` | `GBN_k4_W2` | `GO_BACK_N` | 2 | 4 | 505 | 62.3744 | 33.62 | 5.88 | 3.40 | 49.11 | 8 | MATCH |
| `exp5` | `GBN_k4_W3` | `GO_BACK_N` | 3 | 4 | 505 | 29.9673 | 69.98 | 5.54 | 7.07 | 49.20 | 5 | MATCH |
| `exp5` | `GBN_k4_W4` | `GO_BACK_N` | 4 | 4 | 505 | 18.6419 | 112.50 | 5.88 | 11.37 | 49.36 | 4 | MATCH |
| `exp5` | `GBN_k4_W5` | `GO_BACK_N` | 5 | 4 | 505 | 9.7213 | 215.73 | 5.54 | 21.80 | 49.55 | 3 | MATCH |
| `exp5` | `GBN_k4_W6` | `GO_BACK_N` | 6 | 4 | 505 | 5.3098 | 394.96 | 4.48 | 39.92 | 50.39 | 2 | MATCH |
| `exp5` | `GBN_k4_W7` | `GO_BACK_N` | 7 | 4 | 505 | 5.2696 | 397.98 | 5.18 | 40.23 | 58.71 | 2 | MATCH |
| `exp5` | `GBN_k4_W8` | `GO_BACK_N` | 8 | 4 | 505 | 5.2117 | 402.39 | 5.88 | 40.67 | 67.14 | 2 | MATCH |
| `exp5` | `GBN_k4_W9` | `GO_BACK_N` | 9 | 4 | 505 | 3.2192 | 651.44 | 3.40 | 65.84 | 75.23 | 1 | MATCH |
| `exp5` | `GBN_k4_W10` | `GO_BACK_N` | 10 | 4 | 505 | 3.2152 | 652.25 | 3.76 | 65.93 | 83.70 | 1 | MATCH |
| `exp5` | `GBN_k4_W11` | `GO_BACK_N` | 11 | 4 | 505 | 3.2006 | 655.25 | 4.12 | 66.23 | 92.05 | 1 | MATCH |
| `exp5` | `GBN_k4_W12` | `GO_BACK_N` | 12 | 4 | 505 | 3.1789 | 659.70 | 4.48 | 66.68 | 101.03 | 1 | MATCH |
| `exp5` | `GBN_k4_W13` | `GO_BACK_N` | 13 | 4 | 505 | 3.1927 | 656.87 | 4.83 | 66.39 | 109.95 | 1 | MATCH |
| `exp5` | `GBN_k4_W14` | `GO_BACK_N` | 14 | 4 | 505 | 3.1864 | 658.15 | 5.18 | 66.52 | 118.85 | 1 | MATCH |
| `exp5` | `GBN_k4_W15` | `GO_BACK_N` | 15 | 4 | 505 | 3.1862 | 658.21 | 5.54 | 66.53 | 127.70 | 1 | MATCH |
| `exp5` | `GBN_k4_W16` | `GO_BACK_N` | 16 | 4 | 505 | 3.1756 | 660.40 | 5.88 | 66.75 | 132.41 | 1 | **FAIL** |
| `exp5` | `SR_k3_W1` | `SELECTIVE` | 1 | 3 | 505 | 13.5413 | 154.87 | 0.39 | 15.65 | 48.83 | 1 | MATCH |
| `exp5` | `SR_k3_W2` | `SELECTIVE` | 2 | 3 | 505 | 7.3218 | 286.43 | 0.39 | 28.95 | 48.92 | 1 | MATCH |
| `exp5` | `SR_k3_W3` | `SELECTIVE` | 3 | 3 | 505 | 5.2699 | 397.95 | 0.39 | 40.22 | 49.17 | 1 | MATCH |
| `exp5` | `SR_k3_W4` | `SELECTIVE` | 4 | 3 | 505 | 4.1635 | 503.70 | 0.39 | 50.91 | 49.19 | 1 | MATCH |
| `exp5` | `SR_k3_W5` | `SELECTIVE` | 5 | 3 | 505 | 3.5964 | 583.12 | 0.39 | 58.94 | 49.58 | 1 | **FAIL** |
| `exp5` | `SR_k4_W1` | `SELECTIVE` | 1 | 4 | 505 | 13.5828 | 154.40 | 0.39 | 15.61 | 48.87 | 1 | MATCH |
| `exp5` | `SR_k4_W2` | `SELECTIVE` | 2 | 4 | 505 | 7.3408 | 285.69 | 0.39 | 28.88 | 49.02 | 1 | MATCH |
| `exp5` | `SR_k4_W3` | `SELECTIVE` | 3 | 4 | 505 | 5.2584 | 398.82 | 0.39 | 40.31 | 49.15 | 1 | MATCH |
| `exp5` | `SR_k4_W4` | `SELECTIVE` | 4 | 4 | 505 | 4.1822 | 501.45 | 0.39 | 50.68 | 49.34 | 1 | MATCH |
| `exp5` | `SR_k4_W5` | `SELECTIVE` | 5 | 4 | 505 | 3.5989 | 582.71 | 0.39 | 58.90 | 49.68 | 1 | MATCH |
| `exp5` | `SR_k4_W6` | `SELECTIVE` | 6 | 4 | 505 | 3.1880 | 657.83 | 0.39 | 66.49 | 50.57 | 1 | MATCH |
| `exp5` | `SR_k4_W7` | `SELECTIVE` | 7 | 4 | 505 | 3.1765 | 660.22 | 0.39 | 66.73 | 58.81 | 1 | MATCH |
| `exp5` | `SR_k4_W8` | `SELECTIVE` | 8 | 4 | 505 | 3.1827 | 658.92 | 0.39 | 66.60 | 66.97 | 1 | MATCH |
| `exp5` | `SR_k4_W9` | `SELECTIVE` | 9 | 4 | 505 | 3.1878 | 657.86 | 0.39 | 66.49 | 75.10 | 1 | **FAIL** |
