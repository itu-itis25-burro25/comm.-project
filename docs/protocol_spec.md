# BLG 337E — Project 1: Reliable Data Transfer Protocol Specification

**Course:** BLG 337E — Principles of Computer Communications (Istanbul Technical University)  
**Team Members:** Abdulvahab Burro (`150250042`) & Ahmet Yasir Göktepe (`150220036`)

---

## 1. Architectural Overview

The reliable file transfer system consists of three independent user-space POSIX C processes (`sender`, `emulator`, `receiver`) communicating strictly via UDP datagrams over the IPv4 loopback interface (`127.0.0.1`):

```mermaid
flowchart LR
    S["Sender (ephemeral UDP port)"] -- "DATA / FIN (127.0.0.1:5000)" --> E["Full-Duplex Impairment Emulator"]
    E -- "DATA / FIN (127.0.0.1:7000)" --> R["Receiver (127.0.0.1:7000)"]
    R -- "ACK (127.0.0.1:8000)" --> E
    E -- "ACK (to Sender ephemeral port)" --> S
```

* **Unidirectional Data Flow:** Application payload flows exclusively from `sender` to `receiver`. The `receiver` transmits only fixed-size `ACK` control frames (zero payload).
* **Complete Endpoint Isolation:** `sender` and `receiver` never exchange packets directly in emulated runs; every forward (`S2R`) and reverse (`R2S`) datagram traverses separate independent FIFO serialization queues, propagation-delay pipes, and probabilistic/deterministic impairment stages inside `emulator`.

---

## 2. Binary Packet Format & Error Detection

### 2.1 Fixed-Size Binary Header (`common_folder/packet.h`)

Every UDP datagram begins with a packed 11-byte binary header (`__attribute__((packed))`), followed by `0..MAX_PAYLOAD_SIZE` (`0..1400`, baseline `1024`) payload bytes:

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|     type      |                  seq_num                      |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  seq_num (ctd)|        payload_length         |   checksum    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   checksum (continued)        |  payload ...  |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Byte Offset | Size (Bytes) | C Type | Field | Semantics & Justification |
|---:|---:|---|---|---|
| `0` | `1` | `uint8_t` | `type` | Frame type: `DATA_PACKET = 0`, `ACK_PACKET = 1`, `FIN_PACKET = 2`. |
| `1` | `4` | `uint32_t` | `seq_num` | Sequence number (`DATA`/`FIN`) or acknowledgment number (`ACK`), reduced modulo $2^k$ ($3 \le k \le 8$). Fixed 32-bit width keeps header layout invariant across all runtime $k$ values. |
| `5` | `2` | `uint16_t` | `payload_length` | Number of valid payload bytes following the header (`1..1024` for `DATA_PACKET`, `0` for `ACK_PACKET` and `FIN_PACKET`). Detects truncated or padded datagrams. |
| `7` | `4` | `uint32_t` | `checksum` | Custom IEEE 802.3 CRC-32 computed over the 11-byte header (with `checksum` zeroed) concatenated with the `payload_length` payload bytes. |

### 2.2 Design Justifications

1. **`FIN_PACKET` Control Type (`type = 2`):** A dedicated zero-payload `FIN_PACKET` carrying the next sequence number `(last_data_seq + 1) mod 2^k` cleanly signals end-of-file even when the input file size is an exact integer multiple of `max_payload` (such as the 256 KiB baseline `262,144 = 256 × 1,024` bytes) without overloading `DATA_PACKET` or requiring an extra flags byte.
2. **Byte Order:** Because all three processes execute on the same Linux host over `127.0.0.1` (`BLG337E Project 1`, Section 2), fixed-width C integer fields (`uint8_t`, `uint16_t`, `uint32_t`) inside a packed structure share identical native little-endian representation across `sender`, `emulator`, and `receiver`.
3. **Custom IEEE 802.3 CRC-32 (`common_folder/crc32.c`):**
   * UDP's transport checksum is calculated over the datagram *transmitted by the emulator's socket*, so any single-bit flip injected in user space by `emulator` before `sendto()` receives a valid kernel UDP checksum and is invisible to the OS network stack.
   * Our table-driven CRC-32 uses the reflected IEEE 802.3 polynomial `0xEDB88320` (normal form `0x04C11DB7`), initial register `0xFFFFFFFF`, reflected input/output, and final XOR `0xFFFFFFFF`.
   * On transmission (`setCRC32_to_packet`), `header.checksum` is set to `0`, CRC-32 is computed over all `11 + payload_length` bytes, and written into `header.checksum`.
   * On reception (`isPacket_CRC32_valid`), `header.checksum` is saved, temporarily zeroed, and compared against the recomputed CRC-32 after structural length bounds (`recv_bytes == 11 + payload_length`) are verified.
   * Verified against the IEEE 802.3 check value `crc32("123456789", 9) == 0xCBF43926` and exhaustive single-bit error injection (`888/888` bit flips detected in `tests/test_crc32.c`).

---

## 3. Sequence-Number Arithmetic ($2^k$)

Both endpoints accept runtime bit width $k \in [3, 8]$, defining modulus $M = 2^k \in \{8, 16, 32, 64, 128, 256\}$:

* **Forward modular offset:** $\text{offset}(a, b) = (a - b + M) \bmod M$, giving the forward distance from window base $b$ to sequence number $a$.
* **Backward modular distance (Selective Repeat receiver):** $\text{back}(a, b) = (b - a + M) \bmod M$, measuring how far behind `exp_seq` ($b$) a recently delivered duplicate packet $a$ lies.
* **Non-Aborting Window Warning:** When $W$ exceeds the safe sequence-space bound ($W > 2^k - 1$ for GBN, $W > 2^{k-1}$ for SR), the sender emits a `WARNING` to `stderr` rather than exiting, allowing Experiment 5 to execute and demonstrate wrap-around aliasing.

---

## 4. ARQ Protocol State Machines

### 4.1 Stop-and-Wait (`STOP_AND_WAIT`, $W = 1$)

* **Sender (`sender_folder/SW_helpers.c`):** Transmits one `DATA_PACKET` (or final `FIN_PACKET`) with `seq_num` (`0..2^k-1`) and blocks in `wait_for_ack()` until either a valid `ACK_PACKET` with `ack.seq_num == seq_num` arrives or `deadline = send_time + rto` expires. Stale ACKs (`ack.seq_num != seq_num`) and corrupt ACKs are logged (`EV_AKC_STALE` / `EV_ACK_CORRUPT`) and ignored without resetting the remaining deadline.
* **Receiver (`receiver_folder/SW_receiver.c`):** Maintains `exp_seq`. Valid `DATA_PACKET` with `seq == exp_seq` is written to disk, `exp_seq` advances `(exp_seq + 1) mod 2^k`, and `ACK(seq)` is sent. Any other valid `DATA_PACKET` is logged as `EV_REVC_DUP` and re-acknowledged with `ACK(seq)` so lost ACKs never deadlock the sender. Upon `FIN_PACKET` with `seq == exp_seq`, receiver sends `ACK(fin_seq)` and enters `linger_and_reack__fin()` for `linger_duration` seconds.

```mermaid
flowchart LR
    Start((" ")) --> ReadChunk["ReadChunk"]
    ReadChunk -- "fread > 0 / send DATA(seq), start timer" --> WaitData["WaitACK_Data"]
    ReadChunk -- "EOF / send FIN(seq), start timer" --> WaitFIN["WaitACK_FIN"]
    WaitData -- "valid ACK(seq) / update RTT (if !retrans),<br/>seq = (seq+1) mod 2^k" --> ReadChunk
    WaitData -- "• corrupt or stale ACK -> ignore<br/>• timeout -> RTO *= 2, resend DATA(seq)" --> WaitData
    WaitFIN -- "timeout / RTO *= 2, resend FIN(seq)" --> WaitFIN
    WaitFIN -- "valid ACK(seq) or retries > max_retries" --> Done(((" ")))
```

### 4.2 Go-Back-N (`GO_BACK_N`, Cumulative ACK, $1 \le W \le 2^k - 1$)

* **Sender (`sender_folder/GBN_sender.c`):**
  * Maintains circular window buffer of size $W$ spanning `[base_seq, (base_seq + elements_in_window - 1) mod 2^k]` and a **single retransmission timer** (`timer_start`) tracking the oldest unacknowledged packet `base_seq`.
  * **Cumulative ACK Semantics:** `ACK(ack_seq)` is in-window iff `diff = (ack_seq - base_seq + M) mod M < elements_in_window`. It cumulatively acknowledges `acked_count = diff + 1` packets (`base_seq .. ack_seq`), slides `base_seq = (ack_seq + 1) mod M`, updates RFC 6298 RTT/RTO from `buffer[acked]` if `!acked->retransmitted` (Karn's rule), and restarts `timer_start` if unacknowledged packets remain.
  * **Timeout Action:** When `now >= timer_start + rto`, logs `EV_TIMEOUT(base_seq)`, doubles `rto = min(2 * rto, max_rto)`, marks all `elements_in_window` packets with `retransmitted = true`, and retransmits the entire active window in order.
* **Receiver (`receiver_folder/GBN_receiver.c`):**
  * Accepts **only** in-order packets (`seq_num == exp_seq`), writes payload immediately to disk, sends `ACK(seq_num)`, sets `got_any = true`, and increments `exp_seq = (exp_seq + 1) mod M`.
  * Any out-of-order or duplicate packet (`seq_num != exp_seq`) is discarded (`EV_REVC_DUP`); if `got_any == true`, receiver re-sends cumulative `ACK((exp_seq - 1 + M) mod M)` (the last contiguous in-order sequence number). Suppressing duplicate ACKs when `got_any == false` prevents falsely acknowledging sequence `2^k - 1` when packet `0` is lost!

```mermaid
flowchart LR
    Start((" ")) --> Fill["FillWindow"]
    Fill -- "window < W & !EOF /<br/>send DATA/FIN(next_seq), start timer if base" --> Wait["WaitEvent"]
    Wait -- "ACK(a) in window / slide base to (a+1) mod 2^k,<br/>update RTT (if !retrans), restart timer" --> Fill
    Wait -- "• corrupt or stale ACK -> ignore<br/>• timer >= RTO -> RTO *= 2, mark & resend [base..next-1]" --> Wait
    Fill -- "EOF sent & elements_in_window == 0" --> Done(((" ")))
```

### 4.3 Selective Repeat (`SELECTIVE`, Individual ACK, $1 \le W \le 2^{k-1}$)

* **Sender (`sender_folder/SR_sender.c`):**
  * Maintains per-packet window slots with `first_send_time`, `retransmitted`, `has_acked`, `retries`, and individual `deadline`.
  * **Selective ACK:** `ACK(ack_seq)` with `offset = (ack_seq - base_seq + M) mod M < elements_in_window` marks only that single slot `has_acked = true`. If `!s->retransmitted`, updates RFC 6298 `SRTT`/`RTTVAR`/`RTO` and extends un-retransmitted in-flight deadlines to `max(deadline, first_send_time + rto)` so packets queued behind an initial window burst do not prematurely expire while `RTO` adapts upward to queuing delay.
  * **Window Slide:** Advances `base_seq` past all contiguous `has_acked == true` slots at the head of the window.
  * **Selective Timeout:** Computes `earliest = min(s->deadline)` over unacknowledged slots; after waking from `wait_for_any_ack`, retransmits **only** slots with `!s->has_acked && s->deadline <= now`, doubling `rto` at most once per timeout round.
* **Receiver (`receiver_folder/SR_receiver.c`):**
  * Allocates a circular reorder buffer of $W$ slots anchored at `exp_seq`:
    1. **Forward Receive Window (`offset = (seq - exp_seq + M) mod M < W`):** Buffers new packet in `slot[(base_index + offset) mod W]`, sends individual `ACK(seq)`, and flushes any contiguous valid prefix starting at `exp_seq` to disk (halting at `FIN_PACKET`).
    2. **Backward Re-ACK Window (`1 <= back = (exp_seq - seq + M) mod M <= W`):** Packet was already delivered earlier; logs `EV_REVC_DUP` and re-sends `ACK(seq)` so lost ACKs do not stall the sender's window base.
    3. **Outside Both Windows:** Silently ignored.
  * **Post-FIN Linger (`sr_linger`):** After `FIN_PACKET` is delivered in order, receiver listens for `linger_duration` seconds and individually re-ACKs any valid duplicate `DATA` or `FIN` packet that arrives.

```mermaid
flowchart LR
    Start((" ")) --> FillSR["FillWindow (Sender)"]
    FillSR -- "slots < W & !EOF /<br/>send DATA/FIN(seq), deadline = now + RTO" --> PollSR["WaitAnyACK / EarliestDeadline"]
    PollSR -- "ACK(s) in window & head contiguous /<br/>mark acked, update RTT (if !retrans), slide base" --> FillSR
    PollSR -- "• non-base ACK(s) -> mark slot acked<br/>• slot deadline <= now -> RTO *= 2, resend expired slot(s)" --> PollSR
    FillSR -- "EOF sent & all slots acked" --> DoneSR(((" ")))
```

```mermaid
flowchart LR
    StartR((" ")) --> Active["ActiveReceive (Receiver)"]
    Active -- "• CRC fail -> log RECV_CORRUPT, drop<br/>• offset < W -> store slot, ACK(seq), flush contiguous<br/>• 1 <= back <= W -> log RECV_DUP, re-send ACK(seq)" --> Active
    Active -- "contiguous flush reaches FIN /<br/>ACK(fin), fflush(file)" --> Linger["Linger (sr_linger)"]
    Linger -- "valid duplicate DATA or FIN /<br/>re-send individual ACK(seq)" --> Linger
    Linger -- "linger_duration expires" --> DoneR(((" ")))
```

---

## 5. Receiver Behaviour Summary Table

| Incoming Datagram Condition | Stop-and-Wait (`SW`) | Go-Back-N (`GBN`) | Selective Repeat (`SR`) |
|---|---|---|---|
| Truncated / malformed / CRC-32 mismatch | Drop, log `RECV_CORRUPT`, send nothing | Drop, log `RECV_CORRUPT`, send nothing | Drop, log `RECV_CORRUPT`, send nothing |
| In-order `DATA` (`seq == exp_seq`) | Write to file, `exp_seq++`, send `ACK(seq)` | Write to file, `exp_seq++`, `got_any=1`, send `ACK(seq)` | Store & flush contiguous prefix to file, advance `exp_seq`, send `ACK(seq)` |
| Out-of-order `DATA` inside `[exp_seq+1 .. exp_seq+W-1]` | N/A ($W=1$) | Discard (`RECV_DUP`); if `got_any`, re-send `ACK(exp_seq-1)` | Buffer in slot (if new) or log `RECV_DUP`, send individual `ACK(seq)` |
| Already-delivered duplicate `DATA` in `[exp_seq-W .. exp_seq-1]` | Log `RECV_DUP`, re-send `ACK(seq)` | Discard (`RECV_DUP`); if `got_any`, re-send `ACK(exp_seq-1)` | Log `RECV_DUP`, re-send individual `ACK(seq)` |
| `FIN_PACKET` at `exp_seq` (all prior DATA delivered) | Log `FIN_RECV`, send `ACK(fin)`, linger & re-ACK `FIN` | Log `FIN_RECV`, send `ACK(fin)`, linger & re-ACK `FIN` | Buffer `FIN`, flush prior DATA, deliver `FIN`, enter `sr_linger` |
| `FIN_PACKET` out-of-order (`offset < W`, prior DATA missing) | Ignored until `seq == exp_seq` | Discarded (`RECV_DUP`), re-send `ACK(exp_seq-1)` | Buffered in `FIN`'s slot + `ACK(fin)` sent; file stays open until missing DATA arrives |

---

## 6. Adaptive RTO Estimator (`common_folder/utilities.c`)

Fixed timeouts are strictly avoided. All three ARQ senders share the **RFC 6298** estimator paired with **Karn's Rule** and **exponential backoff**:

1. **Initialization (prior to first valid RTT sample):**
   $$\text{RTO}_{\text{init}} = 1.0\text{ s}, \qquad \text{SRTT} = \text{unset}$$
2. **First Unambiguous Sample $M$ (`!retransmitted`):**
   $$\text{SRTT} \leftarrow M, \qquad \text{RTTVAR} \leftarrow \frac{M}{2}, \qquad \text{RTO} \leftarrow \text{clamp}(\text{SRTT} + 4\,\text{RTTVAR},\; \text{RTO}_{\min},\; \text{RTO}_{\max})$$
3. **Subsequent Unambiguous Samples $M$ ($\alpha = \frac{1}{8},\; \beta = \frac{1}{4}$):**
   $$\text{RTTVAR} \leftarrow \frac{3}{4}\,\text{RTTVAR} + \frac{1}{4}\,|\text{SRTT} - M|, \qquad \text{SRTT} \leftarrow \frac{7}{8}\,\text{SRTT} + \frac{1}{8}\,M$$
   $$\text{RTO} \leftarrow \min\!\Big(\text{RTO}_{\max},\; \max\!\big(\text{RTO}_{\min},\; \text{SRTT} + 4\,\text{RTTVAR}\big)\Big)$$
4. **Karn's Rule:** Every slot/packet carries a boolean `retransmitted` flag. Once a packet is retransmitted upon timeout, `retransmitted` is set to `true` and its subsequent `ACK` is **never** passed to `update_RTT_estimator()`, preventing the ambiguity between an `ACK` for the original transmission and an `ACK` for the retransmission from corrupting `SRTT`.
5. **Exponential Backoff & Bounds:** Each timeout doubles $\text{RTO} \leftarrow \min(2 \cdot \text{RTO},\; \text{RTO}_{\max})$ (with automated runs using $\text{RTO}_{\min} = 0.10\text{ s}$ and $\text{RTO}_{\max} = 10.0\text{ s}$ to accommodate propagation delays from $20\text{ ms}$ to $200\text{ ms}$ plus queuing and consecutive losses without premature failure or excessive idle stalls).
