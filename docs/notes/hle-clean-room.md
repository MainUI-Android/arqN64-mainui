# High-level graphics: the clean-room rewrite

Until December 2026 parts of `src/hle.c` followed GLideN64 (GPL-2.0 only), so a build of arqN64 as
a whole was GPL-2.0 only. Those parts were rewritten in a clean room so that every file is under
GPL-2.0-or-later. This note records who saw what. `docs/notes/hle-microcodes.md` is the behaviour
description the new code was written from.

## What was replaced

A survey of `src/hle.c` (at a8cea3e) and its history against GLideN64 sorted each feature into:
followed GLideN64, likely followed it, public or obvious (the same behaviour from the SDK's headers
or the microcode), or independent. Everything in the first two groups was cut from the core and is
now in the modules under `src/hle/`:

- microcode recognition by name and code hash for the families below, and the variants' flags;
- the Fast3D with 12-byte vertices and a colour table (F3DIDX), the early Fast3D, Fast3D's
  four-triangle command, the DMA microcodes and their texture shifts, F3DEXBG, F3DAM, F3DFLX, the
  line microcodes and F3DTEX/A (`variants.c`);
- texture generation, F3DEX2's G_BRANCH_Z test, S2DEX objects the 2D matrix rotates, and
  widescreen's squeeze of small texture rectangles (`variants.c`);
- ZSort and the second ZSort-like microcode (`zsort.c`), Turbo3D and T3DUX (`turbo3d.c`), Factor 5's
  two microcodes (`f5a.c`, `f5b.c`).

The core (`src/hle.c`) keeps the Fast3D family, S2DEX, gb64's picture processor (from gb64, MIT),
the task, output, vertices, lighting, clipping and triangle setup (after libdragon), all of it
independent of GLideN64. It calls the modules through the hooks in `src/hle/hle.h`; `struct Hle`'s
layout is unchanged, so save states still load.

## Who saw what

- **Spec writers** (four, separate): read the old `src/hle.c`, its git history, GLideN64's source,
  n64brew and public documentation. Each wrote part of the behaviour description: encodings, memory
  layouts, arithmetic with its rounding and order, recognition, quirks. No code, no expressions
  mirroring the old code, no GLideN64 or old-code identifiers, no game names. One of them first
  wrote the survey above.
- **Reviewer** (who ran the work): read everything above, split the core from the derived parts,
  wrote the hooks and the header, and checked each part of the description for code in disguise
  before an implementer saw it. It wrote none of the modules.
- **Implementers** (five, fresh, one per module, none of them a spec writer): read only their part
  of the description, `src/hle/hle.h`, `src/n64.h`, `src/rdp.h`, three unrelated files for house
  style, and n64brew. They never opened the old code, its history, GLideN64 or any other emulator,
  and ran nothing but the compiler. Their questions went back to the spec writers, whose answers
  went into the description; the implementers read them there.

The spec writers worked in a scratch folder that implementers on the same machine could reach, and
at times copies of the old `src/hle.c` sat in it. The implementers' rules forbade that folder, the
copies were moved out as they turned up, and each implementer reported after every round which files
it had opened: none outside its list.

The comparison below found two places where the description was wrong or could be read two ways:
the second Factor 5 microcode's basic lighting (whether it scales the input colour or the output),
and the rounding of the float arithmetic (the old code divides colours by 255 at run time, in the
rounding mode the game left its FPU in, where the description had said to nearest). Each went back
to the spec writer, who corrected the description from the old code; the implementers then fixed
their modules from the corrected description alone.

## Checks

The old build (a8cea3e) and the new one ran every game of the N64 sets (2051 files, 14 of them
without a ROM) in high-level graphics on the CPU renderer, hashing the picture and the sound every
300 frames for 6000 frames:

- 2034 identical. The other 17 are cartridges whose EEPROM `src/carts.c` now makes 16 Kbit; each
  matches the old build run at 16 Kbit.
- With widescreen 16:9 (53 games across the families) and with frame skip on (50 games that use
  the modules, the skipped frames' tasks run dry): identical but for those cartridges.
- The modules built to trap on out-of-bounds indexing and undefined integer use ran the same 50
  games, frame skip off and on, without a trap.
- On an RG353M (Cortex-A55, one core, the GLES renderer), the last frames of ten games match the
  old build's. Built as the nightly builds the cores (-O3), three of them timed ten times each run
  at the old build's speed: within 0.2%, inside the spread of the runs. (The 0.3-0.4% slowdown the
  rewrite's commit gives was measured on builds left unoptimised by the cross toolchain's file.)

Where the comparison found a difference, a trace of the RDP words each task sent showed the
command; the spec writer found the cause in the old code and corrected the description.

## Other parts rebuilt at the same time

- `src/dd.c`: the 64DD's zone and LBA tables (before, from Project64, GPL-2.0 only), rebuilt from
  Nintendo's 64DD Programming Manual (chapter 11) and LuigiBlood's 64DD wiki. They came out the same
  as the old ones.
- `src/carts.c`: the cartridges with a 16 Kbit EEPROM (before, from mupen64plus's ROM database), now
  from ares's game database (ISC). The commit that brought it in lists the cartridges whose EEPROM
  changed size and what each does with it.
