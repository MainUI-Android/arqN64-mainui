# Test ROM results

State at commit 9cdb2a8 (2026-10-17). Reference emulator: parallel-n64 with the cxd4 RSP and the Angrylion RDP.

## Suites

| Suite | ROMs | Result |
|---|---|---|
| Dillon's n64-tests (CPU) | 26 | 26 pass |
| pdrome n64-asm-timing, CPU timing (NTSC) | 1 (42 instructions) | every count within ~0.5% of hardware; the test needs exact equality, so it still prints FAIL |
| Peter Lemon N64 (expected-result PNGs) | 408 (371 with a PNG) | see below |
| Peter Lemon COP0Register, Exceptions/Trap | 2 | pass |
| Peter Lemon PI DMA alignment (4 ROMs, 2026-12-22) | 4 | as in his screenshots at lle, hle and fle, where the first ROM's checks all pass; mle copies between the exact addresses, for hacks made on emulators, and fails some |
| Public-domain test and homebrew collection, rasky, meeq | 188 | all give a picture; 23 of them give none on the reference |

## snapper64 (RDP against hardware pictures)

HailToDodongo's snapper64 v1.0.0 (MIT) compares what the RDP drew, colour and coverage bits, with
pictures taken on a real N64: 6632 tests in 13 groups. `tools/snapper64.py` runs it; these are its
results on 2026-12-01 (from 82a4c56, with the GPU renderer's coverage model), in the Linux dev image
(Mesa llvmpipe for GL, lavapipe for Vulkan), the GPU renderer at its native scale.

| Group | Tests | CPU renderer | GPU renderer | GPU renderer, no framebuffer fetch |
|---|---|---|---|---|
| RAM 9th Bit - CPU->CPU | 4 | 0 | 0 | 0 |
| RAM 9th Bit - RDP->CPU | 32 | 0 | 0 | 0 |
| RDP Color-Combiner 1C | 11 | 11 | 11 | 11 |
| RDP Fill Mode Tri (Random) | 7 | 0 | 0 | 0 |
| RDP Fill Mode Tri (Sweep) | 2048 | 0 | 0 | 0 |
| RDP Rect No-Sync-Env 1C | 20 | 0 | 0 | 0 |
| RDP Rect No-Sync-Env 2C | 40 | 0 | 0 | 0 |
| RDP Rect No-Sync-Fill | 20 | 0 | 0 | 0 |
| RDP Rect-Tri - Slopes | 250 | 250 | 2 | 1 |
| RDP Test-Mode - Span R/W | 32 | 0 | 0 | 0 |
| RDP Test-Mode - Span Tri | 216 | 0 | 0 | 0 |
| RDP Tri Shape+CVG - Rotation | 3888 | 3888 | 3888 | 0 |
| RDP Undefined Shade 1C | 64 | 0 | 0 | 0 |
| Total | 6632 | 4149 | 3901 | 12 |

The CPU renderer is the same at lle, hle and fle. The GPU renderer is the same on GL and Vulkan at lle
and hle; at fle it passes 2 (Tri Shape) with framebuffer fetch and none without, as its CPU reads see
the GPU's pixels a field late by design.

Failing on both renderers: the RDRAM's hidden bits as the CPU reads them in the MI's EBus test mode
(not emulated); fill-mode triangles (the hardware draws them in 64-bit pieces with gaps and repeats);
an Env colour set without a pipe sync reaching the end of the rectangle before it (the RDP's
pipeline); the RDP's test mode (span buffer reads and writes); and the shade input of an unshaded
triangle (noise from its slopes on hardware, black here).

Failing on the GPU renderer only: shade a step off in places (the RDP steps it in fixed point: Span
Tri's pictures); edges whose slopes wrap (Rect-Tri's second picture); and, in 15 of Rect-Tri's first
pictures and one RDP->CPU picture, a pixel or so where the GPU's rasterizer and the RDP's first sample
disagree on a triangle without antialiasing. With framebuffer fetch the GPU renderer has the RDP's
coverage model at its native scale (glr.c, draw.frag): each triangle's eight samples a pixel from its
edges, antialiased pixels drawn where any is in and blended as the RDP blends them, and the coverage
kept in the image as cvg_dest says. Without it every pixel is written fully covered, and an
antialiased triangle's pixels are taken by their first sample.

## pdrome CPU timing ROM

The ROM counts loop iterations between two scanlines (a loop of four 1-cycle instructions and one VI register read). Hardware counts are in the ROM.

| Instruction | Hardware | arqN64 |
|---|---|---|
| ADD (and other 1-cycle ops) | 0xDB1C | 0xDB2C |
| DIV / DIVU | 0x5E71 | 0x5E4B |
| DDIV / DDIVU | 0x3EEC | 0x3EF5 |
| MULT / MULTU | 0xC344 | 0xC541 |
| DMULT / DMULTU | 0xB3B7 | 0xB353 |

Flat CPI 2 (the previous model) gave 0x4B222 for ADD.

## Peter Lemon, against his expected screenshots

The score is the mean difference of 64x48 thumbnails (0-255) between our picture and the PNG; the reference is scored the same way. Our pictures are 640x474 for 640x480 modes, which inflates the score on text screens, so the comparison with the reference matters more than the number.

| Folder | ROMs | as close as the reference or closer |
|---|---|---|
| RDP | 127 | 94 |
| CPUTest | 111 | 49 (most of the rest are text screens that pass; score skewed by the 474-line picture) |
| RSPTest | 56 | 25 (same) |
| RSP | 13 | 11 |
| CP1 | 12 | 12 |
| Compress | 12 | 10 |
| Video | 14 | 7 |
| others | 26 | 20 |

60 ROMs moved much closer after the RDP changes in 9cdb2a8 (1 slightly worse, a video's frame timing). The decode demos (I4, I8, GRB12/15/24) went from black to matching.

Textured triangles in copy mode (the three CopyTextureTriangle ROMs, 2026-12-22) are his pictures pixel for
pixel on the CPU renderer, the GPU renderer and the GPU RDP, on GL (llvmpipe) and Vulkan (lavapipe), at lle
and hle.

## Still failing

- LoadTLUT from 8- and 32-bit images: needs the full TMEM loading pipeline.
- Coverage and anti-aliasing (AlphaCoverage): not implemented.
- Reserved RSP vector opcodes (VADDB, VSUT, ...): cxd4 fails them too.
- YUV and LZ video demos: partly.
- COP0 Cause.CE starts at 3 on hardware; ours starts at 0.
- Homebrew that only ran on emulators: a demo (unaligned word stores), a breakout game (FPU use with CU1 off).

## Not run

- Sources-only suites (n64-systemtest, Thar0's CPU/RDP timing tests, hacktarux's systembench, sauraen's RSP invalid instructions, rasky's systemcrash/corruption tests): they need the libdragon toolchain to build.
- Nintendo's NUS test cartridge.

## Games (first 30 s, batches of 10)

Batches 1-16 (160 ROMs) and the hard 10, compared with the reference at 5 s steps. With this commit the hard 10 all render; batch 3 is 7/10 (a 1997 air combat game's EU/USA title logo drawn huge, a 1997 hover racer's USA release black), a 1998 tank combat game's USA release still hangs at boot (it needs the PIF boot time before IPL3, not modelled).
