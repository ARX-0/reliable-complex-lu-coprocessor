# Frame protocol

All streams are 32-bit AXI4-Stream (`ap_axis<32,0,0,2>`: data, keep, strb, last, dest). The kernel
ignores `dest` on input and drives `dest = 0`. Floats travel as their IEEE-754 bit patterns.

| Stream | Direction | Words | Layout |
|---|---|---|---|
| `Config_in` | PS to IP | 2 | word 0: `n` (raw uint32, clamped to 1..16); word 1: `eps` (f32 bits), TLAST |
| `A_stream` | PS to IP | `2 n^2` | `n^2` real words (row-major), then `n^2` imaginary words, TLAST on the last |
| `LU_stream` | IP to PS | `2 n^2` | packed LU, same layout; TLAST on the last word |
| `PS_AWARE_out` | IP to PS | 3 | `u_min_sq` (f32), `u_max_sq` (f32), `sing_flag` (uint32 0/1), TLAST |

Frame lengths: **in = 2 + 2n^2 words** (config + matrix), **out = 3 + 2n^2 words** (report + LU).
Swapping the two `Config_in` words makes the IP clamp `n` to 1 and breaks the DMA lengths.

Packed LU (Doolittle, no pivoting): `LU[i][j] = L[i][j]` for `i > j` (unit L diagonal implied),
`LU[i][j] = U[i][j]` for `i <= j`.

## Control port

AXI-Lite carries only the block-level control (`ap_ctrl`: `ap_start`, `ap_done`, `ap_idle`,
`ap_ready`). There are no scalar registers; `n` and `eps` travel in the config stream.

## DMA wiring (PYNQ-Z2 block design)

| Block | Base | Mode | Streams |
|---|---|---|---|
| `axi_dma_0` | `0x41E00000` | scatter-gather, descriptors via `S_AXI_HP2` | MM2S to `A_stream`; `LU_stream` to S2MM |
| `axi_dma_1` | `0x81E00000` | simple | MM2S to `Config_in`; `PS_AWARE_out` to S2MM |
| `lup_accel_0` | `0x40000000` | AXI-Lite | `ap_ctrl` only |

## Ordering rule (deadlock hazard)

`store_lu` writes `PS_AWARE_out` before `LU_stream`. If either S2MM channel is not armed when the IP
emits, the stream stalls forever. The driver arms **both** receive channels before `ap_start` and
before pushing any data, and bounds every poll so a protocol bug shows up as a named timeout.
The SG descriptor ring (`0x10000000`) is mapped uncached because descriptors are fetched over HP2
without cache coherency.
