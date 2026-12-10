# High-level graphics: the microcodes in src/hle/

This is the behaviour description the modules in `src/hle/` were written from;
`docs/notes/hle-clean-room.md` says who wrote it and who saw what. It describes the high-level
graphics of arqN64 a8cea3e (called the reference below), quirks included, so that the modules could
be checked against it frame by frame. It was written from that build and from GLideN64, and holds no
code from either. The notes in each part say where the reference departs from GLideN64 or from the
hardware.

The parts were written against a draft of the interface in `src/hle/hle.h`. In the final one:

- hleRunTask is each module's task entry: `hleZsortTask` (ZSort and ZSortB), `hleTurbo3dTask`
  (Turbo3D and T3DUX), `hleF5aTask` and `hleF5bTask`;
- hleResumeTask is `hleZsortResume`, which the core calls only for a waiting ZSortB task;
- hleOwnsTask and hleWaitsForSignal are the core's own tests of the family and of ZSortB's waiting
  field.

The four parts:

1. Part 10: the Fast3D-family variants and the hooks of `src/hle/variants.c`.
2. Part 20: ZSort, Turbo3D, T3DUX and ZSortB (`src/hle/zsort.c`, `src/hle/turbo3d.c`).
3. Part 30: Factor 5's first microcode (`src/hle/f5a.c`).
4. Part 40: Factor 5's second microcode (`src/hle/f5b.c`).


## 10 Variants: the Fast3D-family variants and the hooks of src/hle/variants.c

This section specifies `src/hle/variants.c`. It implements these hooks from `src/hle/hle.h`:
hleNamedFamily, hleNamedFlags, hleUseFlags, hleHashedFamily, hleTaskStart, hleHooksCommands,
hleCommand, hleRdpHook, hleObjRotated, hleTexGen, hleFlxAlpha, hleBranchZ and hleWidenRect.

The output must match the reference build bit for bit: the RDP words sent, their order, the task's
time, and the state fields. Where the reference behaviour looks odd it is still the reference. The
Notes list at the end collects those cases.

### 0. Conventions

- w0 and w1 are a display-list command's first and second 32-bit words. The opcode is bits 24 to 31
  of w0. "Bits a to b" counts from bit 0, the least significant.
- "Signed halfword at x" is hleRd16 at physical address x. "Signed byte at x" is hleRd8. "Unsigned
  byte at x" is the RDRAM byte at x modulo RDRAM_SIZE. "Word at x" is hleRd32.
- "Segmented address s" becomes physical through hleAddress. Every address below is physical unless
  it is called segmented.
- Floats are IEEE single precision unless stated otherwise. Every operation rounds to single
  precision on its own: no fused multiply-add, and no wider intermediates. Sums of three or more
  terms are added left to right in the order written. "Divided by" means a true division, not a
  multiply by a reciprocal.
- The rounding mode is the same rule as spec 20, section 0.2. Each float operation on run-time
  values is rounded in the current rounding mode. Those operations are add, subtract, multiply,
  divide, square root, and a double result converted to float.
  - The current mode is whatever mode the host has while the task runs. The core keeps it in step
    with the game's FPU control register (FCR31 bits 0 and 1: to nearest, toward zero, toward +∞,
    toward −∞). A game that leaves its FPU rounding toward zero has every operation here rounded
    toward zero.
  - The module must neither set nor assume the mode.
  - Do every operation in this section at run time, on the run-time values. Never replace one with
    a value worked out in advance, such as a table, a reciprocal, or an expression the compiler
    folds at build time: those are rounded to nearest.
  - The constants written here (0.5, 1, 1.5, 0.9, 32, 128, 255, 256, 512, 65536, the bit pattern
    0x43A2F983) are fixed single-precision values. Only operations on run-time values round in
    the current mode.
- Integer to float happens at run time, rounded in the current mode. It is exact up to 2²⁴ in
  magnitude, so the mode matters only above that. In this section that is only hleBranchZ's limit.
- Float to integer is truncation toward zero to a signed 32-bit integer, whatever the mode. A NaN or
  a value outside the signed 32-bit range gives −2³¹, as on the x86-64 reference build. When the
  result is kept in 16 bits, its bottom 16 bits are kept. hleWidenRect's "round to the nearest
  integer, halves away from zero" is the one other conversion, and it too ignores the current mode.
- Dividing a byte by 255 comes in two forms, and the spec always says which:
  - "c/255 from the table" means hleUnit255 at c. The reference uses its table of byte/255 in one
    place only, the main vertex loader. In this module that covers F3DEXBG's colours in section
    3.8.2, plus whatever hleVertexColour does for the F3DIDX, F3DEXBG and F3DAM loaders.
  - "c/255 at run time" means the byte converted to float (exactly), then divided by 255 at run
    time in the current mode. It is not hleUnit255, which differs by one unit in the last place
    for many bytes when the mode is not to nearest.
- Dividing an integer below 2²⁴ in magnitude by 16, 32, 256 or 65536 is exact in every mode, and
  so is a product of such an integer with a power of two.
- Integer arithmetic is 32-bit and wraps unless stated otherwise. "Integer division" truncates
  toward zero. Unless a step says signed, the operands are non-negative.
- Buffer vertices are h.v, 0 to VERTICES - 1. "Draw triangle i, j, k" means hleDrawTriangle with
  buffer vertices i, j, k. hleDrawTriangle charges the triangle and drops one with an index past the
  buffer.
- Fields are written by their names in struct Hle (such as `rareTexTable`). h means the struct Hle.

### 1. Recognising microcodes

The core reads a microcode's ID text from its data. It turns non-printable bytes into spaces, takes
up to 4 KB, and finds the name after "RSP Gfx ucode " (or after "RSP Gfx" and one tag word). The
core alone decides two things:

- A microcode whose "RSP SW Version" text comes before any "RSP Gfx" name is FAMILY_F3D.
- A microcode with no name is FAMILY_NONE, unless the core knows its name by hash.

The modules are asked only for names that pass those rules.

#### 1.1 hleNamedFamily(name)

name points at the first character of the name, and the rest of the ID text follows it up to a NUL.
Compare by prefix:

1. Name starts with "L3DEX" or "F3DTEX/A": find the version, as below. Return FAMILY_F3DEX2 for a
   major digit of '2' or more, and FAMILY_F3DEX for anything else, including no version found.
2. Name starts with "ZSortp": FAMILY_ZSORT.
3. Name starts with "F3DEXBG": FAMILY_F3DEX2.
4. Name starts with "F3DAM": FAMILY_F3DEX2.
5. Anything else: FAMILY_NONE. The core's own name rules then apply.

Finding the version: look at each character position p from the start of name. Stop at the first
NUL, or after position 47 (positions 0 to 47 are tried). At each p, test four characters:

- the character at p is a space;
- the one at p + 1 is a digit '0' to '9';
- the one at p + 2 is '.';
- the one at p + 3 is a digit.

These may read up to three characters past position 47, or into the NUL. The first p that matches
gives the version, and its character at p + 1 is the major digit.

#### 1.2 hleNamedFlags(name), hleUseFlags(h, flags)

hleNamedFlags returns a set of bits. variants.c chooses the bit values. One bit for each of:

| Flag | Name starts with |
|------|------------------|
| lines | "L3DEX" |
| texa | "F3DTEX/A" |
| am | "F3DAM" |
| branchW | "F3DZEX" |
| bg | "F3DEXBG" |
| flx | "F3DFLX" |

The name given here may be cut short (the core takes it from a 48-character copy of the ID text),
so test prefixes only.

hleUseFlags sets each of h.lines, h.texa, h.am, h.branchW, h.bg and h.flx to true when its bit is in
flags and false when it is not. It does not touch bgAdvanced or noNear (noNear is the core's). The
core calls it at each task's start and at each G_LOAD_UCODE that the core handles.

#### 1.3 hleHashedFamily(hash, family)

hash is the FNV-1a hash of the first 1 KB of the microcode's code. family is what the name gave,
after the core's own hash rules. The core's rules are:

- 0x6F15E8F7 and 0x112F868F with FAMILY_NONE become FAMILY_F3D;
- 0x67E5A46F with FAMILY_NONE becomes FAMILY_F3DEX;
- 0xE429B556 with FAMILY_F3D becomes FAMILY_NONE;
- the gb64 boot rule, which can give FAMILY_GBPPU.

Return the first rule that matches, else family unchanged:

| Hash | Only when family is | Return |
|------|---------------------|--------|
| 0xB0811E2F | FAMILY_NONE | FAMILY_F3DIDX |
| 0xE272C977 | FAMILY_NONE | FAMILY_F3D |
| 0x7754FFF8 | FAMILY_F3D | FAMILY_F3DEX |
| 0xA9DAF288 | FAMILY_NONE | FAMILY_TURBO3D |
| 0xEE50B3B1 | FAMILY_NONE | FAMILY_T3DUX |
| 0x57C8BE85 | FAMILY_NONE | FAMILY_ZSORTB |
| 0xDB79F253 | FAMILY_NONE | FAMILY_F5A |
| 0x5804274F, 0x3CCF37FF | FAMILY_NONE | FAMILY_F5B |
| 0x5277D6E7, 0x26EDE132 | FAMILY_NONE | FAMILY_F3D (the DMA microcodes, see 2) |

The early Fast3D (0xAC1B2CFE, 0x106A093E) keeps FAMILY_F3D; it is marked in hleTaskStart.

### 2. hleTaskStart(n, h, hash, family)

The core calls this for every graphics task except gb64's, dry tasks included. It runs after
h.ucode and h.family are set and hleUseFlags has run, and before the core's own reset. family is the
value before hleHashedFamily (the name's family after the core's hash rules). Set:

- early: true when family is FAMILY_F3D and hash is 0xAC1B2CFE or 0x106A093E, else false.
- bgAdvanced: false.
- rare: true when family is FAMILY_NONE and hash is 0x5277D6E7 or 0x26EDE132, else false. These are
  the "DMA microcodes" below.
- rareMul: true when hash is 0x26EDE132, whatever the family; else false.
- rareBillboard false, rareVertex 0, and rareMtxOffset, rareVtxOffset and rareTexTable 0.

rareTexShift, rareTexCount and rareImage are not reset here.

### 3. hleHooksCommands(h) and hleCommand(n, h, c)

hleHooksCommands returns true when h.family is FAMILY_F3D or FAMILY_F3DIDX, or when any of h.lines,
h.texa, h.am, h.bg or h.flx is set. Otherwise it returns false. The core asks at the task's start
and after each G_LOAD_UCODE it handles. hleCommand must give the same results whatever this
returns, so it only saves calls.

The core calls hleCommand once a command has passed these steps:

1. it is charged;
2. S2DEX's G_RDPHALF_0 check;
3. RDP commands are passed on (opcodes 0xE4 and up, except F3DEX2's 0xF1);
4. S2DEX's own block.

The call comes before the core's family switch. c holds pc, w0, w1, and next (pc + 8). It also holds
counted and countedReturn, the counted run in progress (counted negative: none). end and stop come
in false.

hleCommand returns true when it handled the command. The core then:

- returns at once when c.stop is set (the hook has set h.why and called hleReject);
- otherwise takes counted, countedReturn and next from c;
- when c.end is set, returns from the current list (to the command after its call, or ends the task
  at the top);
- goes on at next.

Return false for every command not listed below; the base family's own handling then applies.
"Family F3DEX2-like" means h.family is FAMILY_F3DEX2 or FAMILY_S2DEX2.

Tests, in this order. The first that applies handles the command:

1. 3.1, when h.lines is set, in any family. The family only chooses which opcodes are lines.
2. 3.2, when h.texa is set, in any family.
3. 3.3, when h.bg is set, in any family. F3DEXBG microcodes are FAMILY_F3DEX2.
4. Then, when the family is F3DEX2-like, 3.4 and nothing else.
5. When the family is not F3DEX2-like: first 3.5 (only when h.rare is set), then 3.6.

So the DMA microcodes' commands never apply in an F3DEX2-like family. In practice h.rare always
comes with FAMILY_F3D, and a list cannot change that family, because Fast3D passes over
G_LOAD_UCODE.

Every command listed in 3.1 to 3.6 returns true, including those that do nothing. c.next stays
pc + 8 unless the entry says otherwise.

#### 3.1 Line microcodes (h.lines)

Family F3DEX2-like, opcodes 0x05, 0x06 and 0x08:

- 0x08: one line from vertex i to vertex j. i is bits 17 to 23 of w0 and j is bits 9 to 15. The
  width is bits 0 to 7 of w0 as a signed byte, and vertex i gives the colour (section 3.9).
- 0x05: the edges (section 3.9) of the triangle whose indices are bits 17 to 23, 9 to 15 and 1 to 7
  of w0. The width is bits 24 to 31 of w1 as a signed byte.
- 0x06: the same for w0's triangle, then the edges of w1's triangle (bits 17 to 23, 9 to 15 and 1 to
  7 of w1), with the same width.

Any other family, opcodes 0xBF, 0xB1 and 0xB5:

- 0xB5: one line from bits 17 to 23 of w1 to bits 9 to 15 of w1. The width is bits 0 to 7 of w1 as a
  signed byte, and the first vertex gives the colour.
- 0xBF: the edges of the triangle at bits 17 to 23, 9 to 15 and 1 to 7 of w1, with width 0.
- 0xB1: the edges of the same bits of w0, then of w1, with width 0.

All of these return true.

#### 3.2 F3DTEX/A (h.texa), any family

0xB5 sends three RDP words with hleEmit (high 32 bits, low 32 bits):

1. 0x3D100000, then hleAddress of w1 (set texture image, 16-bit).
2. 0x35100000, then 0x07000000 (set tile 7).
3. 0x33000000, then 0x27000000 combined with bits 0 to 23 of w0 by bitwise OR (load block, tile 7).

0xBE sends two words:

1. High: 0x35400000 combined by bitwise OR with bits 24 to 31 of w1 placed at bits 9 to 16. Low:
   bits 0 to 23 of w0.
2. High: 0x32000000. Low: bits 0 to 23 of w1.

Both return true.

#### 3.3 F3DEXBG four triangles (h.bg, any family), opcodes 0x10 to 0x1F

Draw four triangles, in this order:

1. Bits 23 to 27 of w0; bits 18 to 22 of w0; and (bits 15 to 17 of w0) × 4 + bits 30 and 31 of w1.
2. Bits 10 to 14, 5 to 9 and 0 to 4 of w0.
3. Bits 25 to 29, 20 to 24 and 15 to 19 of w1.
4. Bits 10 to 14, 5 to 9 and 0 to 4 of w1.

Return true.

#### 3.4 Family F3DEX2-like: F3DEXBG, F3DAM and F3DFLX

##### F3DEXBG (h.bg)

- 0x01: load vertices as section 3.8.2. count is bits 12 to 19 of w0, last is bits 1 to 7 of w0,
  and first is last minus count (it can be negative). The address is w1.
- 0xDB with index 2 (index: bits 16 to 23 of w0): lights becomes w1 divided by 48 (unsigned integer
  division), at most LIGHTS.
- 0xDB with index 0x0A: nothing (the command is ignored).
- 0xDB with index 0x10: set the coordinate modifiers in bgCoordMod. Let j be bits 1 and 2 of w0 (0
  to 3) and g be bits 4 and 5 of w0 (0 to 3). No other bits of w0 matter. Let H be the top 16 bits
  of w1 and L the bottom 16 bits. Nothing happens when bit 3 of w0 is set. Otherwise, writing the
  elements in exactly this order:
  - g = 0: element j becomes H as a signed 16-bit integer, converted to float. Then element j + 1
    becomes L the same way.
  - g = 1, four steps:
    1. element 4 + j becomes H as an unsigned value (0 to 65535), converted to float and divided
       by 65536;
    2. element 5 + j becomes L the same way;
    3. element 12 + j becomes element j plus element 4 + j (the value just written), in single
       precision;
    4. element 13 + j becomes element 1 + j plus element 5 + j (the value just written).
  - g = 2: element 8 + j becomes H as a signed 16-bit integer, converted to float. Then element
    9 + j becomes L the same way.
  - g = 3: nothing.

  The elements are bgCoordMod 0 to 15. The one case that reaches past them is j = 3 with g = 1,
  whose last step writes element 16 (Note 3).
- 0xDC with index 14 (index: bits 0 to 7 of w0): bgNormals becomes hleAddress of w1.
- 0xDC with index 10: take offset as bits 8 to 15 of w0 times 8, slot l as offset divided by 48
  (integer division), and a as hleAddress of w1.
  - When l is 0 or 1: hleReadLookat at a into lookat l.
  - When l minus 2 is at most LIGHTS: hleReadLight at a into light l minus 2. Then that light's
    bgLightPos k, for k 0 to 2, is the signed halfword at a + 32 + 2k as a float. Its
    bgLightFalloff is the unsigned byte at a + 12, converted to float and divided by 16 in single
    precision. This is not an integer division: a byte of 0x18 gives 1.5.
  - Otherwise nothing.
- 0xDD (G_LOAD_UCODE): set bgAdvanced to true and nothing else. The family, the flags and the
  other modes are unchanged, and no microcode is looked up.

Other 0xDB and 0xDC indices are not handled.

##### F3DAM (h.am)

- 0x01: load vertices as section 3.8.3, decoded as for F3DEXBG's 0x01.
- 0xD7:
  - amScale element 0 becomes w1, and texScaleS and texScaleT become 1.
  - texLevel becomes bits 11 to 13 of w0, texTile bits 8 to 10, and texOn bit 1.
- 0xDB with index 8, when bits 0 to 7 of w0 are 0x0C: amScale element 1 becomes w1.
- 0xDB with index 8, when bits 0 to 7 of w0 are 0x10: amScale element 2 becomes w1.

Other index 8 writes are not handled (the core's fog).

##### F3DFLX (h.flx)

- 0xDB with index 0x0A: nothing (ignored).
- 0xDC with index 10: take offset as bits 8 to 15 of w0 times 8, slot l as offset divided by 24
  (integer division, truncating), and a as hleAddress of w1.
  - l = 1: the alpha light. flxDir k, for k 0 to 2, is the signed halfword at a + 8 + 2k as a float
    divided by 256. Then hleNormalize flxDir.
  - l of 2 or more: hleReadLight at a into light l minus 1 (not l minus 2; see Notes).
  - l = 0: nothing.

F3DFLX's alpha per vertex is in section 6.

#### 3.5 The DMA microcodes (h.rare, only when the family is not F3DEX2-like)

These are opcodes 0x01, 0x02, 0x04, 0x05, 0x07 and 0xBF, plus 0xBC with index (bits 0 to 7 of w0)
of 2 or 0x0A. Each returns true.

- 0x01, matrix. Nothing when bits 0 to 15 of w0 are not 64. Otherwise:
  1. Take slot as bits 16 to 19 of w0. When slot is 0, it becomes bits 22 and 23 of w0, and the
     matrix is loaded. When slot is not 0, the matrix is multiplied when bit 23 of w0 is set and
     loaded otherwise.
  2. Read the matrix m with hleReadMatrix. Its address is hleAddress of w1 plus rareMtxOffset,
     modulo RDRAM_SIZE.
  3. When multiplied, modelview slot becomes m times modelview 0 (hleMultiply, m on the left).
     Otherwise modelview slot becomes m.
  4. projection becomes the identity, depth becomes slot, then hleUpdateMvp.
- 0x02: rareTexTable becomes hleAddress of w1. rareTexShift and rareTexCount become 0.
- 0x04: vertices, section 3.8.4.
- 0x05: triangles from memory, section 3.8.4.
- 0x07, a counted run: only when c.counted is negative, set c.counted to bits 16 to 23 of w0,
  c.countedReturn to c.next, and c.next to hleAddress of w1. Otherwise nothing.
- 0xBF: rareMtxOffset becomes bits 0 to 23 of w0, and rareVtxOffset bits 0 to 23 of w1.
- 0xBC index 2: rareBillboard becomes bit 0 of w1.
- 0xBC index 0x0A: depth becomes bits 6 and 7 of w1, then hleUpdateMvp.

Anything else from a DMA microcode goes on to 3.6 (it is FAMILY_F3D).

#### 3.6 Other families (not F3DEX2-like)

##### The early Fast3D (h.early)

Vertex indices are multiples of 5 here.

- 0x04: hleLoadVertices at segmented w1. first is bits 16 to 23 of w0 divided by 5. count is (bits 0
  to 15 of w0, plus 1) divided by 0x210. Both are integer divisions.
- 0xB1: draw triangle (bits 16 to 23, 8 to 15, 0 to 7 of w0, each divided by 5). Then the same from
  w1.
- 0xB5: four indices from w1 (bits 24 to 31, 16 to 23, 8 to 15, 0 to 7), each divided by 5: v0 to
  v3. Draw triangle v0, v1, v2, then v0, v2, v3.
- 0xB4: nothing. half1 is not set.
- 0xB3: half1 becomes w1. Nothing is sent.
- 0xB2: nothing.
- 0xBE, only when h.spriteMode is false (otherwise return false):
  1. first is bits 0 to 15 of w0 divided by 20.
  2. last is bits 0 to 15 of w1 divided by 20, then minus 1, as a signed integer. It can be −1.
  3. hleCullOrEnd with first, last and c.end.
- 0xBF: three indices, bits 16 to 23, 8 to 15 and 0 to 7 of w1.
  - When any is not a multiple of 5, add 1 to h.oddTriangles. While oddTriangles is 4 or less, do
    nothing more. Otherwise:
    1. Set h.why to the text "Fast3D-like " followed by h.ucode as 8 lowercase hex digits.
    2. Call hleReject.
    3. Set c.stop.
  - When all are multiples of 5: draw triangle with each divided by 5.

##### F3DIDX (h.family FAMILY_F3DIDX)

- 0x04: load vertices as section 3.8.1, with first as bits 16 to 19 of w0 and count as bits 20 to 23
  of w0 plus 1. The address is w1.
- 0x07: idxColors becomes hleAddress of w1.
- 0xB1, up to four triangles. Start with x = w1 and y = w0. While x is not 0:
  1. Draw triangle with bits 0 to 3 of x, bits 4 to 7 of x, and bits 0 to 3 of y.
  2. Shift x right by 8 and y right by 4 (logical shifts).

##### Plain Fast3D's four triangles (h.family FAMILY_F3D, h.early false)

This includes the DMA microcodes.

- 0xB1: for k = 0, 1, 2, 3 in turn, draw triangle with:
  - bits 4k to 4k + 3 of w0;
  - bits 8k to 8k + 3 of w1;
  - bits 8k + 4 to 8k + 7 of w1.

#### 3.7 Commands the base family handles

Everything not listed returns false. That includes:

- the early Fast3D's sprite commands (0x09, and 0xBE in sprite mode) and its 0xAF;
- F3DIDX's other commands, which are Fast3D's with indices in tens;
- the DMA microcodes' other commands;
- every F3DEX2 command not listed in 3.4.

#### 3.8 Vertex loaders

All loaders follow this outline, with a record stride of 16 bytes unless stated:

1. hleCharge with COST_VERTEX, count times. count is as decoded, before any trimming.
2. a becomes hleAddress of the segmented address.
3. When first is negative: add (minus first) times the stride to a (32-bit wrap), add first to
   count, and set first to 0.
4. hleLightDirs into dirs. This needs LIGHTS + 2 rows.
5. For i from 0, while i is below count and first + i is below VERTICES: buffer vertex first + i
   from the record at a + i × stride.

The per-vertex work differs as follows.

##### 3.8.1 F3DIDX (12-byte records)

1. hleVertexPosition from the record.
2. s and t are the signed halfwords at record + 8 and record + 10, as floats.
3. The colour address is idxColors plus the unsigned byte at record + 7. hleVertexColour reads the
   colour (or normal) there, with dirs, s and t.
4. hleVertexFinish with s and t.

##### 3.8.2 F3DEXBG

1. hleVertexPosition. s and t are from record + 8 and record + 10 as above.
2. When neither GEOM_LIGHTING nor GEOM_TEXTURE_GEN is set: hleVertexColour with record + 12, then
   hleVertexFinish. Otherwise:
   1. Alpha is the unsigned byte at record + 15, c/255 from the table (hleUnit255). Red, green and
      blue are the unsigned bytes at record + 12, 13 and 14, each c/255 from the table. This is the
      one place in this module that uses the table: here the reference took the values from its
      own table, not from a division.
   2. The normal e has three parts, each a signed byte as a float, then hleNormalize. Its x is at
      bgNormals + 2 × (first + i), its y at the next byte, and its z is the signed byte at
      record + 7.
   3. With GEOM_LIGHTING set and the signed halfword at record + 6 not negative: the lighting below.
   4. With GEOM_TEXTURE_GEN set: gx is the dot product of e with dirs row lights, and gy the dot
      product with row lights + 1 (each e0 d0 + e1 d1 + e2 d2). Then s = (gx + 1) × 512 and
      t = (gy + 1) × 512. This is spherical even when GEOM_TEXTURE_GEN_LINEAR is set. hleTexGen is
      not used here.
   5. hleVertexFinish with s and t.

The lighting works on the vertex's clip-space position, with c0 to c15 as bgCoordMod elements 0 to
15:

1. p = ((x + c8) × c12, (y + c9) × c13, (z + c10) × c14), where x, y, z are the vertex's after
   hleVertexPosition.
2. The sum starts as the ambient colour, lightColor row lights.
3. Let L be lights − 1. When bgAdvanced is set and L is at least 0:
   1. d is the dot product of e with dirs row L, then at most 1.
   2. When d is above 0, add lightColor row L times d to the sum, channel by channel.
4. Then for each l from L − 1 down to 0, in that order (light L is never a point light):
   1. The differences are dx = p0 − bgLightPos(l, 0), and the same for dy and dz.
   2. q = 2 × (dx dx + dy dy + dz dz), then divided by 65536.
   3. k is bgLightFalloff l divided by q when q is above 0, else 1. Then k is at most 1.
   4. When bgAdvanced is set and GEOM_POINT_LIGHTING is set: k is multiplied by the dot product of e
      with dirs row l, that dot product first capped at 1.
   5. When k is above 0, add lightColor row l times k to the sum.
5. Each of red, green and blue is multiplied by its channel of the sum, that channel first capped at
   1.

##### 3.8.3 F3DAM

1. hleVertexPosition, s and t as above, hleVertexColour with record + 12.
2. When GEOM_TEXTURE_GEN is clear: the texture-coordinate matrix below.
3. hleVertexFinish.

The matrix. Let K0, K1, K2 be amScale elements 0, 1, 2, and A0 and B0 the top and bottom 16 bits of
K0 (A2 and B2 likewise for K2). Let S and T be s and t as signed 32-bit integers taken as unsigned
32-bit values. All of the following is unsigned 32-bit arithmetic that wraps:

- New s:
  1. u = A0 × S, then doubled.
  2. v = B0 × T, then doubled.
  3. (u + v + 0x8000), shifted right by 16 (logical).
  4. Add the top 16 bits of K1.
  5. The bottom 16 bits of the result, as a signed 16-bit number, converted to float.
- New t: the same with A2 and B2. Add all of K1 (in effect its bottom 16 bits) where s adds the top
  16 bits of K1.

##### 3.8.4 The DMA microcodes' vertices and triangles

Vertices (0x04), 10-byte records:

1. When bit 16 of w0 is set and rareBillboard is set, rareVertex becomes 1. When bit 16 is set and
   rareBillboard is clear, rareVertex stays as it is. When bit 16 is clear, rareVertex becomes 0.
2. count is bits 19 to 23 of w0, plus 1 unless rareMul is set. first is rareVertex plus bits 9 to 13
   of w0.
3. hleCharge with COST_VERTEX, count times.
4. a is hleAddress of w1 plus rareVtxOffset. No lighting directions are needed.
5. For i from 0, while i is below count and first + i is below VERTICES:
   1. hleVertexPosition from a + 10i into buffer vertex first + i.
   2. When rareBillboard is set, add buffer vertex 0's x, y, z and w to its own, in that order. When
      the vertex is vertex 0 itself, each part doubles.
   3. Red, green, blue and alpha are the unsigned bytes at record + 6, 7, 8 and 9, each c/255 at
      run time: a division in the current rounding mode, not hleUnit255.
   4. s and t are 0. G_TEXTURE's scales are not applied.
   5. When GEOM_FOG is set, alpha becomes hleFogAlpha of the vertex.
6. rareVertex increases by count (the whole count, including vertices past the buffer).

Triangles (0x05):

1. texOn becomes true when bits 16 to 19 of w0 are not 0, and false when they are 0. It is set on
   every 0x05, before any record is read.
2. count is bits 20 to 23 of w0 plus 1, and a is hleAddress of w1.
3. For each of count 16-byte records at a:
   1. head is the word at the record. The vertices are bits 16 to 23, 8 to 15 and 0 to 7 of head.
   2. When any is VERTICES or more, skip the record entirely.
   3. Clear GEOM_CULL_FRONT and GEOM_CULL_BACK in geometry. Unless bit 30 of head is set, set
      GEOM_CULL_BACK when vscale element 0 is above 0, else GEOM_CULL_FRONT. This change stays after
      the command.
   4. For k = 0 to 2, vertex k's s is the signed halfword at record + 4 + 4k divided by 32, and its
      t is the signed halfword at record + 6 + 4k divided by 32.
   5. Draw the triangle.
4. Then rareVertex becomes 0.

#### 3.9 Lines (the line microcodes)

The edges of triangle i, j, k with width wd, each coloured by i:

- line i to j, when i and j differ;
- line j to k, when j and k differ;
- line k to i, when k and i differ.

A line from i to j, width wd (an integer), colour from vertex f:

1. Nothing when i, j or f is VERTICES or more.
2. A and B are copies of buffer vertices i and j. da = A.z + A.w and db = B.z + B.w.
3. Clip at the near plane:
   - When both are below 0, nothing is drawn.
   - When da is below 0, A becomes hleLerp from A to B at da / (da − db).
   - Otherwise, when db is below 0, B becomes hleLerp from B to A at db / (db − da).
4. Project with hleProject: SA from A, SB from B, and C from buffer vertex f as it is.
5. dx = SB.x − SA.x, dy = SB.y − SA.y, and length = sqrtf of (dx dx + dy dy). Nothing when length is
   not above 0 (NaN included).
6. half = (1.5 + wd × 0.5) / 2, wd converted to float first.
7. px = ((−dy) / length) × half and py = (dx / length) × half.
8. Four screen vertices are copies of SA, SA, SB, SB. Change only x and y:
   - the first moves by (+px, +py);
   - the second by (−px, −py);
   - the third by (−px, −py);
   - the fourth by (+px, +py).
9. hleTriangle on the first, second and third, with C as the flat vertex. Then on the first, third
   and fourth, with C again. hleTriangle charges each; no COST_TRIANGLE is charged.

### 4. hleRdpHook(n, h, w0, w1): the DMA microcodes' texture shifts

The core calls this from hleRdpCommand for every RDP command a list passes on while h.rare is set,
except texture rectangles (which return earlier). The call comes:

- after the image commands' (0xFD to 0xFF) segmented address in w1 is resolved;
- after the frame-skip test;
- before the core notes image8 or the other modes;
- before it sends the command.

The hook may change the words or send commands ahead of it.

- When the opcode is 0xFD and rareTexTable is not 0:
  - When bits 21 to 23 of w0 are 0 (RGBA):
    1. rareTexShift becomes a halfword from RDRAM, its 16 bits taken as unsigned (0 to 65535).
       That is hleRd16's result with its bottom 16 bits kept. The address is rareTexTable plus
       2 × rareTexCount, a 32-bit sum that wraps. hleRd16 wraps it to RDRAM and aligns it down to
       an even address, and nothing else is done to it. rareTexTable is already physical (from
       0x02), so the address is not resolved again.
    2. rareImage elements 0 and 1 become w0 and w1 as they are now (resolved, before the shift).
    3. w1 increases by rareTexShift (32-bit wrap).
  - Otherwise rareTexTable becomes 0.
- When the opcode is 0xF3 and rareTexTable is not 0, let t be bits 12 to 23 of w1. The divisor is
  ((t / 4, integer division) + 1) × 8.
  - When rareTexShift modulo that divisor is not 0: send the word with rareImage element 0 high and
    element 1 low with hleEmit (the image unshifted, ahead of the load). Then rareTexTable becomes
    0.
  - Otherwise rareTexCount increases by 1.

The two tests are separate, but only one can apply to any one command.

### 5. hleObjRotated(...): an S2DEX object the 2D matrix rotates or mirrors

The core calls this for a full-matrix object when objB or objC is not 0, or objA or objD is not
above 0. The object has width and height of at least 1 here.

1. When bits 20 and 21 of modeH are 2 (copy mode), return false (the task goes to the RSP).
2. Set clamp when bit 0 of objMode is clear. flipS is bit 0 of flags and flipT is bit 4.
3. Send a set-tile word: the bitwise OR of 0x35 at bit 56, the parameter format at bit 53, size at
   bit 51, stride at bit 41, tmem at bit 32, pal at bit 20, clamp at bit 19 and clamp at bit 9.
   - Each int parameter is first widened to 64 bits as a signed value (two's complement, so a
     negative value would set every bit above its own), then shifted left; bits shifted past bit 63
     are lost. Nothing is masked.
   - clamp is 0 or 1.
   - The core passes non-negative values here: format and size 0 to 255, stride and tmem 0 to
     65535, and pal 0 to 15.
4. Send a set-tile-size word: the bitwise OR of 0x32 at bit 56, (width − 1) × 4 at bit 12, and
   (height − 1) × 4 at bit 0. Each product is a 32-bit signed integer, widened as signed like those
   in step 3, and not masked.
5. The corners before the matrix use the parameters objX and objY (the object's place):
   - x0 = the parameter objX, and x1 = (the parameter objX + width / dsdx) − 1, with width
     converted to float;
   - y0 = the parameter objY, and y1 = (the parameter objY + height / dtdy) − 1;
   - texels s0 = 0, s1 = width − dsdx, t0 = 0 and t1 = height − dtdy.
6. Make four screen vertices for corner i = 0 to 3. Corner i uses px = x(i mod 2) and
   py = y(i div 2). The matrix comes from the fields h.objA, h.objB, h.objC and h.objD, and its
   offset from the fields h.objX and h.objY (not the parameters):
   - x = (h.objA px + h.objB py) + h.objX, and y = (h.objC px + h.objD py) + h.objY.
   - z = 0, invW = 1, and red, green, blue and alpha all 1.
   - s is s(1 − i mod 2) with flipS, else s(i mod 2).
   - t is t(1 − i div 2) with flipT, else t(i div 2).
7. Save geometry, texOn, texTile and texLevel. Then:
   - clear GEOM_SHADE and GEOM_ZBUFFER from geometry;
   - set texOn true, texTile 0 and texLevel 0;
   - set objTriangles true.
8. hleTriangle on corners 0, 1, 2 with no flat vertex, then on 1, 3, 2.
9. Restore the four saved fields, set objTriangles false, and return true.

### 6. hleTexGen(h, gx, gy, s, t) and hleFlxAlpha(n, h, e)

#### hleTexGen

The core calls this for all texture generation except F3DFLX's and F3DEXBG's (whose loader in 3.8.2
does its own).

- When GEOM_TEXTURE_GEN_LINEAR is set in geometry:
  1. Clamp gx to −1 to 1. Below −1 gives −1, otherwise above 1 gives 1, and a NaN passes through.
  2. Widen it to double (exact).
  3. Take its arc cosine at run time with the C library's double arc cosine, called in the current
     rounding mode, without changing the mode around it.
  4. Convert that double to single precision at run time, rounded in the current mode.
  5. Multiply by the single-precision constant with bit pattern 0x43A2F983 (1024/π to nearest). The
     constant is fixed, not computed at run time. Round the product in the current mode: that is s.
  6. t comes from gy the same way.

  The argument is the dot product as given, not negated.
- Otherwise s = (gx + 1) × 512 and t = (gy + 1) × 512. The addition rounds in the current mode, and
  the multiplication by 512 is exact.

#### hleFlxAlpha

The core calls this when h.flx and GEOM_TEXTURE_GEN are set. e is the vertex's normalized normal in
model space.

1. Take M as modelview row depth. The direction d has three parts, for k = 0 to 2:
   M(k,0) flxDir0 + M(k,1) flxDir1 + M(k,2) flxDir2, added left to right. Then hleNormalize d.
2. x = (e0 d0 + e1 d1 + e2 d2) × 128.
3. Convert x to a signed 32-bit integer by truncation toward zero, whatever the rounding mode (a
   NaN or out-of-range x gives −2³¹). Then keep its bottom 16 bits as a signed number: that is the
   index. −2³¹ gives index 0.
4. Return c/255 at run time, where c is the unsigned byte at (dmaIo + 128 + index) modulo
   RDRAM_SIZE: a division in the current rounding mode, not hleUnit255. The address sum is 32-bit,
   and a negative index wraps.

The core keeps the vertex's own texture coordinates and its 1/32 scale for F3DFLX. Fog, when on,
still replaces the alpha afterwards.

### 7. hleBranchZ(h, index, limit): F3DEX2's G_BRANCH_Z

index is the buffer vertex (the core has already reduced it modulo VERTICES), and limit is w1.
Branch (return true) as follows:

Here "limit as a float" means limit taken as a signed 32-bit integer and converted to float at run
time, rounded in the current rounding mode. That is inexact above 2²⁴ in magnitude, where the mode
matters.

- When branchW is set (F3DZEX): when the vertex's w is at most limit as a float.
- Otherwise:
  1. z = (the vertex's z divided by its w, or 0 when w is 0) × vscale element 2, plus vtrans element
     2. Divide and round, multiply and round, then add and round, each in the current mode.
  2. Branch when z is above 1023, or z is at most limit as a float.

### 8. hleWidenRect(h, w): widescreen texture rectangles

hleEmit calls this only while squeeze is below 1, for every word it adds. It has already noted the
color image's width in imageWidth, and h.left is as it was before this word. Return the word,
changed or not:

1. When rectHalf is set and h.left is 1 (this is the second word of a texture rectangle whose first
   word was squeezed):
   1. Clear rectHalf.
   2. The step is the 16 bits at bit 16 of w (S's step), or at bit 0 when rectFlip is set (T's), as
      a signed number.
   3. Divide it by squeeze in single precision, at run time, rounded in the current mode.
   4. Round to the nearest integer, halves away from zero, whatever the current rounding mode.
   5. Clamp to −32768 to 32767.
   6. Return w with those 16 bits replaced by the result's bottom 16 bits.
2. Otherwise, when h.left is not 0 (a later word of some command), return w unchanged.
3. Return w unchanged when any of these hold:
   - the opcode (bits 56 to 61) is not 0x24 or 0x25;
   - imageWidth is 0;
   - bits 20 and 21 of modeH are 2 or more (copy or fill mode).
4. xl is bits 44 to 55 of w and xh is bits 12 to 23, both as floats. middle is imageWidth × 2.
5. When xl − xh is at least ((imageWidth × 4) × 0.9), return w unchanged. imageWidth is converted
   to float (exact). Multiplying by 4 is exact. Multiplying by the single-precision constant 0.9
   (bit pattern 0x3F666666) rounds in the current mode, as does the subtraction.
6. The new xl is middle + ((xl − middle) × squeeze): subtract, multiply, then add, each rounded in
   the current mode. Then round to the nearest integer, halves away from zero, whatever the mode,
   and keep the bottom 12 bits. The new xh is the same from xh.
7. Set rectHalf, and set rectFlip when the opcode is 0x25 (else clear it).
8. Return w with bits 44 to 55 and 12 to 23 replaced by the new xl and xh.

### 9. What lasts, dry mode, charges

- Set again each task by hleUseFlags and hleTaskStart: lines, texa, am, branchW, bg, flx, early,
  bgAdvanced, rare, rareMul, rareBillboard, rareVertex, rareMtxOffset, rareVtxOffset, rareTexTable.
- Never reset; they last from task to task and are in save states:
  - idxColors, amScale, flxDir;
  - bgNormals, bgCoordMod, bgLightPos, bgLightFalloff;
  - rareTexShift, rareTexCount, rareImage.
- Dry tasks (h.dry) are treated exactly the same. The hooks never look at h.dry; hleEmit and
  hleFlush count instead of sending.
- Charges:
  - the loaders charge COST_VERTEX for the decoded count;
  - hleDrawTriangle charges each triangle drawn through it;
  - hleTriangle charges COST_SENT for each triangle it sends, which includes lines and rotated
    objects;
  - nothing else in this module charges. The core charged the command itself before the hook.

### Notes

1. The F3DFLX light slots are numbered differently from the other F3DEX2 microcodes. Slot l of 2 or
   more loads light l − 1, so light 0 is never loaded by these commands; the others load light l −
   2. Kept as in the reference.
2. F3DEXBG's texture generation is always spherical, even with GEOM_TEXTURE_GEN_LINEAR set. Its
   lighting ignores the vertex colour's alpha, and is skipped for vertices whose flag halfword is
   negative.
3. F3DEXBG's coordinate modifiers (0xDB index 0x10, rule in section 3.4). With j = 3 and g = 1 the
   last step writes element 16, which lies past bgCoordMod's 16 floats. In struct Hle the next float
   is bgLightPos light 0, x, and the reference wrote the sum there. Do the same, writing it to
   bgLightPos light 0, x. Every other case stays within elements 0 to 15:
   - g = 0 reaches element 4 at most;
   - g = 2 reaches element 12 at most;
   - g = 1 with j up to 2 reaches element 15.

   Odd j make elements overlap between groups. For example, j = 3 with g = 0 writes element 4, which
   is also g = 1's element 4 + j for j = 0. They are written as the rules say, with no special case.
   Games use j of 0 and 2 in practice.
4. The early Fast3D ignores 0xB4 (half1 is not set by it) and takes half1 from 0xB3 instead, sending
   nothing for 0xB2 or 0xB3.
5. rareMul depends on the hash alone (0x26EDE132), whether or not the microcode is a DMA microcode.
   It only matters for DMA microcodes.
6. A DMA microcode's matrix command sets the projection to the identity: its matrices carry the
   projection.
7. F3DIDX's 0xB1 draws at most four triangles, since w1 is shifted out after four bytes.
8. hleObjRotated's set-tile and set-tile-size fields are placed without masking; out-of-range values
   spill into neighbouring fields, as in the reference.
9. F3DTEX/A's load-block word has bit 29 set (the low word starts 0x27000000), as in the reference.
10. In the reference the gb64 boot rule came after these hash rules. Now the core applies it first.
    The two differ only for a microcode loaded at RDRAM address 0 whose hash is one of section
    1.3's, which does not happen.
11. hleBranchZ's first test is "above 1023 or at most the limit". A vertex behind the eye gives a
    negative depth and so branches through the second test.
12. hleTexGen's linear case takes the arc cosine of the dot product itself. It maps 1 to 0 and −1 to
    1024 texels.

## 20. Whole-task microcodes: ZSort, Turbo3D, T3DUX and ZSortB

This part covers four microcodes whose tasks the module runs whole, from the task block to the end:
ZSORT (family 7, the microcode named "ZSortp"), TURBO3D (8), T3DUX (9) and ZSORTB (10). Everything
here is the behaviour of the reference build (arqN64 a8cea3e), quirks included. It will be compared
bit for bit, so every rounding, order and bound below matters. Where the reference departs from
other emulators or from the hardware, the Notes at the end of each part say so; the reference wins.

Part 0 gives the conventions and what all four share. Parts 1 to 4 take one microcode each. Part 5
lists what the modules touch outside the interface.


### Part 0. Shared ground

#### 0.1 Data conventions

- RDRAM and DMEM hold every multi-byte value big-endian.
- A list command is 8 bytes. Its "first word" is bytes 0-3 and its "second word" bytes 4-7. Bits
  are numbered from 0, the least significant. "The opcode" is bits 24-31 of the first word.
- RDRAM is read with hleRd32, hleRd16 and hleRd8: the address is taken modulo the 8 MiB RDRAM and
  aligned down to the access size, and hleRd16 and hleRd8 return signed values. "Unsigned byte"
  means the 8 bits read as 0 to 255. "Signed halfword" means two's complement 16 bits.
- RDRAM is written by the module itself (Part 5). Before each write described below it calls
  n64RdramWrite with exactly the start address and length given there, then stores each byte at its
  address modulo 0x800000. In dry mode nothing is written and n64RdramWrite is not called.
- "Resolved" means passed through hleAddress, which adds the base of the segment named by bits 24-27
  to bits 0-23 and keeps 24 bits. hleAddress is always given the whole 32-bit word, opcode included
  where the word carries one. The opcode's low nibble then picks the segment.
- DMEM is 4096 bytes. Every single-byte access to DMEM takes its address modulo 0x1000, so a
  halfword at 0xFFF is the bytes at 0xFFF and 0x000, and an address that has grown past 0xFFF
  wraps. The one exception, ZSortB's move-memory copy, is stated where it comes.

#### 0.2 Arithmetic conventions

- Floats are IEEE-754 single precision. Each operation (add, subtract, multiply, divide, square
  root) is rounded on its own, in the current rounding mode (next item). Nothing is fused (no
  multiply-add) and nothing is reassociated. A sum written a + b + c + d means ((a + b) + c) + d,
  and a product chain is worked left to right the same way. A division is a true division, never a
  multiply by a reciprocal.
- The current rounding mode. The reference does all its float arithmetic at run time, in whatever
  rounding mode the host has while the task runs. The core's CPU emulation keeps the host's mode in
  step with the rounding-mode field of the game's FPU control register (FCR31 bits 0-1), so while a
  task runs it is normally the game's own mode:
  - 0: to nearest, ties to even;
  - 1: toward zero;
  - 2: toward +∞;
  - 3: toward −∞.

  A game that leaves its FPU rounding toward zero therefore has every operation in this part
  rounded toward zero. The module must neither set nor assume the mode. It does each operation
  described here at run time, on the run-time values, as written. It must not replace an operation
  by a value worked out in advance, such as a table or an expression the compiler folds at build
  time, because those are rounded to nearest. Constants written in this spec (0.1, 0.5, 1, 31,
  255, 512, 1024, 32767, 65536 and the like) are the single-precision values nearest to them. Only
  operations on run-time values round in the current mode.
- An integer becomes a float at run time, rounded in the current mode. This is exact up to 2²⁴ in
  magnitude, so the mode matters only above that: for example the float of 0x7FFFFFFF ÷ q in the
  object draws, or of a 32-bit word in Turbo3D's pre-transformed depth. An unsigned 32-bit value
  converts by its unsigned value.
- A float becomes an integer by truncation toward zero to a signed 32-bit integer, whatever the
  rounding mode. A NaN, or a value that does not fit a signed 32-bit integer, gives −2³¹: the
  reference build is x86-64 and converts that way, and the comparison is against it. "trunc" below
  always means this conversion. When the result is stored in 16 or 8 bits, its low 16 or 8 bits are
  kept.
- Integer arithmetic is 32-bit two's complement and wraps on overflow, products and sums alike.
  Integer division truncates toward zero. "Shifted right arithmetically by n" means floor division
  by 2ⁿ of a two's complement value.
- "c/255" for a byte c is a run-time single-precision division of c, converted to a float (exactly),
  by 255, rounded in the current mode. It is not hleUnit255's entry for c. That table is worked out
  to nearest. It matches the run-time quotient only while the mode is to nearest: in the other
  modes many entries are one unit in the last place off (10/255 toward zero is 0x1.41414p-5, the
  table's is 0x1.414142p-5). Use a division at run time wherever this part says c/255.
- "÷ 4", "÷ 32", "÷ 64", "÷ 256" and "÷ 65536" of an integer below 2²⁴ in magnitude, and a product
  of such an integer with a power of two, are exact in every mode.
- Any comparison with a NaN is false. "Clamped to the range lo to hi" means: below lo gives lo,
  otherwise above hi gives hi, otherwise the value itself, so a NaN stays NaN.

#### 0.3 Matrices

- A matrix is 16 single-precision elements m_rc, where r is the row and c the column (0 to 3).
  m_rc is element number 4r + c in the order hleReadMatrix fills them. In RDRAM a matrix is 64
  bytes: 16 signed integer halves in element order, then 16 unsigned fraction halves, and each
  element is (integer × 65536 + fraction) ÷ 65536 (s15.16). hleReadMatrix does this conversion.
- Vectors are rows. A point (x, y, z, 1) becomes X = x·m_00 + y·m_10 + z·m_20 + m_30, summed left
  to right as written. Y uses column 1, Z column 2 and W column 3. "Through mvp" means with the
  core's combined matrix mvp.
- "Modelview" means the core's modelview entry at the core's depth. None of these microcodes
  pushes or pops, and the core resets depth to 0 each task, so it is always entry 0.
- "P = A × B" is hleMultiply's row-vector product: P_ij = A_i0·B_0j + A_i1·B_1j + A_i2·B_2j +
  A_i3·B_3j, left to right. It is worked into a temporary, then copied, so the destination may be A
  or B.
- These microcodes never recompute mvp from modelview and projection (no hleUpdateMvp). Loading or
  changing modelview or projection leaves mvp as it was.

#### 0.4 What the core gives every task

Before the module sees a task, the core's own reset has set: all 16 segment bases to 0; depth to 0;
modelview entry 0, projection and mvp to identity; geometry to 0; texOn to false; texScaleS and
texScaleT to 1; lights to 1; lookat 0 to (1, 0, 0) and lookat 1 to (0, 1, 0); modeH to 0x080CFF
and modeL to 0; the output list to empty; the clip ratio to 2; dry to the task's dry flag.

The core does not reset fogMul, fogOffset, vscale, vtrans, lightColor (all 13 entries), lightDir,
texTile, texLevel, the vertex buffer v, or the waiting field. They carry over from earlier tasks of
any microcode, and the modules must not reset them either. Each part lists what it reads before
setting it.

#### 0.5 Geometry mode bits

The core keeps the geometry mode in F3DEX2's layout: 0x1 z-buffer, 0x4 shade, 0x200 cull front,
0x400 cull back, 0x10000 fog, 0x20000 lighting, 0x40000 texture generation, 0x80000 linear
generation, 0x200000 smooth shading. With its last argument false, hleSetGeometry takes Fast3D's
layout and converts it. 0x1, 0x4 and 0xF0000 stay as they are; 0x200 means smooth shading, 0x1000
cull front and 0x2000 cull back; other bits are dropped. It clears first, then sets.

#### 0.6 Vertices the modules build

- A screen vertex for hleTriangle holds x and y in pixels, z as depth 0-1, 1/w, r, g, b and a in
  0-1, and s and t in texels. These microcodes never give hleTriangle a flat-shading vertex.
  hleTriangle takes the kind of triangle from geometry bits 0x4 (shade) and 0x1 (z-buffer) and from
  texOn, and the tile and level from texTile and texLevel, all as they stand at the call.
- A buffer vertex (the core's vertex buffer v, and t3duxVertices) holds clip-space x, y, z and w,
  then r, g, b and a (0-1), then s and t (texels).

#### 0.7 The other-modes word

"Emit the other-modes word" means hleEmit of the 64-bit word whose bits 56-63 are 0xEF (the RDP's
Set Other Modes, command 0x2F), bits 32-55 are bits 0-23 of modeH, and bits 0-31 are modeL, as
modeH and modeL stand after the change just described.

#### 0.8 Recognition

The core works out the hash of a task's microcode as 32-bit FNV-1a over the first 1024 bytes of
its code. The code address is bits 0-23 of the task word at offset 0x10, and each byte address is
taken modulo 8 MiB. The hash starts at 2166136261; for each byte, in address order, it is XORed with
the byte and then multiplied by 16777619 modulo 2³².

| Family | Known by |
|---|---|
| ZSORT | its ID name: a name that begins with the six characters "ZSortp" (case as written) |
| TURBO3D | hash 0xA9DAF288, when name and the core's own rules gave NONE |
| T3DUX | hash 0xEE50B3B1, when name and the core's own rules gave NONE |
| ZSORTB | hash 0x57C8BE85, when name and the core's own rules gave NONE |

The name is the text after "RSP Gfx" and the word that follows it ("ucode", or a bracketed tag),
as the core extracts it.

#### 0.9 Hooks

- hleNamedFamily(name): ZSORT for a name that begins with "ZSortp". Nothing else in this part has a
  name.
- hleNamedFlags: no flag bits for these names. hleUseFlags: nothing to set.
- hleHashedFamily(hash, family): when family is NONE, 0xA9DAF288 gives TURBO3D, 0xEE50B3B1 gives
  T3DUX and 0x57C8BE85 gives ZSORTB. Any other case returns family unchanged.
- hleTaskStart: nothing for these four. Their setup is described as the start of hleRunTask. Doing
  it in hleTaskStart instead gives the same result, since it only has to come after the core's
  reset.
- hleOwnsTask: true for ZSORT, TURBO3D, T3DUX and ZSORTB.
- hleRunTask(n, h, task, dry): Parts 1 to 4. The task is the 64-byte task block. Its words are
  big-endian: 0x18 the data address, 0x1C the data size, 0x30 the list, and 0x38 (ZSortB only)
  the second list.
- hleResumeTask(n, h): for ZSORTB, continue the task (4.4) and return true. The core then finishes
  as it does after hleRunTask. For the other three, return false.
- hleWaitsForSignal(h): true when family is ZSORTB and the waiting field is set; otherwise false.
- hleHooksCommands: false for all four. The core never runs one of their commands through its own
  display-list loop: they only reach it as whole tasks. hleCommand and hleRdpHook do nothing for
  them.

A Fast3D-family list's load-microcode command can switch to a microcode named "ZSortp". The core
then sets the family to ZSORT and goes on with the rest of that list in its own loop, by its own
rules, as the reference did. With hleHooksCommands false for ZSORT, nothing in this part is called
there.

#### 0.10 Time

None of the four calls hleCharge, and calls would count nothing: the core's cost model covers only
the Fast3D family. The core functions they use (hleLoadVertices, hleDrawTriangle, hleTriangle)
charge as usual, which also counts nothing here. The task's time is what the core makes of the words
emitted.

For reference, the core worked it out like this. A finished task ends 4096 + 64 × N CPU cycles
later, where N counts the words of the commands hleEmit took since the previous finish, starting
again from the latest command's words whenever it passes 65536. A ZSortB task that is waiting is
looked at again 2²⁰ cycles later, or at once when the CPU changes a signal (4.8).

#### 0.11 Dry mode

In dry mode (the dry field, set when the core runs a task without letting it touch the machine)
the core counts output words instead of sending them. Each part lists
what else differs. Everything not listed happens in dry mode exactly as in a real run, including
every change to fields that last from task to task, because a real run of the same task can follow
a dry one and starts from the state the dry run left.

#### 0.12 The waiting field

ZSort, Turbo3D and T3DUX neither read nor write the waiting field; they leave it as they found it.
ZSortB sets it (Part 4).


### Part 1. ZSort (the microcode named "ZSortp")

The game sends vertices and normals into the microcode's data memory, has them transformed and lit
there, reads the results back, sorts them, and then sends objects already in screen space.

#### 1.1 Task start

After the core's reset, hleRunTask does the following, in dry mode too:

1. Let data be bits 0-23 of the task word at 0x18 and size the whole task word at 0x1C (unsigned).
2. Fill zsDmem (4096 bytes). Byte i, for i from 0 to 0xFFF, is RDRAM byte (data + i) modulo 8 MiB
   when i is below size, and 0 otherwise.
3. zsMem designates zsDmem. Every DMEM access in this part is to zsDmem, in dry mode and otherwise.
   ZSort never touches the SP's own DMEM.
4. Set zsRdp entries 0, 1 and 2 to 0. Set zsScale and zsTrans (x and y) to 0.
5. Run the main list (1.3) from hleAddress of the task word at 0x30. All segments are 0 at this
   point, so this is its bits 0-23.

#### 1.2 DMEM image and its bias

The image holds the microcode's data from offset 0. The 12-bit DMEM fields of commands 0xD1, 0xD2
and 0xD6 carry a bias of 0x400: a field value f names DMEM offset (f − 0x400) modulo 0x1000. So
field 0x400 is offset 0 and field 0x000 is offset 0xC00. Move memory (0xDC) gives its DMEM offset
without the bias.

#### 1.3 The main list

pc starts at the given address. There is a call stack of up to 18 return addresses, empty at the
start. The reference keeps the return addresses in the core's stack field, entries 0 to 17, with its
own depth count starting at 0; the core's stack depth field (sp) is neither read nor changed. Using
the core's stack field the same way keeps saved states identical. The list runs at most 2²⁰
(1,048,576) commands. Before each command, if pc is 0 the list ends. Each command reads its first
and second words with hleRd32 at pc and pc + 4. Next is pc + 8 unless the command says otherwise,
and pc becomes next after the command.

The list ends when pc is 0, at an end-list command with an empty stack, when the 2²⁰ commands are
used up, or at a rejected opcode.

| Opcode | Effect |
|---|---|
| 0x80 | Draw objects: the object list (1.5) at hleAddress of the first word, then the one at hleAddress of the second word. Bits 24-27 of the first word are 0, so segment 0. |
| 0x81 | RDP list: run the RDP list (1.7) at hleAddress of the second word. |
| 0xD1 | Set lights (1.9). |
| 0xD2 | Light vertices (1.10). |
| 0xD5 | Matrix product (1.12). |
| 0xD6 | Transform vertices (1.8). |
| 0xDB | Move word (1.13). |
| 0xDC | Move memory (1.11). |
| 0xDE | Display list. If bits 16-23 of the first word are 0 and the stack holds fewer than 18 addresses, push pc + 8. Then next = hleAddress of the second word. A full stack makes a call act as a branch. |
| 0xDF | End list. With an empty stack the task's list ends. Otherwise next = the address popped from the stack. |
| 0xBB | Texture. texScaleS = bits 16-31 of the second word, unsigned, ÷ 65536. texScaleT = bits 0-15 ÷ 65536. texLevel = bits 11-13 of the first word. texTile = bits 8-10. texOn = whether bits 0-7 are not all zero. |
| 0xB6 | Clear geometry mode: hleSetGeometry with clear = the second word, set = 0, Fast3D layout. |
| 0xB7 | Set geometry mode: hleSetGeometry with clear = 0, set = the second word, Fast3D layout. |
| 0xE2, 0xE3 | Other modes: hleOtherMode with high = (opcode is 0xE3), shift = bits 8-15 of the first word, len = bits 0-7, bits = the second word. It emits the other-modes word. |
| 0xE4 to 0xFF | RDP command: next = what hleRdpCommand returns for pc and the two words. It handles texture rectangles' second words, resolves image addresses and records Set Other Modes. |
| 0x00, 0xB2, 0xB3, 0xB4, 0xBE, 0xD0, 0xD3, 0xD4, 0xD7, 0xD8, 0xD9, 0xDA | Nothing. |
| any other | Reject (1.14). |

#### 1.4 What ZSort sends to the RDP

ZSort sends nothing of its own except the other-modes word, through hleOtherMode, and triangles,
through hleTriangle. Everything else goes through hleRdpCommand. The order is the order of commands
and, inside a draw-objects command, the order of objects. For each object that is each changed RDP
list's output in list order, then its triangles.

#### 1.5 Object lists

Start from a resolved address H. While H is not 0, for at most 65536 objects per list:

1. A is H with bits 0-2 cleared, and the type is bits 0-2 of H (taken from the resolved address).
2. Types 1 and 3 have one RDP list word, at A + 4. Types 0, 2, 4, 5, 6 and 7 have three, at A + 4,
   A + 8 and A + 12. For each list word i (0, 1, 2 in order), read it with hleRd32. If it differs
   from zsRdp entry i, set zsRdp entry i to it and run the RDP list (1.7) at hleAddress of the word.
   A word of 0 that differs is resolved too: it names segment 0's base.
3. Types 1 to 4 draw (1.6). Type 1 is a shaded triangle with 8-byte vertices at A + 8. Type 2 is a
   textured triangle with 16-byte vertices at A + 16. Type 3 is a shaded quad with 8-byte vertices
   at A + 8. Type 4 is a textured quad with 16-byte vertices at A + 16. Types 0, 5, 6 and 7 draw
   nothing.
4. Read the next word with hleRd32 at A. If it is 0, H becomes 0 and the list ends. Otherwise H
   becomes hleAddress of it.

zsRdp lasts the whole task. It is shared by both lists of a command and by every draw-objects
command and object in the task, and only the task start resets it.

#### 1.6 Drawing an object

A vertex record in RDRAM:

| Offset | Content |
|---|---|
| 0 | x, signed halfword, in quarter pixels |
| 2 | y, signed halfword, in quarter pixels |
| 4-7 | r, g, b, a, unsigned bytes |
| 8 | s, signed halfword (textured only) |
| 10 | t, signed halfword (textured only) |
| 12 | q, signed 32-bit word, "inverse w" (textured only) |

Shaded records are 8 bytes, textured records 16. A triangle has 3 records and a quad 4,
consecutive.

persp is bit 19 (0x80000) of modeH, as it stands after the object's RDP lists ran.

Each record becomes a screen vertex:
- x = hleRd16 at +0 ÷ 4, and y = hleRd16 at +2 ÷ 4. z = 0.
- r, g, b and a = the bytes at +4 to +7, each c/255, a division at run time (0.2), not hleUnit255.
- Textured: s = hleRd16 at +8 ÷ 32 when persp is set, ÷ 64 when not, and t likewise from +10. For
  w: if q ≠ 0, w = float(k) ÷ 31, where k = 0x7FFFFFFF ÷ q as an integer, truncating; if q = 0,
  w = 1.
- Shaded: s = t = 0 and w = 1.
- The 1/w field = 1 ÷ w if w ≠ 0, otherwise 1.

Save texOn, then set texOn to true for a textured object and false for a shaded one. Call
hleTriangle with vertices 0, 1, 2; for a quad, call it again with vertices 2, 1, 3. Then restore
texOn.

#### 1.7 RDP lists

Start at a resolved address a. Run at most 65536 commands. Before each command, if a is 0 the list
ends (so a list at 0 runs nothing). Each command reads its two words with hleRd32 at a and a + 4:
- Opcode 0xDF ends the list.
- Opcodes 0xE2 and 0xE3 go to hleOtherMode with high = (opcode is 0xE3), shift = bits 8-15 of the
  first word, len = bits 0-7 and bits = the second word. Then a advances by 8.
- Any other opcode, 0x00 to 0xFF, goes to hleRdpCommand at a, and a becomes the address it returns.
  So a texture rectangle takes its second word as hleRdpCommand decides, and other words pass on
  unchanged.

#### 1.8 Transform vertices (0xD6)

count = bits 24-31 of the second word, plus 1 (1 to 256). The source s is the biased DMEM offset in
bits 12-23 of the second word, and the destination d the biased offset in bits 0-11.

For each vertex i, in order (all of vertex i's reads before its writes, and its writes before
vertex i + 1):
1. x, y and z are the signed halfwords at s + 6i, s + 6i + 2 and s + 6i + 4, as floats.
2. X, Y, Z and W go through mvp (0.3).
3. Write the 16-byte record at d + 16i:

| Offset | Content |
|---|---|
| 0 | halfword, screen x: if W ≠ 0, the low 16 bits of trunc(zsTrans x + ((X ÷ W) × zsScale x)); if W = 0, 0 |
| 2 | halfword, screen y: the same with Y, zsTrans y and zsScale y |
| 4 | 32-bit word: let k = trunc(W × 31); the word is 0x7FFFFFFF ÷ k (integer, truncating) if k ≠ 0, else 0x7FFFFFFF |
| 8 | halfword: low 16 bits of trunc(X) |
| 10 | halfword: low 16 bits of trunc(Y) |
| 12 | byte, clip flags: 0x10 if X < −W, 0x01 if X > W, 0x20 if Y < −W, 0x02 if Y > W, 0x04 if W < 0.1 (the single-precision constant nearest to 0.1), added together |
| 13 | byte, fog: if W > 0, f = trunc(((Z ÷ W) × fogMul) + fogOffset), then clamped to the range 0 to 255 as an integer; otherwise 0 |
| 14 | halfword: low 16 bits of trunc(W) |

zsScale and zsTrans are 0 until a viewport move (1.11) sets them, so screen x and y are then 0.
fogMul and fogOffset are the core's fields as they stand, possibly carried from earlier tasks.

#### 1.9 Set lights (0xD1)

Let n be bits 12-19 of the second word, plus 1 (1 to 256), and a the biased DMEM offset in bits
0-11 of the second word.

1. lights (the core's field) = the smaller of n and 12.
2. The ambient colour, lightColor entry lights, components 0, 1 and 2 = DMEM bytes a, a + 1 and
   a + 2, each c/255, a division at run time (0.2), not hleUnit255.
3. For each light l from 0 to n − 1, its record is at b = a + 8 + 24l. For l below 12, lightColor
   entry l = bytes b, b + 1 and b + 2, each c/255, and lightDir entry l = the signed bytes at b + 8,
   b + 9 and b + 10 as floats, then normalized with hleNormalize. Lights 12 and up are passed over;
   they only move b on.
4. The two lookats follow the lights. Lookat j (0, then 1) comes from the record at
   c = a + 8 + 24n + 24j: the signed bytes at c + 8, c + 9 and c + 10 as floats, normalized with
   hleNormalize.

Nothing is transformed. lightDir and lookat are used as they are by 1.10.

#### 1.10 Light vertices (0xD2)

The fields are all biased DMEM offsets: the colour source cs is bits 12-23 of the first word, the
normal source ns bits 0-11 of the first word, the colour destination cd bits 12-23 of the second
word, and the texture-coordinate destination td bits 0-11 of the second word. count = bits 24-31 of
the second word, plus 1.

The command uses modelview M, projection P, and lightColor, lightDir, lights and lookat as they
stand. Vertex i uses ns + 3i, cs + 4i, cd + 4i and td + 4i. Its steps run in this order, and it is
finished before vertex i + 1 is read:

1. n0, n1 and n2 are the signed bytes at ns + 3i, + 1 and + 2, as floats.
2. e_c = n0·M_0c + n1·M_1c + n2·M_2c for c = 0, 1, 2, left to right. Normalize e with hleNormalize.
3. The colour sum starts as the ambient, lightColor entry lights. For each light l from 0 to
   lights − 1 in order, d = e0·L0 + e1·L1 + e2·L2 with L = lightDir entry l. If d > 0, then for
   k = 0, 1, 2 in order, component k of the sum gains d × (lightColor entry l, component k).
4. p_c = e0·P_0c + e1·P_1c + e2·P_2c for c = 0, 1, 2. Normalize p with hleNormalize.
5. x = p0·La0 + p1·La1 + p2·La2 with La = lookat 0. y is the same with lookat 1.
6. For k = 0, 1, 2 in order:
   - g is the unsigned byte at cs + 4i + k.
   - S is component k of the sum if it is not greater than 1, otherwise 1.
   - c = (S × g) ÷ 255.
   - The byte at cd + 4i + k becomes the low 8 bits of trunc(c × 255).
   Each component's source byte is read just before its result is written.
7. The byte at cd + 4i + 3 becomes the byte at cs + 4i + 3, copied.
8. The halfword at td + 4i becomes the low 16 bits of trunc(((x + 1) × 512) × 32), and the
   halfword at td + 4i + 2 the same with y.

#### 1.11 Move memory (0xDC)

Let the selector be the first word's bits 1-3, read as an even number (0, 2, ..., 14: the first
word AND 0x0E). dmem = bits 6-14 of the first word, times 8 (no bias). length = bits 15-23 of the
first word, times 8, plus 1. a = hleAddress of the second word.

- Selector 0 with bit 0 of the first word clear (load): for i from 0 to length − 1 in order, DMEM
  byte (dmem + i) modulo 0x1000 = RDRAM byte (a + i).
- Selector 0 with bit 0 set (save): unless dry, call n64RdramWrite(a, length), then for i from 0 to
  length − 1, RDRAM byte (a + i) = DMEM byte (dmem + i) modulo 0x1000. In dry mode nothing happens.
- Selector 4: hleReadMatrix at a into modelview. Selector 6: into projection. Selector 8: into mvp.
  mvp is not recomputed (0.3).
- Selector 12, the viewport, in this order:
  1. hleViewport at a.
  2. fogMul = the signed halfword at a + 6, and fogOffset the one at a + 14, as floats.
  3. zsScale x and y = vscale x and y × 4, and zsTrans x and y = vtrans x and y × 4. These are
     exactly the raw halfwords.
  4. texScaleS = texScaleT = 1, texLevel = 0, texTile = 0 and texOn = true.
  5. The geometry mode gains shade (0x4) and smooth shading (0x200000), in the core's own layout.
     hleSetGeometry with clear 0, set 0x200004 and f3dex2 true does this.
- Selectors 2, 10 and 14 do nothing. Bit 0 matters only to selector 0.

#### 1.12 Matrix product (0xD5)

S is bits 0-3 of the first word, T bits 16-19 of the second word, and D bits 0-3 of the second
word. The numbers 4, 6 and 8 name modelview, projection and mvp. If all three name a matrix,
D = S × T (0.3). Otherwise the command does nothing.

#### 1.13 Move word (0xDB)

The index is bits 0-7 of the first word and the offset is bits 8-23.
- Index 6, a segment: segment number (offset ÷ 4, truncated) modulo 16 gets base = bits 0-23 of the
  second word.
- Index 8, fog: fogMul = bits 16-31 of the second word and fogOffset = bits 0-15, each a signed
  halfword converted to a float.
- Any other index does nothing.

#### 1.14 Rejection

An opcode not in 1.3's table rejects the microcode:
1. Set the core's why text to "ZSort op " followed by the opcode as two uppercase hexadecimal
   digits, for example "ZSort op 7F".
2. Call hleReject.
3. Stop the task at once, running no further commands.

The core then drops the task's output and leaves this task and later ones of the same microcode
to the RSP. What the commands before it did to h, and any RDRAM they saved, stays. Opcodes inside
RDP lists (1.7) and object lists are never rejected.

#### 1.15 What lasts

- From task to task: nothing of ZSort's own. zsDmem, zsRdp, zsScale and zsTrans are set at each
  task start. The core fields it changes last as the core keeps them: fogMul, fogOffset, vscale,
  vtrans, lightColor, lightDir, texTile and texLevel. So do the zsScale and zsTrans a ZSortB task
  later reads (Part 4).
- Read before being set in a task: fogMul and fogOffset (1.8); lightColor and lightDir, with lights
  1 and the ambient in lightColor entry 1 (1.10); texTile and texLevel (hleTriangle in 1.6).

#### 1.16 Dry mode

The only difference is that move memory's save writes nothing to RDRAM. Everything else, zsDmem
included, is as in a real run.

#### 1.17 Bounds and edge cases

- At most 2²⁰ main-list commands, 65536 objects per object list, and 65536 commands per RDP list.
  Call depth is 18.
- A resolved list address of 0 ends the main list. In an RDP list it runs nothing, and in an object
  list it ends the list.
- Transform, lights and lighting wrap every DMEM byte address modulo 0x1000, including addresses
  that grow past the end during the command.
- 0xE4 and 0xE5 in the main list consume 16 or 24 bytes, as hleRdpCommand returns.
- 0xED, the scissor, is an ordinary RDP command here (0xE4 to 0xFF) and passes on unchanged.

#### 1.18 Notes

- Departs from GLideN64: GLideN64 forgets which RDP lists have run at each draw-objects command.
  The reference remembers them (zsRdp) for the whole task.
- Departs from GLideN64: object types 5 to 7 run three RDP lists in the reference. GLideN64 does
  nothing for them but follow the link.
- Departs from GLideN64: GLideN64 turns the scissor command into a viewport change. The reference
  passes it to the RDP unchanged.
- Departs from GLideN64: GLideN64 works the transform's W × 31 in double precision, divides by W
  even when it is 0, and computes fog for W = 0. The reference uses single precision, gives screen
  x and y of 0 for W = 0, and computes fog only for W > 0.
- Departs from GLideN64: Set lights normalizes both lookats and ignores GLideN64's lookat-enable
  rule. Light vertices always takes the lookat products.
- Departs from GLideN64: GLideN64 skips the material colour when the colour source field is 0xFF0
  and writes alpha 1. The reference always multiplies by the material and copies its alpha.
- Departs from GLideN64: GLideN64 ignores unknown opcodes. The reference rejects the microcode.
- Departs from GLideN64: the matrix product (0xD5) is D = S × T in the reference, with S from the
  first word. GLideN64 computes T × S. It also sums row 3's terms in reverse order. The reference's
  order (0.3) is the one to follow.


### Part 2. Turbo3D (the microcode whose code hash is 0xA9DAF288)

Turbo3D's task list is a sequence of fixed entries, each naming an optional global state, an
object state, vertices and triangles.

#### 2.1 Task start

There is nothing beyond the core's reset. The list starts at bits 0-23 of the task word at 0x30.
This is a physical address that is never resolved; it simply advances by 16 per entry.

#### 2.2 The task list

Entries are 16 bytes: four 32-bit words. Word 0 is the global-state address, word 1 the
object-state address, word 2 the vertex address and word 3 the triangle address, all segmented. The
list runs at most 65536 entries. For each entry:
1. If the object-state word is 0, the task ends.
2. If the global-state word is not 0, apply the global state (2.3).
3. Run the object (2.4).
4. Move to the next entry, 16 bytes on.

#### 2.3 Global state

Let G = hleAddress of the global-state word, using the segments as they stand before this step. The
layout is:

| Offset | Content |
|---|---|
| 0-7 | unused |
| 8 | other modes, high word (bits 0-23 used) |
| 12 | other modes, low word |
| 16-79 | 16 segment bases, 32-bit each, segment 0 first |
| 80-95 | viewport: eight signed halfwords, as hleViewport reads them |
| 96 | RDP list address (segmented) |

In this order:
1. modeH = bits 0-23 of the word at G + 8, and modeL = the word at G + 12. Emit the other-modes
   word.
2. Segment base s, for s from 0 to 15, = bits 0-23 of the word at G + 16 + 4s.
3. Call hleViewport at hleAddress of (the global-state word + 80). This is the raw 32-bit word plus
   80, wrapping at 2³², resolved with the segments just set in step 2, not at G + 80.
4. Run the RDP list (2.6) named by the word at G + 96.

#### 2.4 Object

Let S = hleAddress of the object-state word. The layout is:

| Offset | Content |
|---|---|
| 0 | render state, 32-bit |
| 4 | texture state, 32-bit |
| 8 | vertex count, unsigned byte |
| 9 | first buffer slot, unsigned byte |
| 10 | triangle count, unsigned byte |
| 11 | flag, unsigned byte |
| 12 | RDP list address (segmented) |
| 16 | other modes, high word (bits 0-23 used) |
| 20 | other modes, low word |
| 24-87 | matrix, 64 bytes, hleReadMatrix format |

In this order:
1. texTile = bits 0-2 of the texture state, texLevel = 0, texOn = bit 1 (0x2) of the render state,
   and texScaleS = texScaleT = 1.
2. modeH = bits 0-23 of the word at S + 16, and modeL = the word at S + 20. Emit the other-modes
   word.
3. If the flag is not 1, hleReadMatrix at S + 24 straight into mvp. modelview and projection are
   untouched. With flag 1, mvp stays as the previous object, or the task start, left it.
4. Call hleSetGeometry with clear = 0x30000 (lighting and fog), set = the render state OR 0x2205,
   in Fast3D layout. 0x2205 adds z-buffer, shade, smooth shading and cull back. The render state's
   own bits are kept as 0.5 converts them, so lighting or fog come back on if it has them.
5. If the flag is 2 and the vertex word and the triangle word are both non-zero, take the
   pre-transformed path (2.5). Otherwise take the transformed path:
   a. If the vertex word is not 0, call hleLoadVertices with the vertex word as given (it resolves
      it), first = the byte at S + 9 and count = the byte at S + 8. It loads the usual 16-byte
      vertices into the core's buffer, lit, texture-generated and fogged as the geometry mode
      says.
   b. Run the RDP list (2.6) named by the word at S + 12.
   c. If the triangle word is not 0, let T = hleAddress of it. For each triangle i from 0 to the
      triangle count minus 1, call hleDrawTriangle on the buffer vertices given by the unsigned
      bytes at T + 4i, T + 4i + 1 and T + 4i + 2. The byte at T + 4i + 3 is unused. Indices are not
      checked here; hleDrawTriangle passes over those of 64 and up.

#### 2.5 The pre-transformed path

This is flag 2 with both a vertex word and a triangle word. Let V = hleAddress of the vertex word
and T = hleAddress of the triangle word.

1. Run the RDP list (2.6) named by the word at S + 12.
2. For each triangle i from 0 to the triangle count minus 1, its corner indices are the unsigned
   bytes at T + 4i, T + 4i + 1 and T + 4i + 2. If any index is at or above the vertex count, skip
   the triangle.
3. Otherwise each corner j comes from the 16-byte record at E = V + 16 × (index j):

| Offset | Content |
|---|---|
| 0 | x, signed halfword, quarter pixels |
| 2 | y, signed halfword, quarter pixels |
| 4 | z, signed 32-bit word, s15.16 in the viewport's depth units |
| 8 | s, signed halfword, s10.5 |
| 10 | t, signed halfword, s10.5 |
| 12-15 | r, g, b, a, unsigned bytes |

   The screen vertex is:
   - x = hleRd16 at E ÷ 4, and y = hleRd16 at E + 2 ÷ 4.
   - z = ((float(the signed word at E + 4) ÷ 65536) × 32) ÷ 32767, clamped to the range 0 to 1.
   - 1/w = 1.
   - r, g, b and a = the bytes at E + 12 to E + 15, each c/255: a division at run time in the
     current rounding mode (0.2), not hleUnit255.
   - s = hleRd16 at E + 8 ÷ 32, and t = hleRd16 at E + 10 ÷ 32.
4. Call hleTriangle with corners 0, 1 and 2, in that order. There is no clipping and no culling,
   and texOn, texTile and the geometry mode are as 2.4 set them.

hleLoadVertices is not called on this path, and the core's vertex buffer is untouched.

#### 2.6 Turbo3D's RDP lists

This is shared with T3DUX. Given a segmented word: if it is 0, nothing runs. Otherwise let
a = hleAddress of it and run at most 65536 commands, each reading its two words at a and a + 4.
Unlike ZSort's lists, an address that becomes 0 during the list does not end it:
- Both words 0: the list ends.
- Opcode 0xE4 or 0xE5, a texture rectangle: hleEmit the command's two words as one 64-bit word
  (first word in bits 32-63). Then hleEmit the words at a + 8 and a + 12 the same way, as its second
  word, unchanged. a advances by 16. hleRdpCommand is not used for these, so 16 bytes are taken
  whatever follows.
- Any other opcode: if it is 0xF5 (Set Tile), store the first word in t3duxTile entry 0 and the
  second in entry 1. Then call hleRdpCommand at a, and a becomes the address it returns. 0xDF,
  0xE2, 0xE3 and every other opcode pass to the RDP that way; none of them ends the list or is
  treated as a display-list command.

#### 2.7 What Turbo3D sends to the RDP

For each entry, in order:
1. With a global state: its other-modes word, then its RDP list's output.
2. The object's other-modes word.
3. On the pre-transformed path: the RDP list's output, then each triangle's hleTriangle output in
   order.
4. On the transformed path: the RDP list's output (hleLoadVertices sends nothing), then each
   triangle's hleDrawTriangle output in order.

#### 2.8 What lasts, dry mode, bounds

- From task to task: t3duxTile, written by Set Tile in any Turbo3D or T3DUX RDP list. The core
  fields Turbo3D sets last as the core keeps them: vscale, vtrans, texTile, texLevel, and the vertex
  buffer through hleLoadVertices. Within a task, mvp carries from object to object, and the
  segments, set by a global state, carry to later entries.
- Read before being set: hleLoadVertices uses lights (1 from the reset), lightColor and lightDir
  carried from earlier tasks, and fogMul and fogOffset, when the render state turns lighting or fog
  on. hleDrawTriangle uses vscale and vtrans, which may carry from an earlier task if no global
  state came first.
- Dry mode: nothing differs. Turbo3D writes no RDRAM and touches no SP register.
- Bounds: at most 65536 entries and 65536 RDP-list commands. Vertex count and triangle count are
  bytes, 0 to 255.

#### 2.9 Notes

- Departs from GLideN64: on the pre-transformed path the reference makes z from the s15.16 word as
  above, 1/w 1, and draws each triangle directly with hleTriangle, without clipping or culling.
  Triangles with an index at or above the vertex count are skipped. GLideN64's own drawing differs.
- The viewport address in 2.3 step 3 uses the new segments on the raw word plus 80, as GLideN64
  does too. If the segment's base changed, the viewport is read from a different place than G + 80.
- An RDP list ends at a command whose two words are both 0. GLideN64 ends it when the two words'
  32-bit sum is 0. The reference's rule is the one to follow.
- Set Tile in Turbo3D's lists updates t3duxTile, so a later T3DUX task can see a Set Tile from a
  Turbo3D task.


### Part 3. T3DUX (the microcode whose code hash is 0xEE50B3B1)

T3DUX is Turbo3D's layout with 8-byte vertices whose colours come from a table, and 8-byte triangles
that carry texture-coordinate indices into the same table and a palette number.

#### 3.1 Task start and list

There is nothing beyond the core's reset. The list starts at bits 0-23 of the task word at 0x30 and
is never resolved. Entries are 24 bytes: six 32-bit words. Word 0 is the global state, word 1 the
object state, word 2 the vertices, word 3 the triangles, word 4 the colour table, and word 5 a store
address that is unused. The list runs at most 65536 entries; an object-state word of 0 ends the
task; a non-zero global-state word is applied exactly as in 2.3; then the object (3.2) runs; then
the next entry, 24 bytes on.

#### 3.2 Object

Let S = hleAddress of the object-state word, and C = hleAddress of the colour-table word, resolved
even when the word is 0 (it then names segment 0's base). The layout is:

| Offset | Content |
|---|---|
| 0 | render state, 32-bit |
| 4 | geometry byte |
| 5 | texture mode byte |
| 6 | vertex count, unsigned byte |
| 7 | unused |
| 8 | triangle count, unsigned byte |
| 9 | matrix flag byte |
| 10-11 | unused |
| 12 | RDP list address (segmented) |
| 16 | other modes, high word (bits 0-23 used) |
| 20 | other modes, low word |
| 24-87 | matrix, hleReadMatrix format |

texturing means the texture mode byte is not 1. flat means bits 0-3 of the geometry byte are all 0.

In this order:
1. texTile = 0, texLevel = 0, texOn = texturing, and texScaleS = texScaleT = 1.
2. modeH = bits 0-23 of the word at S + 16, and modeL = the word at S + 20. Emit the other-modes
   word.
3. If bit 0 of the matrix flag is clear, hleReadMatrix at S + 24 straight into mvp.
4. Call hleSetGeometry with clear = 0x30000, set = the render state OR 0x2205, in Fast3D layout, as
   in 2.4.
5. Vertices: if the vertex word is not 0, let V = hleAddress of it. For i from 0 to the vertex count
   minus 1, the 8-byte vertex at V + 8i holds signed halfwords x, y and z at +0, +2 and +4; bytes 6
   and 7 are unused. Entry i of t3duxVertices becomes:
   - X, Y, Z and W through mvp (0.3), the halfwords converted to floats. hleVertexPosition may be
     used only if it computes exactly this, with mvp and no other step.
   - r, g, b and a = the unsigned bytes at C + 4i, C + 4i + 1, C + 4i + 2 and C + 4i + 3, each
     c/255, a division at run time (0.2), not hleUnit255. Vertex i takes colour-table entry i.
   - s = t = 0.

   There is no lighting, no fog and no texture scale, whatever the render state says. When the
   vertex word is 0, t3duxVertices keeps what an earlier object or task left there.
6. Run the RDP list (2.6) named by the word at S + 12. Set Tile there updates t3duxTile.
7. If the triangle word is 0, the object is done.
8. Let keep = t3duxTile entry 1 as it is now. Then clear bits 20-23 (the palette) of t3duxTile entry
   1. This change lasts: the stored word keeps the cleared palette. Let T = hleAddress of the
   triangle word.
9. For each triangle i from 0 to the triangle count minus 1, the 8-byte record at E = T + 8i holds
   unsigned bytes v0, v1 and v2 at E, E + 1 and E + 2, flag at E + 3, texture indices k0, k1 and k2
   at E + 4, E + 5 and E + 6, and palette at E + 7. In this order:
   a. If texturing and the palette byte is not 0: candidate = t3duxTile entry 1 OR (palette ×
      2²⁰), a 32-bit word. A palette above 15 sets bits 24-27 too. If candidate differs from keep,
      set keep = candidate and hleEmit the 64-bit word with t3duxTile entry 0 in bits 32-63 and
      candidate in bits 0-31: the stored Set Tile again, with this palette.
   b. If v0, v1 or v2 is at or above the vertex count, go to the next triangle. Step a has already
      happened.
   c. For j = 0, 1, 2, the core's buffer vertex j (field v, entries 0 to 2) becomes a copy of
      t3duxVertices entry vj, all ten fields. Then:
      - If texturing: w = hleRd32 at C + 4 × kj. s = (bits 16-31 of w as a signed halfword) ÷ 32,
        and t = (bits 0-15 as a signed halfword) ÷ 32.
      - If flat: r, g, b and a = the unsigned bytes at C + 4 × flag, + 1, + 2 and + 3, each c/255,
        a division at run time (0.2), not hleUnit255.
        These are the same for all three corners, alpha included.
   d. Call hleDrawTriangle on buffer vertices 0, 1 and 2. It rejects, clips, culls (cull back is
      always on from 0x2205) and projects as usual. Smooth shading is always on, so it never takes
      a flat colour of its own.

#### 3.3 What T3DUX sends to the RDP

For each entry: the global state's output (as 2.7). Then the object's other-modes word. Then its
RDP list's output. Then, for each triangle in order, the re-sent Set Tile word if 3.2 step 9a sends
one, followed by that triangle's hleDrawTriangle output.

#### 3.4 What lasts, dry mode, bounds

- From task to task: t3duxVertices (256 entries, of which up to 255 are used) and t3duxTile, which
  keeps its cleared palette bits. The core fields carry as in 2.8. The core's vertex buffer entries
  0 to 2 are overwritten per triangle.
- Dry mode: nothing differs.
- Bounds: as Turbo3D. The colour table is read at C + 4 × (a byte), so within 1020 bytes of C.

#### 3.5 Notes

- Departs from GLideN64: palette changes compare the whole second word (keep) rather than only the
  palette nibble, and the candidate takes the palette byte's bits above the nibble as well.
- Vertices are never lit or fogged in the reference, whatever the render state's lighting and fog
  bits. hleDrawTriangle still makes new corners' fog from their depth when the geometry mode has
  fog, as it always does.


### Part 4. ZSortB (the microcode whose code hash is 0x57C8BE85)

ZSortB is a ZSort with its own command numbers. The task has two lists, a main list and a sub list,
and waits for the CPU twice per frame: at the main list's end, until the CPU sets signal 0, and at
any wait command, which raises signal 3 and an SP interrupt and waits for the CPU to clear it. Its
data memory is the SP's real DMEM, which the CPU reads, transformed vertices included, while the
task waits. It also has audio commands working in DMEM.

The SP status signal bits are: signal 0 = bit 7 (0x80), signal 1 = bit 8 (0x100), signal 2 = bit 9
(0x200), signal 3 = bit 10 (0x400), signal 4 = bit 11 (0x800). They are in the SP status register,
the core's sp status field.

#### 4.1 DMEM

- When not dry, the DMEM is the SP's own: bytes 0 to 0xFFF of the SP memory. Every read and write
  below goes to it live, and nothing of it is copied privately. The CPU may read or change it while
  the task waits, and the next run must see those changes.
- In dry mode the DMEM is zsDmem.
- zsMem designates the one in use. It is chosen again at the start of every run (4.4), from the dry
  field as it then stands.
- There is no bias: a 12-bit DMEM field is the offset itself.
- Places with a fixed meaning:

| Offset | Use |
|---|---|
| 0-11 | audio scratch: samples, the 8 bytes the table-load command brings in, the address it stores at 8 |
| 0x10 | 32-bit word: the audio mix's destination offset; also where a move word that sets zsbInvw writes |
| 0x30 onward | decoded and resampled audio samples |
| 0x730 | the fog table is captured when moved in here |
| 0x904, 0x906 | the two mix volumes |
| 0xC20-0xE1F | the buffer the clear command zeroes |
| 0x830, 0x870, 0x8B0 | names of modelview, projection and mvp in commands; the matrices themselves are the core's floats, not DMEM |

#### 4.2 Task start

After the core's reset, in this order:

1. Let data be bits 0-23 of the task word at 0x18 and size the whole task word at 0x1C (unsigned).
2. Not dry: for each i from 0 to 0xFBF where i is below size, DMEM byte i (the SP's) = RDRAM byte
   (data + i). Bytes from size up to 0xFBF, and all of 0xFC0 to 0xFFF (where the task block is),
   keep what they held.
   Dry: zsDmem byte i, for i from 0 to 0xFFF, = RDRAM byte (data + i) when i is below size,
   otherwise 0.
3. zsRdp entries 0, 1 and 2 = 0.
4. If zsbInit is false: set zsbInit = true, zsbInvw = 10.0, both zsbMask entries = 0, all 256
   zsbFog bytes = 0 and all 64 zsbTable entries = 0. This happens once, ever (zsbInit is kept in
   save states and starts false).
5. zsbPc entry 0 (the main list) = bits 0-23 of the task word at 0x30. zsbPc entry 1 (the sub list)
   = bits 0-23 of the task word at 0x38, the task block's yield-data word. Neither is resolved.
6. zsbList = 0. Both zsbEnded entries = false. zsbSignal = false. zsbDone = false.
7. Not dry: in the SP status, clear signals 1 and 2 and set signal 4.
8. Run (4.4).

zsScale and zsTrans are not reset. They carry over from earlier tasks, ZSortB's own or a ZSort
task's zeros, until a viewport move sets them.

#### 4.3 Outcomes of a run

A run ends in one of three ways:
- Done. Both lists have ended (zsbDone = true), or the step budget ran out (zsbDone = true). In dry
  mode a stop at a wait also ends the task, with zsbDone still false. The waiting field is false:
  the task is over.
- Waiting. Not dry: the waiting field = true. The core finishes and later calls hleResumeTask (4.8).
- Rejected. ZSortB never rejects.

#### 4.4 A run

A run happens at task start and at each resume:

1. The waiting field = false. zsMem = zsDmem if the dry field is set, otherwise the SP's DMEM.
2. Repeat at most 2²² (4,194,304) steps, counted afresh for each run. Every command is one step,
   the two list ends included.
   a. pc = zsbPc entry zsbList. Read the first and second words with hleRd32 at pc and pc + 4. Let
      next = pc + 8.
   b. Act on the opcode (4.5).
   c. Unless the command says otherwise, set zsbPc entry zsbList = next.
3. If the steps run out, set zsbDone = true and end the run, not waiting.

#### 4.5 Commands

| Opcode | Effect |
|---|---|
| 0x02 | End of the main list (4.6). |
| 0x1A | End of the sub list (4.6). |
| 0x12 | Wait for the CPU (4.6). |
| 0x04 | Move memory (4.11). |
| 0x06 | Move word (4.12). |
| 0x08 | Transpose (4.13). |
| 0x0A | Matrix product (4.13). |
| 0x0C | Transform vertices (4.9). |
| 0x0E | RDP list: if the second word is 0, nothing; otherwise run the RDP list (4.7) at hleAddress of the second word. |
| 0x10 | Draw objects: the object list (4.10) at hleAddress of the first word, then the one at hleAddress of the second word. |
| 0x14 | Texture coordinates from normals (4.14). |
| 0x18 | Transform the lookats (4.14). |
| 0x1C | Audio: mix (4.15). |
| 0x1E | Clear: DMEM bytes 0xC20 to 0xE1F (512 bytes) = 0. |
| 0x22 | Audio: load table (4.15). |
| 0x24 | Audio: decode ADPCM (4.15). |
| 0x26 | Audio: send a word (4.15). |
| 0xDD to 0xFF | The RDP-side handler (4.7). next = the address it returns. |
| any other below 0xDD | Nothing. This includes 0x00, 0x16, 0x20 and every odd opcode. Never rejected. |

Every hleAddress in this part sees all segments at 0, because the core's reset zeroes them and
ZSortB never sets one. A resolved address is therefore bits 0-23 of the word. This is stated so
the implementer knows; calling hleAddress gives the same result.

#### 4.6 List ends and waits

The two list ends act on fixed entries, whichever list they were read from. 0x02 only ever writes
zsbPc entry 0 and sets zsbList to 1. 0x1A only ever writes zsbPc entry 1 and sets zsbList to 0.
Neither advances the entry of the list it was read from unless that is the fixed entry. Every
outcome that ends the run leaves both zsbPc entries and zsbList unchanged. In what follows, pc is
the address the command was read from.

**0x02, end of the main list.**
- If zsbEnded entry 1 is set: set zsbDone = true and end the run (done). zsbEnded entry 0 is not
  set. Both zsbPc entries and zsbList are unchanged, so the running list's entry still points at
  this 0x02.
- Otherwise set zsbEnded entry 0 = true. Then:
  - If signal 0 is clear: end the run. Not dry, the waiting field = true. Dry, the task just ends.
    Both zsbPc entries and zsbList are unchanged, so the next run reads this command again.
  - If signal 0 is set: not dry, clear signal 0 (dry leaves it set). Then set zsbPc entry 0 =
    pc + 8 and zsbList = 1. zsbPc entry 1 is not changed. The next step reads from zsbPc entry 1.

**0x1A, end of the sub list.**
- If zsbEnded entry 0 is set: set zsbDone = true and end the run (done). zsbEnded entry 1 is not
  set. Both zsbPc entries and zsbList are unchanged, so the running list's entry still points at
  this 0x1A.
- Otherwise set zsbEnded entry 1 = true, zsbPc entry 1 = pc + 8 and zsbList = 0. zsbPc entry 0 is
  not changed. The next step reads from zsbPc entry 0.

**A list end read from the other list.** Because the entries are fixed, such a command never moves
the list it was read from on:
- 0x02 read from the sub list (zsbList is 1 and pc is zsbPc entry 1):
  - With zsbEnded entry 1 set, it ends the run done, as above.
  - Otherwise zsbEnded entry 0 = true. With signal 0 clear, the run waits (dry: ends), and zsbPc
    entry 1 still points at this 0x02.
  - With signal 0 set: not dry, signal 0 is cleared. zsbPc entry 0 = pc + 8, an address in the sub
    list, and zsbList stays 1. zsbPc entry 1 still points at this 0x02, so the next step reads the
    same command again.
  - Not dry, signal 0 is now clear, so that next step waits. Each time the CPU sets signal 0 again,
    the same happens once more. Nothing in this case can set zsbEnded entry 1, so the task never
    finishes.
  - Dry, signal 0 stays set. The command repeats, one step each time, rewriting zsbPc entry 0 with
    the same value, until the run's 2²² steps are used up. The run then ends done (4.4 step 3).
- 0x1A read from the main list (zsbList is 0 and pc is zsbPc entry 0):
  - With zsbEnded entry 0 set, it ends the run done, as above.
  - Otherwise zsbEnded entry 1 = true, zsbPc entry 1 = pc + 8, an address in the main list, and
    zsbList stays 0. zsbPc entry 0 still points at this 0x1A, so the next step reads the same
    command again. zsbEnded entry 0 is still clear, so it does the same again.
  - This repeats, one step each time, until the run's 2²² steps are used up. The run then ends done
    (4.4 step 3), dry or not.

**0x12, wait for the CPU.**
1. If zsbSignal is false and not dry: in the SP status, clear signals 1 and 2 and set signal 3.
   Then raise the SP interrupt (n64Interrupt with MI_SP, set). This does not depend on the SP's
   interrupt-on-break bit.
2. Then, if dry or signal 3 is set: set zsbSignal = true and end the run. Not dry, the waiting field
   = true; dry, the task just ends. zsbPc is not moved, so the next run executes this command again,
   and with zsbSignal true it does not raise anything again.
3. Otherwise (signal 3 clear, not dry): zsbSignal = false, zsbPc entry zsbList = pc + 8, and go on.

So in the usual flow the main list runs and ends at 0x02, waiting for signal 0. The CPU sets it,
and the sub list runs. Its 0x1A sees the main list ended and finishes the task. Waits at 0x12 can
come in either list.

#### 4.7 The RDP-side handler and RDP lists

The handler is used for opcodes 0xDD to 0xFF in the two lists, and for every command in an RDP
list. Given pc and the two words, it returns the next address:

| Opcode | Effect | Next |
|---|---|---|
| 0xDD | Update mask: zsbMask entry 0 = the first word OR 0xFF000000; zsbMask entry 1 = the second word. | pc + 8 |
| 0xDE | Triangle setup: texScaleS = texScaleT = 1, texLevel = bits 3-5 of the second word, texTile = bits 0-2 of the second word, texOn = true. The geometry mode gains shade (0x4) and smooth shading (0x200000), in the core's layout. Nothing is sent. | pc + 8 |
| 0xDF, 0xE1, 0xF1 | Nothing. In a list this does not end it. | pc + 8 |
| 0xE2, 0xE3 | Other modes, F3DEX2-style. Let a = bits 0-4 and b = bits 8-12 of the first word. The mask is a + 1 consecutive one bits whose highest is bit 31 − b; bits that would fall below bit 0 are dropped. (The word 0x80000000 shifted right arithmetically by a, then shifted right logically by b, gives this.) Call hleOtherModeMask with high = (opcode is 0xE3), that mask, and bits = the second word, unmasked. It emits the other-modes word. | pc + 8 |
| 0xEF | Masked Set Other Modes: modeH = ((first word AND zsbMask entry 0) OR (modeH AND NOT zsbMask entry 0)), then keep bits 0-23. modeL = (second word AND zsbMask entry 1) OR (modeL AND NOT zsbMask entry 1). Emit the other-modes word. While both masks are 0 (from the first task's start), this changes nothing but cutting modeH to 24 bits, and still emits. | pc + 8 |
| any other | Call hleRdpCommand with pc and the two words. It sends the command, handles texture rectangles' second words and records 0xEF. | what it returns |

An RDP list starts at a resolved address a. Run at most 65536 commands. Before each command, if a
is 0 the list ends (so a list at 0 runs nothing). Each command reads its two words with hleRd32 at a
and a + 4. Opcode 0xDF ends the list. Any other opcode goes to the handler, and a becomes the
address it returns.

#### 4.8 Waiting, resuming, and the core's scheduling

The module's side:
- hleRunTask runs 4.2, which ends in a run.
- hleWaitsForSignal(h) is true while the ZSORTB task waits (the waiting field set).
- hleResumeTask(n, h) does a run (4.4) from zsbPc and zsbList as they are, and returns true.
- Nothing is reset at a resume. zsbPc, zsbList, both zsbEnded entries, zsbSignal, zsbDone, zsRdp,
  the matrices, lookat, texture state, modes, geometry and the dry field all stay as the last run
  left them.

The core's side, as the reference did it, for context:
1. After the start run and after each resume, the core finishes. It sends the output so far.
2. If the task is waiting (not dry) and hleWaitsForSignal is true, the core sets the look-again time
   2²⁰ CPU cycles ahead. The SP stays busy, not halted, for the CPU.
3. Any CPU write to the SP status that sets or clears a signal reaches hleSignalled. While the
   ZSORTB task waits and its look-again time is still ahead, the core brings that time forward to
   now.
4. When the look-again time comes, the core calls hleResumeTask whether or not the right signal
   changed. The run checks again, and may wait again.
5. When a run ends done, the task ends 4096 + 64 × N cycles later (0.10). The core then sets halt,
   broke and signal 2 (0x203) in the SP status, and interrupts if interrupt-on-break is set.

The core's yield check in hleSignalled also looks at signal 0. It only acts when the task is not
waiting, so it does not interfere while ZSortB waits at 0x02. It can act in the busy time after the
last run: it needs signal 0 set, a task of type 1, a non-zero task word at 0x38 (always true for
ZSortB, whose sub list is there), and more than 4096 cycles left. Then the task ends early as
yielded (0x103). That is the core's behaviour, unchanged, and needs nothing from the module.

#### 4.9 Transform vertices (0x0C)

count = bits 24-31 of the second word, plus 1. The source src is bits 12-23 of the second word and
the destination dst is bits 0-11, both unbiased. f = zsbInvw as it stands.

For each vertex i in order (reads before writes, as in 1.8):
1. x, y and z are the signed halfwords at src + 6i, + 2 and + 4. X, Y, Z and W go through mvp.
2. iw = f if W ≤ 0, otherwise 1 ÷ W.
3. xw = X × iw, clamped to the range −f to f: below −f gives −f, otherwise above f gives f. yw is
   the same with Y.
4. fog = trunc((W × (fogMul ÷ 65536)) + fogOffset), then clamped to the range −128 to 127 as an
   integer.
5. Write the 16-byte record at dst + 16i:

| Offset | Content |
|---|---|
| 0 | halfword: low 16 bits of trunc(zsTrans x + (xw × zsScale x)) |
| 2 | halfword: low 16 bits of trunc(zsTrans y + (yw × zsScale y)) |
| 4 | 32-bit word: let k = trunc(W × f); 0x7FFFFFFF ÷ k (integer, truncating) if k ≠ 0, else 0x7FFFFFFF |
| 8 | halfword: low 16 bits of trunc(X) |
| 10 | halfword: low 16 bits of trunc(Y) |
| 12 | byte, flags: 0x10 if X ≥ W, 0x20 if Y ≥ W, 0x40 if Z ≥ W, 0x01 if X ≤ −W, 0x02 if Y ≤ −W, 0x04 if Z ≤ −W, added together |
| 13 | byte: zsbFog entry (fog + 128) |
| 14 | halfword: low 16 bits of trunc(W) |

#### 4.10 Object lists and drawing

An object list starts at a resolved address H. While H is not 0, for at most 65536 objects:
1. A = H with bits 0-2 cleared, and the kind = bits 0-2 of H.
2. Kinds 0, 2 and 4: for list word i = 0, 1, 2 in order, read the word at A + 4 + 4i. If it
   differs from zsRdp entry i, set zsRdp entry i to it, and if the word is not 0, run the RDP list
   (4.7) at hleAddress of it. Then kind 2 draws a triangle of 3 vertices at A + 16, kind 4 draws a
   quad of 4 vertices at A + 16, and kind 0 draws nothing.
3. Kinds 1, 3, 5, 6 and 7 do nothing: no lists, no draw.
4. H = hleAddress of the word at A. A next word of 0 ends the list, since all segments are 0.

zsRdp lasts the whole task, across both lists, every object command, and waits. Only the task
start resets it.

The vertex record is 16 bytes:

| Offset | Content |
|---|---|
| 0, 2 | x, y: signed halfwords, quarter pixels |
| 4-7 | r, g, b, a: unsigned bytes. Also read together as a signed 32-bit word, the colour word. |
| 8, 10 | s, t: signed halfwords |
| 12 | q: signed 32-bit word |

persp is bit 19 of modeH, after the object's RDP lists ran. Each record becomes a screen vertex:
- x = hleRd16 at +0 ÷ 4, y = hleRd16 at +2 ÷ 4, and z = 0.
- w = 1 if q equals the colour word or q < 0. Otherwise w = float(k) ÷ zsbInvw, where
  k = 0x7FFFFFFF ÷ q (truncating) if q ≠ 0, else 0x7FFFFFFF.
- The 1/w field = 1 ÷ w if w ≠ 0, otherwise 1.
- r, g, b and a = the bytes at +4 to +7, each c/255, a division at run time (0.2), not hleUnit255.
- s = hleRd16 at +8 ÷ (32 if persp is set, else 64). t is the same from +10.

Save texOn and set it to true. Call hleTriangle on vertices 0, 1 and 2; for a quad, call it again on
2, 1 and 3. Then restore texOn.

#### 4.11 Move memory (0x04)

save = bit 23 of the first word. length = bits 12-22 of the first word, plus 1 (1 to 2048).
off = bits 0-11 of the first word. a = hleAddress of the second word. Take the first case that
applies:

1. off is 0x830, 0x870 or 0x8B0, naming modelview, projection or mvp:
   - Load: hleReadMatrix at a into that matrix.
   - Save: unless dry, call n64RdramWrite(a, 64). Then for each element number e from 0 to 15:
     - Take the element × 65536, a single-precision product, exact unless it overflows.
     - Round it to a 64-bit integer v in the current rounding mode (0.2): to nearest, ties to
       even, only when that is the mode; toward zero, up or down in the other modes. It is not
       truncated unless the mode is toward zero.
     - A NaN, or a value outside the 64-bit range, gives −2⁶³.
     - Keep v's low 32 bits. Bits 16-31
     of those go to the halfword at a + 2e and bits 0-15 to the halfword at a + 32 + 2e,
     big-endian, each byte address modulo 8 MiB. Dry: nothing.

   length is ignored either way.
2. off is 0, the viewport, whatever save says:
   - hleViewport at a.
   - fogMul = the signed halfword at a + 6, and fogOffset the one at a + 14, as floats.
   - zsScale x and y = vscale × 4, and zsTrans x and y = vtrans × 4.

   Unlike ZSort, no texture or geometry change.
3. off + length is greater than 0x1000: nothing at all.
4. Otherwise, in this order:
   a. If off is 0x730: zsbFog entries 0 up to the smaller of length and 256, minus 1, = RDRAM bytes
      a, a + 1 and so on. This happens for a save too, and reads RDRAM before step b writes it.
   b. Load: DMEM bytes off to off + length − 1 = RDRAM bytes a to a + length − 1, in order. These
      DMEM addresses never wrap. Save: unless dry, call n64RdramWrite(a, length), then RDRAM bytes
      a onward = DMEM bytes off onward. Dry: no write.

#### 4.12 Move word (0x06)

1. If bits 0-11 of the first word are exactly 0x010, and the opcode of the next command (the top
   byte of the RDRAM word at pc + 8, in the list now running) is 0x04: zsbInvw = the second word,
   read as an unsigned 32-bit integer and converted to a float.
2. Then write the second word, big-endian, as the 32-bit word at DMEM offset (bits 2-11 of the
   first word) × 4. Bits 0-1 are ignored for the address but count in step 1's test.

#### 4.13 Transpose (0x08) and matrix product (0x0A)

Matrix names: 0x830 is modelview, 0x870 projection and 0x8B0 mvp. Any other value names nothing.

- Transpose: bits 0-11 of the second word name a matrix. If it names none, nothing happens.
  Otherwise its upper-left 3 × 3 is transposed in place: the new m_rc = the old m_cr for r and c in
  0 to 2. Row 3 and column 3 stay as they are.
- Matrix product: A is named by bits 0-11 of the first word, B by bits 16-27 of the second word,
  and D by bits 0-11 of the second word. If all three name a matrix, D = A × B (0.3). Otherwise
  nothing happens.

#### 4.14 Lookats and texture coordinates

**0x18, transform the lookats.** Let b = bits 0-11 of the second word, plus 24 if bits 12-31 of the
second word are all 0. The first word is unused. For l = 0, then 1, with r = b + 24l:
1. d0, d1 and d2 = the signed bytes at r + 16, r + 17 and r + 18, each ÷ 256.
2. v_c = M_0c·d0 + M_1c·d1 + M_2c·d2 for c = 0, 1, 2, where M is modelview, left to right.
3. len = v0·v0 + v1·v1 + v2·v2, left to right.
4. k = 1 ÷ (square root of len) if len ≠ 0, otherwise 256. Then if k > 256, k = 256. The square
   root and the division are single precision, each rounded in the current mode (0.2).
5. Lookat l = (v0 × k, v1 × k, v2 × k).

No light colour, direction or count is read or changed.

**0x14, texture coordinates from normals.** count = bits 24-31 of the second word, plus 1. The
normals are at N = bits 0-11 of the first word, and the output goes to T = bits 0-11 of the second
word. Bits 12-23 of both words are unused. For vertex i in order:
1. e0, e1 and e2 = the signed bytes at N + 3i, + 1 and + 2, each ÷ 256.
2. x = e0·La0 + e1·La1 + e2·La2, with La = lookat 0. y is the same with lookat 1. These are the
   lookats as they stand: 0x18's, or the task start's (1, 0, 0) and (0, 1, 0).
3. The halfword at T + 4i = the low 16 bits of trunc((x + 0.5) × 1024). The halfword at T + 4i + 2
   is the same with y.

No colour is computed or written.

#### 4.15 Audio commands

**0x26, send a word.**
1. The 32-bit word at DMEM offset (bits 2-11 of the first word) × 4 is copied to DMEM 0-3.
2. Unless dry: d = hleAddress of the second word. Call n64RdramWrite(d, 8), then RDRAM bytes d to
   d + 7 = DMEM bytes 0 to 7.

**0x22, load table.**
1. t = hleAddress of the first word. For row r from 0 to 7 and column c from 0 to 7, zsbTable
   entry (r, c) = hleRd16 at t + 16r + 2c (signed).
2. s = hleAddress of the second word. DMEM bytes 0 to 7 = RDRAM bytes s to s + 7.
3. The 32-bit word at DMEM 8 = s, the resolved 24-bit address.

**0x24, decode ADPCM.**
1. src = hleAddress of the second word, plus bits 12-15 of the first word. remaining = bits 0-11 of
   the first word. dst = 0x30. p1 = the signed halfword at DMEM 0, and p2 the one at DMEM 2.
2. While remaining > 0, one frame (9 bytes) at a time:
   a. head = the unsigned RDRAM byte at src; src moves on by 1.
   b. row = (bits 0-3 of head) × 2. If row > 6, that is if bits 0-3 are 4 or more, the command
      stops here.
   c. scale = 2 to the power (bits 4-7 of head), taken as a signed 16-bit value, so a power of 15
      gives −32768.
   d. Two halves of 8 samples each. For each half:
      - Read four signed bytes at src to src + 3; src moves on by 4. Each byte b (0 to 3) gives two
        nibbles: q_2b is the byte shifted right arithmetically by 4 (its signed high nibble, −8 to
        7), and q_2b+1 is its low 4 bits sign-extended (−8 to 7).
      - For i from 0 to 7, in 32-bit integers with wrap-around:
        1. S is the sum, for j from 0 to i − 1 in order of j, of zsbTable entry (row + 1,
           i − 1 − j) × q_j.
        2. S = S + q_i × 2048.
        3. S = S × scale.
        4. P = p1 × (zsbTable entry (row, i)) + p2 × (zsbTable entry (row + 1, i)).
        5. out_i = the low 16 bits of ((S × 32 + P × 32) shifted right arithmetically by 16),
           taken as a signed value (−32768 to 32767). The products and the sum wrap in 32 bits.
        6. Write out_i as the halfword at DMEM dst + 2i.
      - Then p1 = out_6 and p2 = out_7, both signed as in step 5, and dst = dst + 16. The next half,
        and the next frame, use these p1 and p2 in step 4.
   e. remaining = remaining − 9.

**0x1C, mix.**
1. count = bits 24-31 of the second word (0 to 255).
2. step = (bits 16-23 of the first word) + (bits 0-15 of the first word) ÷ 65536, and start =
   (bits 16-23 of the second word) + (bits 0-15 of the second word) ÷ 65536. Both are exact
   floats.
3. dst = the 32-bit word at DMEM 0x10. vol0 = the unsigned halfword at DMEM 0x904, and vol1 the one
   at 0x906. All three are read once, before the loop.
4. For i = 0, 4, 8 and so on while i < count, and for j = 0, 1, 2, 3 within each i (4 × the ceiling
   of count ÷ 4 passes in all):
   a. pos = ((float(i) × step) + (float(j) × step)) + start.
   b. whole = pos truncated toward zero, and frac = the absolute value of (pos − whole), which is
      exact. idx = whole as an integer, × 2.
   c. a = the signed halfword at DMEM 0x30 + idx, and b = the one at 0x32 + idx, with the usual
      wrap. diff = the low 16 bits of (b − a), as a signed value. left = the signed halfword at DMEM
      dst.
   d. f16 = trunc(frac × 65536), from 0 to 65535.
   e. sample = the low 16 bits, as a signed value, of ((a × 65536 + diff × f16) shifted right
      arithmetically by 16), with the sum in 32-bit wrap-around.
   f. The halfword at dst = the low 16 bits of ((left × 65536 + vol0 × sample) shifted right
      arithmetically by 16). The halfword at dst + 2 = the same with vol1. Both use left, the value
      read in step c from dst, not the old value at dst + 2. Sums wrap in 32 bits.
   g. dst = dst + 4. dst is a 32-bit value, and each access to it takes the offset modulo 0x1000.

#### 4.16 What ZSortB sends to the RDP

In command order:
- Other-modes words from 0xE2, 0xE3 and 0xEF, in the lists or in RDP lists.
- hleRdpCommand's output for other RDP-side opcodes.
- For each object: its changed RDP lists' output, then its triangle or two through hleTriangle.

Audio and matrix commands send nothing.

#### 4.17 What lasts

- From task to task: zsbInit, both zsbMask entries, zsbInvw, zsbFog and zsbTable (never reset after
  the first task); zsScale and zsTrans (shared with ZSort, which zeroes them at its own task
  start); the SP's DMEM itself (hardware); and the SP status signal bits as the module and CPU
  leave them. Signal 4 stays set until the CPU clears it. The core fields it sets carry as the
  core keeps them: fogMul, fogOffset, vscale, vtrans, texTile, texLevel, modeH and modeL until the
  next reset.
- Across waits within a task: everything listed in 4.8. zsbDone is never read by anything; it
  records the ending, and is kept for save states.
- Read before being set in a task: zsScale, zsTrans, fogMul, fogOffset and zsbFog by 4.9; zsbInvw
  by 4.9 and 4.10; zsbMask by 0xEF; texTile and texLevel by hleTriangle, until a 0xDE.

#### 4.18 Dry mode

- The DMEM is zsDmem, filled to all 4096 bytes with zeros past size (4.2).
- No SP status change: no signal 4 at the start, no clearing of signal 0, no signal 3, no
  interrupt.
- No RDRAM write: no matrix save, no DMEM save, no send-a-word.
- A wait does not wait. At 0x02 with signal 0 clear, the run ends with zsbEnded entry 0 set. At
  0x12, the run ends with zsbSignal set. The waiting field stays false in both cases, so the task is
  over. At 0x02 with signal 0 set, the sub list runs, and signal 0 is left set.
- All other state changes (zsbInit, zsbMask, zsbInvw, zsbFog, zsbTable, zsScale, zsTrans, the core
  fields) happen as in a real run.

#### 4.19 Bounds and edge cases

- At most 2²² steps per run, and 65536 objects per object list and commands per RDP list.
- DMEM byte addresses wrap modulo 0x1000 everywhere except move memory's copy, which is skipped
  when off + length is greater than 0x1000.
- The decode loop ends when remaining reaches 0 or below. A count that is not a multiple of 9 ends
  after its last full or partial frame.
- The mix's sample index can run far past the samples; it wraps in DMEM.
- 0xDF in a main or sub list is a no-op, not an end. 0x02 and 0x1A are the only list ends.
- Texture rectangles (0xE4 and 0xE5) in a main or sub list go through hleRdpCommand and consume 16
  or 24 bytes, as it returns.
- If the CPU never sets signal 0 or never clears signal 3, the task stays waiting, looked at again
  every 2²⁰ cycles.

#### 4.20 Notes

- The matrix product here is D = A × B, with A from the first word and B from bits 16-27 of the
  second word. GLideN64 multiplies in the same order. It sums row 3's terms in reverse order, which
  the reference does not (0.3). In both ZSort and ZSortB the reference puts the first word's matrix
  on the left; only for ZSort does GLideN64 differ.
- Departs from GLideN64: a matrix save works for all three matrices. GLideN64 saves only the
  combined one, and loads the other two even when asked to save.
- Departs from GLideN64: transform lookats reads only the two lookats, after skipping one 24-byte
  record when bits 12-31 of the second word are 0. GLideN64 derives a light count from those bits.
- Departs from GLideN64: GLideN64's move-memory length expression, by its operator precedence,
  differs from the reference's 1 + bits 12-22. GLideN64 also has no limit at 0x1000. The fog table
  is captured on a save to 0x730 too.
- Departs from GLideN64: decode stops when the remaining count reaches 0 or below. GLideN64 runs
  until it is exactly 0.
- Departs from GLideN64: GLideN64 waits by halting its list loop with the command address moved
  back. The reference ends the run and comes back through the core's scheduling (4.8). Raising
  signal 3 also raises the SP interrupt, which GLideN64 has commented out. Task start sets signal 4
  and clears signals 1 and 2, which GLideN64 does not.
- Departs from GLideN64: zsbInvw, zsbMask, zsbFog and zsbTable start once, at the first ZSortB
  task, rather than at each microcode start.
- The real microcode's 3D lighting of vertex colours is not done, here as in GLideN64. Only texture
  coordinates come from normals.


### Part 5. What the modules touch outside the interface

The interface plan has no function for these, and the reference used them directly:
- RDRAM bytes, written. Writes come from ZSort's move-memory save, and from ZSortB's matrix save,
  DMEM save and send-a-word. Each needs n64RdramWrite (from n64.h) first, with the address and
  length given, then the byte stores modulo 8 MiB.
- The SP's DMEM, read and written live by ZSortB when not dry (the first 4096 bytes of the SP's
  memory).
- The SP status register: ZSortB reads signals 0 and 3, clears signals 0, 1 and 2, and sets
  signals 3 and 4.
- The SP interrupt line: n64Interrupt with MI_SP, set, at ZSortB's signal 3.
- The core's why text, set before hleReject (ZSort).
- The waiting field, set by ZSortB, and read by the core and by hleWaitsForSignal.

## 30. Factor 5's first microcode (family F5A)

This section specifies the microcode the core reports as family 11, FAMILY_F5A. Its module runs each
of its tasks whole, from the first command of the display list to the last, inside one hleRunTask
call. It never waits, never asks for a signal, never rejects a task, never loads another microcode
and never uses the core's display-list runner. Everything it sends to the RDP goes through hleEmit,
either directly or through the interface functions named below.

The reference is the reference, quirks included. Where it departs from GLideN64 or from what the
real microcode probably does, section 30.16 says so.


### 30.1 Conventions used in this section

**Words, halves, bytes, bits.** Bit 0 is the least significant bit. "Bits a to b" includes both
ends. A word is 32 bits, a half 16 bits. "The high half" of a word is bits 16 to 31, "the low half"
bits 0 to 15. Byte 3 of a word is bits 24 to 31, byte 2 bits 16 to 23, byte 1 bits 8 to 15, byte 0
bits 0 to 7. RDRAM is big-endian: the word at address A has A's byte as its byte 3.

**RDRAM reads.** Every RDRAM read this microcode makes is hleRd32 (unsigned word), hleRd16 (signed
half) or hleRd8 (signed byte). These wrap the address into RDRAM and align it down to the access
size, and the microcode depends on that: several of the addresses below are not multiples of four,
and the word read is then the aligned word containing the address (not the four bytes starting at
it). The matrix and viewport reads made by hleMatrix and hleViewport are theirs.

**Command addresses and words.** The command being run starts at list address P. P is a 32-bit
unsigned value; sums such as P + 8 wrap modulo 2³² and reads through it wrap as above. The command's
words are numbered from its start: W0 is the word at P, W1 the word at P + 4, W2 at P + 8, and in
general Wk is the word at P + 4k. The opcode is byte 3 of W0 (all eight bits).

**Single precision.** Every float in this microcode is an IEEE-754 single-precision value, and every
float operation (multiplication, division, addition, subtraction, and the conversion of an integer
to a float) is one rounded single-precision operation, done at run time on the run-time values, in
the order the text gives, and rounded in the current rounding mode (next paragraph). There are no
fused multiply-adds (the reference build is compiled with contraction off), no wider intermediates
and no reassociation. "((a × b) + c)" means: multiply, round, add, round. A division is a true
division, never a multiplication by a reciprocal.

**The current rounding mode.** The reference does all of this microcode's float arithmetic at run
time, in whatever rounding mode the host has while the task runs. The core's CPU emulation keeps the
host's mode in step with the rounding-mode field of the game's FPU control register (FCR31 bits 0
and 1: 0 to nearest with ties to even, 1 toward zero, 2 toward +infinity, 3 toward -infinity), so
while a task runs it is normally the game's own mode, and a game that leaves its FPU rounding toward
zero has every operation in this section rounded toward zero. The module must neither set nor
assume the mode. It must do each operation described here at run time, as written, and must not
replace one by a value worked out in advance (a table such as hleUnit255, or an expression the
compiler folds when it builds), because those are rounded to nearest. The constants written in this
section (0.01, 4, 16, 32, 255, 256, 1024, 32768, 65536 and the like) are the single-precision values
nearest to them; only operations on run-time values round in the current mode.

**Exact operations.** An integer of at most 24 significant bits converts to float exactly in every
mode; a wider one is rounded in the current mode (an unsigned 32-bit value converts by its unsigned
value). Dividing or multiplying such an exactly converted integer by a power of two (the divisions
by 4, 16, 32, 256 and 65536 below) is exact in every mode. Other scalings by a power of two (the
products with 4, 32 and 32768 of computed floats) are exact unless they overflow; done at run time
they also overflow as the reference does (toward zero, to the largest finite value rather than
infinity). The fractional part of a float, its absolute value and its negation are exact.

**c/255.** "c divided by 255" for a byte c (0 to 255) is always a run-time single-precision division
of c, converted to a float (exactly), by 255, rounded in the current mode. It is not hleUnit255's
entry for c: that table is worked out to nearest and matches the run-time quotient only while the
mode is to nearest (toward zero, many entries are one unit in the last place off; for example 10
divided by 255 toward zero is 0x1.41414p-5 where the table holds 0x1.414142p-5). The main families'
vertex loading in the core is the only user of that table; this microcode never uses it.

**Float to integer.** "trunc" means conversion to an integer by truncation toward zero, whatever
the current rounding mode. The reference build is the reference source compiled for x86-64; for a
value that is NaN or outside the target's range it gives:
- for a signed 32-bit target: -2147483648;
- for an unsigned 32-bit target: the value is first converted to a signed 64-bit integer (NaN and
  magnitudes of 2⁶³ or more give −2⁶³) and the low 32 bits of that are kept;
- for the one unsigned 64-bit target (the sprite's w, which is always above 1 there): values below
  2⁶⁴ convert exactly; 2⁶⁴ or more, and +infinity, give 0 (the reference build then divides by zero
  and faults; this does not happen with real data).

**Integers.** Unless the text says otherwise, integer arithmetic is 32-bit two's complement with
wrap-around. "floor(a / b)" rounds toward minus infinity, "trunc(a / b)" toward zero. "x mod 65536"
is the non-negative remainder; "as a signed half" means the 16-bit pattern read as -32768 to 32767.

**Matrix elements.** The combined matrix is the core field mvp: 16 floats, row by row, row-vector
convention. m_rc is the element in row r and column c (r and c from 0 to 3), stored at position
4r + c of mvp. A position (X, Y, Z) is transformed as X·m_00 + Y·m_10 + Z·m_20 + m_30 and so on.

**Geometry bits.** The core keeps the geometry field in its own (F3DEX2) layout whatever the
microcode. The bits this section uses: bit 0 (0x1) depth buffer, bit 2 (0x4) shade, bit 9 (0x200)
cull front, bit 10 (0x400) cull back, bit 16 (0x10000) fog, bit 21 (0x200000) smooth shading. This
microcode's own geometry commands use Fast3D's layout; hleSetGeometry with its last argument false
converts them (Fast3D's 0x1000 and 0x2000 become cull front and cull back, its 0x200 becomes smooth
shading, bits 0, 2 and 16 to 19 stay where they are, other bits are dropped).

**Buffer vertices.** "Buffer vertex k" is entry k of the core field v (64 entries), with fields x,
y, z, w (clip space), r, g, b, a (colour, 0 to 1) and s, t (texture coordinates). hleDrawTriangle
reads all ten fields of the vertices it is given.


### 30.2 Recognition

The microcode has no ID name that the core's name rules know: hleNamedFamily gives NONE for it, and
hleNamedFlags gives no flags.

It is recognised by its code hash alone. hleHashedFamily(hash, family) answers FAMILY_F5A when the
family it is given is NONE and hash equals 0xDB79F253; in every other case it gives back the family
it was given (no other microcode of any family is affected). The hash is the core's: 32-bit FNV-1a
(start value 2166136261; for each byte, exclusive-or the byte into the low 8 bits, then multiply by
16777619 modulo 2³²) over the 1024 bytes of RDRAM starting at the task's code address (the low 24
bits of the task block's word at offset 0x10), each byte address wrapped into RDRAM. One code image
is known with this hash; two releases of the same game share it.

The module's other hooks for this family:
- hleOwnsTask(FAMILY_F5A) is true.
- hleRunTask runs the task as described below and always completes it.
- hleResumeTask: an F5A task never waits, so it is never one of the module's waiting tasks.
- hleWaitsForSignal is false for it.
- hleHooksCommands is false (the core never runs this microcode's lists, so hleCommand and
  hleRdpHook never see its commands).
- hleUseFlags: no flags for this microcode.


### 30.3 Task start

The core first does its usual reset for every task (segments all 0; modelview level 0 and projection
the identity, depth 0, mvp updated; geometry 0; texOn false; texScaleS and texScaleT 1; modeH
0x080CFF and modeL 0; and the rest of its per-task state). Then, for each F5A task, before the first
command runs (in hleTaskStart when the family is FAMILY_F5A, or at the start of hleRunTask; nothing
in between reads these):
- f5Colors = 0, f5Viewport = 0, f5Persp = 0,
- both entries of f5TexScale = 0.

The only word of the 64-byte task block the module uses is the one at offset 0x30 (the task's data
pointer, big-endian). Its low 24 bits are the address L of the display list: a physical address,
used without segments. (The code address at offset 0x10 matters only for the hash; the microcode's
data, the yield buffer and the output buffer are not used by the module; the core handles the
output buffer and yielding.)


### 30.4 Display-list structure

**Headers.** Every list this microcode runs, the task's own and every list entered by a call or a
branch, starts with an 8-byte header. The low 24 bits of the header's first word are the list
level's *jump target*; the header's second word is ignored. The list's commands start 8 bytes after
its start.

**Levels.** The task's list is level 0. Each call goes one level deeper, up to level 18; there are
therefore at most 19 levels, 0 to 18. A return stack holds up to 18 return addresses. The return
stack is per-task scratch (the core's own stack and sp fields are not used, and the core leaves sp
at 0). Each level's jump target is kept in the f5Jump field, entry *level* (entries 0 to 18 are
used; the field has 20). At the end of a task the entries keep their last values.

**Start.** f5Jump entry 0 = the low 24 bits of the word at L. The first command is at L + 8.

**Call (opcode 0x06).** If the current level is 18, the command does nothing at all (no jump target
changes) and the list goes on at P + 8. Otherwise: push P + 8 on the return stack and go one level
deeper; T = hleAddress(h, W1); the new level's f5Jump entry = the low 24 bits of the word at T; the
list goes on at T + 8.

**Branch (opcode 0x07).** T = hleAddress(h, W1); the current level's f5Jump entry = the low 24 bits
of the word at T; the list goes on at T + 8. The level and the return stack do not change.

**Jump (opcode 0xB5).** J = the current level's f5Jump entry (a physical address, not resolved
through segments). The entry becomes the low 24 bits of the word at J, and the list goes on at J +
8. W0 and W1 are not used.

**End (opcode 0xB8).** At level 0 the list ends, and with it the task. At a deeper level: pop the
return address, go up one level, and go on at the popped address. The f5Jump entry of the level
returned to is whatever it was before the call (a deeper level never changes it).

**Step limit.** At most 4194304 (2²²) commands are run in one task, counting every command
(ignored ones, calls refused at level 18, jumps and ends included). When the limit is reached the
task ends as if level 0 had ended.

Every other command is followed by the command at P plus its size (table in 30.5).


### 30.5 Commands

| Opcode | Size in bytes | What it is |
|---|---|---|
| 0x00 | 8 | nothing |
| 0x01 | 8 | matrix |
| 0x02 | 8 | colour table address |
| 0x03 | 24 | viewport or texture-coordinate scales |
| 0x04 | 8 | vertices |
| 0x05 | 40 | generated terrain patch or quad (30.9) |
| 0x06 | (30.4) | call |
| 0x07 | (30.4) | branch |
| 0xB3 | 16 | low other-mode word, AND then OR |
| 0xB4 | 16, or 32 textured | two triangles (30.8) |
| 0xB5 | (30.4) | jump to the level's jump target |
| 0xB6 | 8 | clear geometry bits |
| 0xB7 | 8 | set geometry bits |
| 0xB8 | (30.4) | end or return |
| 0xB9 | 8 | low other-mode bits |
| 0xBA | 8 | high other-mode bits |
| 0xBB | 8 | texture |
| 0xBC | 8 | move word |
| 0xBD | 24 | sprite (30.11) |
| 0xBE | 16 | high other-mode word, AND then OR |
| 0xBF | 16, or 32 textured | one triangle (30.8) |
| 0xE4, 0xE5 | 16 | texture rectangle passed on |
| 0xC0 to 0xFF, other than 0xE4 and 0xE5 | as hleRdpCommand returns (8) | RDP command passed on |
| any other (0x08 to 0xB2) | 8 | ignored |

**0x00.** Nothing.

**0x01, matrix.** Let p be bits 16 to 23 of W0; projection is bit 0 of p (bit 16 of W0), load is
bit 1 of p, push is bit 2 of p. If projection is set, f5Persp = the low 24 bits of W1, as they are:
the segment number in bits 24 to 27 is not applied. Then hleMatrix(n, h, W1, projection, load,
push) (which resolves W1 through the segments itself, reads the s15.16 matrix and updates mvp).
Nothing is sent to the RDP. There is no matrix pop command in this microcode.

**0x02, colour table.** f5Colors = hleAddress(h, W1).

**0x03, move memory.** Let k be bits 16 to 23 of W0.
- k = 0x80: f5Viewport = P + 8, then hleViewport(n, h, P + 8). The viewport is the 16 bytes that
  follow the command's first 8 (scales at P + 8, P + 10, P + 12; translations at P + 16, P + 18,
  P + 20; x and y in quarter pixels), and hleViewport sets vscale and vtrans from them.
- k = 0x82: f5TexScale entry 0 = W4 (the word at P + 16), f5TexScale entry 1 = W3 (the word at
  P + 12). Note the order.
- Any other k: nothing.
The command is 24 bytes whatever k is.

**0x04, vertices.** count = bits 10 to 15 of W0 (0 to 63). A = hleAddress(h, W1). For i = 0 to
count - 1 in turn: buffer vertex i gets x, y, z and w from the transform of 30.6 applied to the
signed halves at A + 8i (X), A + 8i + 2 (Y) and A + 8i + 4 (Z). A vertex in RDRAM is 8 bytes; bytes
6 and 7 are not read. The loaded vertices always start at buffer vertex 0. Their r, g, b, a, s and t
are not changed: they keep whatever they held (from earlier commands of this task, or from earlier
tasks of any family).

**0x05, generation.** See 30.9.

**0xB3 and 0xBE, other-mode word, AND then OR.** hleOtherModeMask(n, h, high, mask, W1), where high
is true for 0xBE and false for 0xB3, and mask is the bitwise complement of W2 (all 32 bits
inverted). The mode word thus becomes (its old value AND W2) OR W1, and hleOtherModeMask sends the
SET_OTHER_MODES command (one 64-bit word).

**0xB4 and 0xBF, triangles.** See 30.8.

**0xB6.** hleSetGeometry(h, W1, 0, false): the Fast3D-layout bits of W1 are cleared.

**0xB7.** hleSetGeometry(h, 0, W1, false): the Fast3D-layout bits of W1 are set.

**0xB9 and 0xBA, other-mode bits.** hleOtherMode(n, h, high, shift, length, W1), where high is true
for 0xBA and false for 0xB9, shift is bits 8 to 15 of W0 and length is bits 0 to 7 of W0. It sends
SET_OTHER_MODES (one word).

**0xBB, texture.** texScaleS = (high half of W1, unsigned) divided by 65536; texScaleT = (low half
of W1, unsigned) divided by 65536 (both exact); texLevel = bits 11 to 13 of W0; texTile = bits 8 to
10 of W0; texOn = true when bits 0 to 7 of W0 are not all zero, else false. (This microcode's own
vertex work never uses texScaleS or texScaleT; texOn, texTile and texLevel decide the kind of RDP
triangle hleDrawTriangle sends, and texTile is the sprite's tile.)

**0xBC, move word.** Let k be bits 0 to 7 of W0.
- k = 0x06: segment number q = bits 10 to 13 of W0; segments entry q = the low 24 bits of W1.
- k = 0x08: fogMul = (W1 read as a signed 32-bit integer, converted to float at run time: exact
  below 2²⁴ in magnitude, otherwise rounded in the current rounding mode, 30.1) divided by 256
  (exact).
- k = 0x0A: fogOffset = the same conversion of W1, divided by 256.
- Any other k (0x04 and 0x0E included): nothing.

**0xBD, sprite.** See 30.11.

**0xE4 and 0xE5, texture rectangle.** Two words are sent as they are: hleEmit of (W0 in bits 32 to
63, W1 in bits 0 to 31), then hleEmit of (W2 in bits 32 to 63, W3 in bits 0 to 31). The list goes
on at P + 16. These two opcodes are handled here and not passed to hleRdpCommand (whose own
treatment of them is different).

**0xC0 to 0xFF, other than 0xE4 and 0xE5.** The next command's address is what hleRdpCommand(n, h,
P, W0, W1) returns (P + 8 for all of these). That function sends the command, resolving the image
addresses of 0xFD, 0xFE and 0xFF through the segments and taking SET_OTHER_MODES (0xEF) into modeH
and modeL. Opcode 0xC0 (the RDP's no-op) and the RDP triangle opcodes 0xC8 to 0xCF go this way too,
as single 8-byte commands.

**Any other opcode** (0x08 to 0xB2 apart from those listed): ignored; the list goes on at P + 8.


### 30.6 Vertex transform

This microcode's vertices come from integer coordinates X, Y and Z (signed halves, converted to
float exactly). With the current mvp, the buffer vertex gets:
- x = ((X × m_00 + Y × m_10) + Z × m_20) + m_30
- y = the negation of (((X × m_01 + Y × m_11) + Z × m_21) + m_31)
- z = ((X × m_02 + Y × m_12) + Z × m_22) + m_32
- w = ((X × m_03 + Y × m_13) + Z × m_23) + m_33

Each product is rounded to single precision, and the sums are taken left to right as bracketed, each
rounded. The y value is negated after it is computed (an exact sign change). This is not
hleVertexPosition, which does not negate y. Only x, y, z and w change.


### 30.7 Vertex preparation (colour, fog, texture coordinates)

Triangles and generated vertices get their colours and texture coordinates by a preparation step.
It is given a list of buffer vertices, for each one a colour word and, when there are texture
coordinates, an S/T word, and a perspective flag. It treats the vertices in list order; each is
fully set before the next:

1. r = (byte 3 of the colour word) divided by 255, g = (byte 2) divided by 255, b = (byte 1) divided
   by 255, a = (byte 0) divided by 255. Each is a run-time single-precision division of the byte
   (converted to a float, exactly) by 255, rounded in the current rounding mode (30.1, "c/255"). It
   is not hleUnit255's entry for the byte, which can differ from it when the mode is not to nearest.
2. If the fog bit (bit 16) of geometry is set: a = hleFogAlpha(h, vertex), computed from the
   vertex's x, y, z, w as they are now. (That value is: q = z divided by w, or 0 when w is zero
   of either sign; f = (q × fogMul) + fogOffset; f clamped to 0 to 255, where a NaN f stays NaN;
   then divided by 255. hleFogAlpha does each of these at run time, so its result follows the
   current rounding mode as the reference's does.)
3. If there is an S/T word: let S be its high half and T its low half, each as a signed half. Each
   is scaled through the texture-coordinate scales (below), then s = (scaled S) divided by 32 when
   the perspective flag is set, divided by 16 when it is not; t likewise from T. (The scaled value
   is an integer from -32768 to 32767; the conversion to float and the division are exact.)
   If there is no S/T word, s and t are left as they are.

If the same buffer vertex appears more than once in the list, the later entry is applied on top of
the earlier one, so its values win.

**Texture-coordinate scaling.** For S, let a be the high half of f5TexScale entry 0 and b the high
half of f5TexScale entry 1; for T, a is the low half of entry 0 and b the low half of entry 1 (a and
b unsigned, 0 to 65535). For an input V (a signed half):

  scaled = ( floor(V × a / 65536) + V × b ) reduced modulo 65536 into the range -32768 to 32767.

The arithmetic is exact integer arithmetic (floor rounds toward minus infinity; for these ranges
floor(V × a / 65536) always lies within -32768 to 32767). For example, entry 0 = 0 and entry 1 =
0x00010001 leave S and T unchanged; at task start both entries are 0, so every scaled value is 0
until a 0x03 command with k = 0x82 sets them.


### 30.8 Triangles (0xBF one, 0xB4 two)

**Vertices.** The four bytes of W1 name four buffer vertices; each vertex number is the byte divided
by 5, rounded down (0 to 51, so always within the 64-vertex buffer):
- v0 from byte 2 of W1 (bits 16 to 23),
- v1 from byte 1 of W1 (bits 8 to 15),
- v2 from byte 0 of W1 (bits 0 to 7),
- v3 from byte 3 of W1 (bits 24 to 31).

**Colours.** W2 holds four byte offsets into the colour table: v0's is byte 2 of W2, v1's byte 1,
v2's byte 0, v3's byte 3. Each vertex's colour word is hleRd32(f5Colors + offset) (so the read is
the aligned word containing that address; with no 0x02 command this task, f5Colors is 0).

**Texture coordinates.** The command is textured when bit 1 of W0 is set. A textured command has its
S/T words after its first 16 bytes: W4 (at P + 16) for v0, W5 for v1, W6 for v2 and W7 for v3. W3 is
not used. An untextured command is 16 bytes long, a textured one 32 bytes (also for 0xBF).

**Preparation.** 30.7 with the list v0, v1, v2 (and v3 for 0xB4), in that order, with their colour
words, their S/T words when the command is textured (none otherwise), and the perspective flag =
bit 19 of modeH (0x80000; set by the core's reset value 0x080CFF).

**Culling.** If both cull bits of geometry are set (bits 9 and 10), cull front (bit 9) is cleared
for the drawing of this command's triangles, and the whole geometry field is put back to its earlier
value once they are drawn. The core's hleDrawTriangle, for every family but F3DEX2, culls nothing
when both bits are set; so with both bits set these commands cull back faces only, while the
generated triangles of 30.9 (which have no such step) cull nothing.

**Corner order.** Let k = (bits 24 and 25 of W1, as a number 0 to 3) modulo 3. The first triangle's
corners are (v0, v1, v2); 0xB4's second triangle's are (v0, v2, v3). Each triangle (A, B, C) is
drawn with hleDrawTriangle starting from corner k: (A, B, C) when k is 0, (B, C, A) when k is 1, (C,
A, B) when k is 2. The first triangle is drawn before the second. (hleDrawTriangle takes flat
shading's colour from its first vertex, so k picks the flat-shaded colour.)


### 30.9 Generated patches and quads (0x05)

The command is 40 bytes: W0 to W9 (W9 at P + 36). Let mode be bits 8 to 15 of W0 and sub bits 0 to
7 of W0:
- mode 0 and sub 0: a 5 × 5 terrain patch (30.9.2);
- mode 0 and sub 1: a 3 × 3 terrain patch (30.9.3);
- mode 2, any sub: a quad (30.9.4);
- anything else: nothing.

#### 30.9.1 What the patches share

**Grid placement.** x0 = the high half of W8; y0 = (the low half of W8 × 16) modulo 65536; z0 = the
high half of W9; the grid step g = the low half of W9. These are 16-bit values and every sum made
with them is taken modulo 65536, the result read as a signed half.

**Texture step.** tex = the low half of W7.

**Options.** Each patch has four options, each tied to one byte of W1: option 1 to byte 1 (bits 8
to 15), option 2 to byte 0 (bits 0 to 7), option 3 to byte 3 (bits 24 to 31), option 4 to byte 2
(bits 16 to 23). In the 5 × 5 patch an option is on when its byte is exactly 1; in the 3 × 3 patch
when it is exactly 2.

**Weights.** Five 16-bit weights: weight 1 = the low half of W6; weight 2 = the high half of W7;
weight 3 = the low half of W5; weight 4 = the high half of W6; weight 5 = the high half of W5.

**Data.** A patch has heights H0, H1, ... (16-bit values, read as signed halves) and colours C0,
C1, ... (RGBA words). A height loaded from a signed byte value v (-128 to 127) is 16 × v, so loaded
heights lie between -2048 and 2032. Heights and colours not loaded are 0. The numbering here is the
order of the data in RDRAM. (The reference stores the heights with each even/odd pair of entries
exchanged and uses the exchanged position everywhere, the loads, the option tables and the grid
alike, so the exchange has no effect of its own; the tables below are given in data order.)

**Averaging (options).** For a height target t from sources a and b:
Ht = trunc((Ha + Hb) / 2), the sum taken without wrapping (the result always fits a signed half).
For a colour target: each of the four bytes of Ct = floor((that byte of Ca + that byte of Cb) / 2).

**Weighting.** For a weight w (1 to 65535) and a height target t from sources a and b:
V = Ht × (65536 - w) + floor((Ha + Hb) × w / 2), and the new Ht = floor(V / 65536), kept as a signed
half. The reference computes this in signed 32-bit arithmetic with wrap-around, halving and dividing
by 65536 with arithmetic right shifts (rounding toward minus infinity) and keeping the low 16 bits
of the result; for heights this command can produce (all between -2048 and 2032) no step overflows
and the result is exactly the formula.
For a colour target: for each of the four bytes, V = (byte of Ct) × (65536 - w) + floor((byte of Ca
+ byte of Cb) × w / 2) in unsigned arithmetic, and the new byte = floor(V / 65536) (never above
255).

**Steps.** An option step does nothing when its option is off. When it is on: for each of its pairs
in order, first the height average, then the colour average; then its extra triangles are appended
to the patch's extra-triangle list, in order. A weight step does nothing when its weight is 0;
otherwise, for each of its pairs in order, first the weighted height, then the weighted colour.

The steps run in this order: option 1, weight 1, option 2, weight 2, option 3, weight 3, option 4,
weight 4, weight 5. Weights 1 to 4 use the same pairs as options 1 to 4 (with the one exception
noted for the 3 × 3 patch's weight 2).

**Grid vertices.** For a patch of n × n (n = 5 or 3), after all the steps: for each column c from 0
to n - 1 (outer) and each row r from 0 to n - 1 (inner), buffer vertex n·c + r gets x, y, z, w from
the transform of 30.6 with
- X = (x0 + c × g) modulo 65536, as a signed half,
- Y = (H(c + n·r) + y0) modulo 65536, as a signed half (the height's 16-bit pattern plus y0),
- Z = (z0 + r × g) modulo 65536, as a signed half.
So data index c + n·r (row-major data, column fastest) goes to buffer vertex n·c + r (column-major).
Buffer vertices 0 to n² - 1 are overwritten; the others are untouched.

**Grid preparation.** Then 30.7 runs over buffer vertices 0 to n² - 1 in order (vertex n·c + r) with
the perspective flag clear (S and T divided by 16), colour word C(c + n·r), and the S/T word

  SW = ( (tex × c modulo 65536) × 65536 + (tex × (n - 1) modulo 65536) - r × tex ) modulo 2³²,

S being the high half of SW and T its low half. (Subtracting r × tex from the whole 32-bit word
means that when the low half would go below zero it borrows from the high half; this matters when
tex × (n - 1) is 65536 or more.)

**Drawing.** The triangle list is the extra triangles (in the order the options appended them)
followed by the patch's fixed triangles in table order. It is ordered by depth (30.10) and each
triangle is drawn with hleDrawTriangle on its three buffer vertices in the order listed.

#### 30.9.2 The 5 × 5 patch (mode 0, sub 0)

**Loading.** Colour Ci (i = 0 to 24) = hleRd32(Ac + 4i), where Ac = the low 24 bits of W3 (not
through segments). Height Hi (i = 0 to 24) = 16 × the signed byte hleRd8(Ah + i), where Ah = the low
24 bits of W2.

**Options and weights** (height pairs "a, b to t" mean Ht from Ha and Hb; colour pairs likewise):

| Step | Height pairs | Colour pairs | Extra triangles |
|---|---|---|---|
| option 1 / weight 1 | H0, H2 to H1; H2, H4 to H3 | C0, C2 to C1; C2, C4 to C3 | (0, 10, 5), (10, 20, 15) |
| option 2 / weight 2 | H20, H22 to H21; H22, H24 to H23 | C20, C22 to C21; C22, C24 to C23 | (4, 9, 14), (14, 19, 24) |
| option 3 / weight 3 | H0, H10 to H5; H10, H20 to H15 | C0, C10 to C5; C10, C20 to C15 | (0, 1, 2), (2, 3, 4) |
| option 4 / weight 4 | H4, H14 to H9; H14, H24 to H19 | C4, C14 to C9; C14, C24 to C19 | (22, 24, 23), (20, 22, 21) |
| weight 5 | see below | see below | none |

Weight 5's eight pairs, in order (heights and colours with the same indices): 0, 12 to 6; 2, 12 to
7; 2, 14 to 8; 10, 12 to 11; 12, 14 to 13; 10, 22 to 16; 12, 22 to 17; 12, 24 to 18. That is, for
each pair, Ht from Ha and Hb, then Ct from Ca and Cb.

Extra triangles are buffer-vertex numbers (vertex n·c + r). There are at most 8 of them.

**Fixed triangles**, 32, in this order (buffer-vertex numbers):
(0, 6, 1), (0, 5, 6), (1, 7, 2), (1, 6, 7), (2, 8, 3), (5, 11, 6), (2, 7, 8), (5, 10, 11),
(3, 9, 4), (3, 8, 9), (6, 12, 7), (6, 11, 12), (10, 16, 11), (7, 13, 8), (10, 15, 16), (7, 12, 13),
(8, 14, 9), (11, 17, 12), (8, 13, 14), (11, 16, 17), (15, 21, 16), (12, 18, 13), (15, 20, 21),
(12, 17, 18), (13, 19, 14), (16, 22, 17), (16, 21, 22), (13, 18, 19), (17, 23, 18), (17, 22, 23),
(18, 24, 19), (18, 23, 24).

#### 30.9.3 The 3 × 3 patch (mode 0, sub 1)

**Sizes.** E = bits 4 to 11 of (the low half of W4 + 0x13), that is, (low half + 19) modulo 4096
rounded down to a multiple of 16. O = bits 0 to 2 of W3.

**If E < O, the command does nothing at all**: no buffer vertex changes and nothing is drawn.

Otherwise N = floor((E - O) / 4).

**Colours.** Ac = the low 24 bits of W3. The colours come in groups of three: group j (j = 0 to 9)
holds C(3j), C(3j + 1), C(3j + 2), read with hleRd32 at Ac + 40j, Ac + 40j + 8 and Ac + 40j + 16
(word offsets 10j, 10j + 2 and 10j + 4). Group 0 is always read; group j (1 to 9) is read only when
N > 10j. At most 30 colours are read; colours not read are 0. Only C0 to C8 can reach the output.

**Heights.** Sh = bits 4 to 11 of (the high half of W4 + 0x16), that is, (high half + 22) modulo
4096 rounded down to a multiple of 16. B = the low 24 bits of W2, D = bits 0 to 2 of W2. The heights
also come in groups of three: group j holds H(3j), H(3j + 1), H(3j + 2) = 16 × the signed bytes at
B + 10j, B + 10j + 2 and B + 10j + 4. Group 0 is always read; group j (1 or more) is read only when
Sh > D + 10j. At most 64 heights are read (group 21 holds only H63). Heights not read are 0. Only H0
to H8 can reach a vertex.

**Options and weights:**

| Step | Height pair | Colour pair | Extra triangle |
|---|---|---|---|
| option 1 / weight 1 | H0, H2 to H1 | C0, C2 to C1 | (0, 6, 3) |
| option 2 | H6, H8 to **H9** | C6, C8 to C7 | (2, 5, 8) |
| weight 2 | H6, H8 to **H7** | C6, C8 to C7 | none |
| option 3 / weight 3 | H0, H6 to H3 | C0, C6 to C3 | (0, 1, 2) |
| option 4 / weight 4 | H2, H8 to H5 | C2, C8 to C5 | (6, 8, 7) |
| weight 5 | H0, H8 to H4 | C0, C8 to C4 | none |

Option 2's height average goes to H9, which no vertex uses, so option 2 changes the colour of the
middle vertex of the last row (data index 7, buffer vertex 5) but not its height; weight 2 changes
both. This is the reference behaviour and must be kept.

**Fixed triangles**, 8, in this order: (0, 3, 4), (0, 4, 1), (1, 4, 5), (1, 5, 2), (3, 6, 7),
(3, 7, 4), (4, 7, 8), (4, 8, 5). There are at most 4 extra triangles.

#### 30.9.4 The quad (mode 2)

Buffer vertices 0 to 3 get positions from 30.6, with x0, y0, z0 and g as in 30.9.1 and, for vertex
i, every sum taken modulo 65536 and read as a signed half:
- vertex 0: X = x0, Y = y0 + (high half of W1), Z = z0;
- vertex 1: X = x0 + g, Y = y0 + (low half of W1), Z = z0;
- vertex 2: X = x0, Y = y0 + (high half of W2), Z = z0 + g;
- vertex 3: X = x0 + g, Y = y0 + (low half of W2), Z = z0 + g.
(These heights are used as they are, not multiplied by 16.)

Then 30.7 over vertices 0, 1, 2, 3 in order, perspective flag clear, colour words W3, W4, W5, W6,
and S/T words (S the high half, T the low half): vertex 0: S = 0, T = tex; vertex 1: S = tex, T =
tex; vertex 2: S = 0, T = 0; vertex 3: S = tex, T = 0. (tex is the low half of W7; as an S or T
value it is read as a signed half.)

Then let d1 = z divided by w of vertex 1, and d2 the same for vertex 2 (each 0 when that w is zero
of either sign). If d2 > d1 (false when either is NaN), the triangles are (0, 1, 3) then (0, 3, 2);
otherwise (0, 3, 2) then (0, 1, 3). Each is drawn with hleDrawTriangle in that corner order. The
quad is not depth-sorted otherwise.


### 30.10 Depth ordering of a patch's triangles

For each buffer vertex used, its depth key is Zk = trunc to a signed 32-bit integer of
(((q × vscale's third entry) + vtrans's third entry) × 32768), where q = z divided by w (single
precision), or 0 when w is zero of either sign. (A NaN or out-of-range product gives -2147483648,
30.1.)

Each triangle (A, B, C) in the list gets the key trunc((ZkA + ZkB + ZkC) / 3): the sum in signed
32-bit arithmetic with wrap-around, then divided by 3 rounding toward zero. All keys are worked out
before any triangle is drawn.

The list is then put in order of key, largest first, by a stable sort: triangles with equal keys
keep their order in the list (extra triangles first, in the order appended, then the fixed triangles
in table order). Then they are drawn in that order.


### 30.11 Sprite (0xBD)

The command is 24 bytes. Fields: the vertex number = (bits 8 to 15 of W0) divided by 5, rounded down
(0 to 51); flip = bit 0 of W0; negate S = bit 1 of W0; negate T = bit 2 of W0. W1 is the primitive
colour (RGBA). W3 holds the size factors (high half for x, low half for y). W4 holds the step
numerators and the start offsets (high half for S, low half for T). W2 and W5 are not used.

Let v be that buffer vertex, as it is now (positions from the last load or generation, alpha from
its last preparation, or older values from earlier commands or tasks).

1. **Visibility.** If v.x > v.w, or v.x < -v.w, or v.y > v.w, or v.y < -v.w, or v.w < 0.01 (the
   single-precision constant), the command sends nothing. (Comparisons with NaN are false, so a NaN
   does not stop it.)
2. **Screen centre.** sx = ((v.x divided by v.w) × vscale's first entry) + vtrans's first entry;
   sy = (((the negation of v.y) divided by v.w) × vscale's second entry) + vtrans's second entry.
   (No widescreen squeeze here.)
3. **w as an integer.** Wi = trunc(v.w) as an unsigned 64-bit integer when v.w > 1, otherwise 1.
4. **Viewport scale.** Vw = hleRd32(f5Viewport) (0 when no viewport came this task, so the word at
   RDRAM address 0). VX = bits 17 to 31 of Vw; VY = bits 1 to 15 of Vw (each unsigned, 0 to 32767).
5. **Projection scale.** R = f5Persp (the raw address; 0 when no projection matrix came this task).
   PX = the 32-bit unsigned value whose high half is the high half of hleRd32(R) and whose low half
   is the high half of hleRd32(R + 32). PY = the value whose high half is the low half of hleRd32(R
   + 8) and whose low half is the low half of hleRd32(R + 40). (They are the s15.16 elements in row
   0, column 0 and row 1, column 1 of the projection matrix in RDRAM, taken as unsigned.)
6. **Size factors.** Ax = the high half of W3 and Ay = the low half of W3; when flip is set, they
   are exchanged (Ax = the low half, Ay = the high half).
7. **Half sizes.** OX = the low 32 bits of floor(floor(Ax × VX × PX / Wi) / 65536), all in unsigned
   64-bit arithmetic (the product is below 2⁶³ and exact; the division by Wi truncates).
   OY likewise from Ay, VY and PY.
8. **Edges.** fx = (OX converted to float at run time: exact below 2²⁴, otherwise rounded in the
   current rounding mode) divided by 4 (exact); fy likewise from OY.
   ulx = sx - fx, lrx = sx + fx, uly = sy - fy, lry = sy + fy.
9. If (lrx - ulx) <= 0, or (lry - uly) <= 0, or OX = 0, or OY = 0, the command sends nothing.
10. **Step numerators.** FX = trunc((the absolute value of frac(m_00)) × 65536) as unsigned 32-bit,
    where frac(m) is the fractional part of m (m minus its integer part truncated toward zero; 0 for
    infinities; NaN for NaN, which converts to 0 by 30.1). The product is exact and below 65536. FY
    likewise from m_01. NX = (high half of W4) × 65536 + FX; NY = (low half of W4) × 65536 + FY
    (32-bit unsigned values).
11. **Step denominators.** DX = OX and DY = OY; when flip is set, DX = OY and DY = OX.
12. **Steps.** dsdx = floor(floor(NX / DX) / 1024) modulo 65536; dtdy = floor(floor(NY / DY) / 1024)
    modulo 65536 (unsigned 32-bit divisions).
13. **Negation.** E = 0 and F = 0. If negate S is set: dsdx = (65536 - dsdx) modulo 65536, and E =
    the high half of W4. If negate T is set: dtdy = (65536 - dtdy) modulo 65536, and F = the low
    half of W4.
14. The rectangle's steps are dsdx and dtdy as they now are.
15. **Start steps.** ds = dsdx and dt = dtdy; when flip is set, ds = dtdy and dt = dsdx.
16. **Start coordinates.** If ulx > 0: Sstart = (E + 0xFFF0) modulo 65536. Otherwise (NaN included):
    Sstart = (E + 0xFFF0 - 512 × ds × Xi) modulo 65536, where Xi = trunc(4 × ulx) as a signed 32-bit
    integer (30.1) and ds is taken as unsigned 0 to 65535. Tstart likewise from uly, dt, F and
    Yi = trunc(4 × uly). (The reference computes these in 32-bit arithmetic with wrap-around; only
    the low 16 bits are kept, so the modulo-65536 formula is exact.)
17. **Depth.** zs = ((v.z divided by v.w) × vscale's third entry) + vtrans's third entry.

**Output**, each word sent with hleEmit, in this order:
1. Primitive depth: bits 56 to 63 = 0x2E exactly (the two top bits clear); bits 32 to 55 zero; bits
   16 to 31 = the low 16 bits of trunc(zs × 32) as a signed 32-bit integer (30.1); bits 0 to 15 zero
   (delta z 0).
2. Primitive colour: bits 56 to 63 = 0x3A exactly; bits 32 to 55 zero (minimum level and level
   fraction 0); bits 0 to 31 = W1.
3. Only when the fog bit (bit 16) of geometry is set: fog colour: bits 56 to 63 = 0x38 exactly; bits
   32 to 55 zero; bits 0 to 31 = (W1 with its byte 0 cleared) combined by bitwise OR with
   trunc(v.a × 255) as an unsigned 32-bit integer (30.1), v.a × 255 being a run-time
   single-precision multiplication rounded in the current mode. v.a is normally 0 to 1, giving 0 to
   255 in byte 0.
4. Texture rectangle, first word: bits 56 to 63 = 0x24, or 0x25 when flip is set (the two top bits
   clear); bits 44 to 55 = XL; bits 32 to 43 = YL; bits 27 to 31 zero; bits 24 to 26 = texTile
   (its low 3 bits); bits 12 to 23 = XH; bits 0 to 11 = YH. Here XL = the low 12 bits (two's
   complement) of trunc(4 × lrx), YL = the low 12 bits of trunc(4 × lry), XH = the low 12 bits of
   trunc(4 × ulx) when ulx > 0 and 0 otherwise, YH = the low 12 bits of trunc(4 × uly) when uly > 0
   and 0 otherwise (each trunc to signed 32-bit, 30.1).
5. Texture rectangle, second word: bits 48 to 63 = Sstart, bits 32 to 47 = Tstart, bits 16 to 31 =
   dsdx, bits 0 to 15 = dtdy (the values of step 14).

(hleEmit applies the core's widescreen squeeze of small rectangles and its frame-skip dropping to
these words as it does to any.)


### 30.12 What each command sends to the RDP

- 0xB3, 0xBE, 0xB9, 0xBA: one SET_OTHER_MODES word, sent by hleOtherModeMask or hleOtherMode.
- 0xBF, 0xB4, 0x05: triangles, sent by hleDrawTriangle (each call may send nothing, one triangle, or
  several after clipping; their kind comes from the shade and depth-buffer geometry bits and texOn,
  with texLevel and texTile).
- 0xBD: 3 to 5 words as in 30.11, or nothing.
- 0xE4, 0xE5: the two words as they are.
- 0xC0 to 0xFF otherwise: what hleRdpCommand sends.
- Every other command sends nothing.

The module never calls hleFlush: the core sends the output at the end of the task, and hleEmit sends
it early when the output list is full.


### 30.13 What lasts

**Within a task**, from command to command: the vertex buffer (each field changes only as the
commands above say); f5Colors, f5Viewport, f5Persp, f5TexScale; the f5Jump entries and the return
stack; and the core state the commands set (matrices and mvp, viewport, geometry, other modes,
segments, texture state, fog).

**From task to task.** The core resets its per-task state (30.3) and this module resets f5Colors,
f5Viewport, f5Persp and f5TexScale at each F5A task's start. The following are *not* reset and carry
over from whatever task last changed them (of any family, and also from a dry run, 30.14):
- the vertex buffer, all fields: a triangle or sprite may use vertices, colours, alpha or texture
  coordinates set by an earlier task, and a 0x04 command never touches colours or texture
  coordinates;
- vscale and vtrans (the viewport), when no 0x03 command with k = 0x80 came this task;
- fogMul and fogOffset;
- texTile and texLevel (texOn is reset to false);
- the f5Jump entries, though none is read before this task sets it.

At the end of a task f5Colors, f5Viewport, f5Persp, f5TexScale and f5Jump keep their last values
(they are part of the saved state) until the next F5A task resets them.


### 30.14 Dry mode and timing

**Dry mode** (the dry field, N64HLECHECK's counting, and the dry run MLE makes before taking a task
over): the module does exactly the same, state changes included. The core counts the RDP words
instead of sending them, and hleDrawTriangle skips its renderer-only work. Because the state changes
are the same, what a dry run leaves in the vertex buffer, viewport, fog and texture tile and level
is what the following real run starts from.

**Timing.** This family has no costs: hleCharge counts nothing for it, so the module need not call
it (and the charges inside hleDrawTriangle count nothing). The task's time is the core's, from the
number of RDP words sent through hleEmit.


### 30.15 Bounds and edge cases

- Vertex numbers from command bytes are at most 51 (255 divided by 5), so they are always inside the
  64-entry buffer; no vertex-number check ever fails.
- 0x04 loads at most 63 vertices, always into buffer vertices 0 upward.
- The 5 × 5 patch overwrites buffer vertices 0 to 24, the 3 × 3 patch 0 to 8, the quad 0 to 3.
- At most 40 triangles per 5 × 5 patch (8 extra and 32 fixed), 12 per 3 × 3 patch.
- Calls nest to level 18; a call at level 18 is ignored whole. An end at level 0 ends the task.
- At most 2²² commands per task.
- f5Colors, f5Viewport and f5Persp are 0 until set in the task, and are then used as RDRAM addresses
  0 onward. f5TexScale is 0 until set, which makes every scaled texture coordinate 0.
- The sprite divides only by Wi (at least 1), DX and DY (both non-zero after step 9).
- A 3 × 3 patch with E < O does nothing at all.
- Commands with unknown opcodes below 0xC0 are skipped as 8 bytes; there is no error and no
  rejection.
- All addresses taken from the data words of 0x05 (W2, W3) and from the projection matrix command
  for the sprite (f5Persp) are physical: the segments are not applied to them. The addresses of
  0x01, 0x02, 0x04, 0x06 and 0x07 do go through the segments (by hleMatrix or hleAddress). The jump
  targets of the headers are physical.


### 30.16 Notes (where the reference departs from GLideN64 or the hardware)

1. The fog words of move word 0x08 and 0x0A are divided by 256; GLideN64 divides them by 65536.
2. Move word kinds 0x04 (clip ratio) and 0x0E (perspective normalisation) are ignored here;
   GLideN64 acts on them.
3. Colour-table reads (30.8) are aligned word reads; GLideN64 reads the four bytes at the exact
   offset. The two agree for offsets that are multiples of four.
4. Height averages add the two heights without first wrapping the sum to 16 bits, as GLideN64 does;
   for the heights this command produces the results are the same.
5. Calls nest to level 18; GLideN64 allows 10.
6. The 3 × 3 patch does nothing when E < O, where GLideN64's unsigned size would wrap; it reads at
   most 10 colour groups and 64 heights.
7. The 3 × 3 patch's option 2 averages into H9 (unused) rather than the row's middle height H7, as
   GLideN64 does; weight 2 does reach H7. Very likely a slip in GLideN64's table, kept here.
8. The patches' S/T words borrow from S when T goes below zero (30.9.1), as GLideN64's 32-bit
   arithmetic does.
9. The sprite is skipped when OX or OY is 0 (GLideN64 would divide by zero there), and is tested for
   visibility against plus and minus w and w < 0.01 rather than GLideN64's clip flags. Its RDP words
   carry the opcodes 0x2E, 0x3A, 0x38, 0x24 and 0x25 with the top two bits clear (the RDP reads only
   six opcode bits; the other microcodes' lists usually have them set).
10. GLideN64 gathers consecutive triangle commands and draws them together, and replaces the colour
    with the primitive colour when shading is off and the depth with the primitive depth when the
    depth source is primitive. The reference draws each command's triangles at once through
    hleDrawTriangle, flat shading from the first corner after the rotation, and leaves primitive
    colour and depth to the RDP.
11. 0x04 reads with wrap-around where GLideN64 refuses a load that runs past the end of RDRAM.
12. The terrain heights are kept index-exchanged in pairs by both the reference and GLideN64; since
    every access uses the exchanged index, this section numbers heights in data order, and the
    exchange has no visible effect apart from note 7's table entry.
13. The sprite's projection-matrix address (f5Persp) and the patch data addresses ignore segments,
    as in GLideN64.
14. The float-to-integer conversions of NaN and out-of-range values (30.1) follow the x86-64
    reference build; the reference's C conversions are undefined there and an ARM build of the old
    code would give different values (saturated, and 0 for NaN). Real data rarely reaches them.
15. Every float operation of the reference here, the colour divisions by 255 included, is done at
    run time in the rounding mode the game has left the FPU in (30.1). Only the core's own vertex
    loading for the main families uses a table of c/255 worked out to nearest.

## 40. Factor 5's second microcode (family F5B)

This section specifies the microcode the core reports as family 12, FAMILY_F5B. Its module runs each
of its tasks whole, from the first command of the display list to the last, inside one hleF5bTask
call. It never waits, never asks for a signal, never rejects a task (it never calls hleReject),
never loads another microcode and never uses the core's display-list runner (hleHooksCommands is
false for it). Everything it sends to the RDP goes through hleEmit, directly or through the
interface functions named below.

Unlike most microcodes here, this one keeps a full 4 KB image of the RSP's DMEM and works on it the
way the real microcode does: commands copy data into it, compute into it, and read their inputs
from it. Most of this section is therefore about which DMEM offsets hold what.

The reference build is the reference, quirks included. Where it departs from GLideN64 or from what
the real microcode would do, section 40.20 says so.


### 40.1 Conventions used in this section

**Bits and words.** Bit 0 is the least significant bit. "Bits a to b" includes both ends. A word is
32 bits, a half 16 bits. hi(x) is the high half of a word x (bits 16 to 31), lo(x) its low half
(bits 0 to 15). Byte 3 of a word is bits 24 to 31, byte 0 bits 0 to 7. "x AND y", "x OR y",
"NOT x" are the bitwise operations, written out in words. A value "as a signed half" is its 16-bit
pattern read as -32768 to 32767; "as a signed byte" likewise for 8 bits; "sign-extended" widens a
signed value keeping its value.

**Integers.** Unless the text says otherwise, integer arithmetic is 32-bit with wrap-around
(results modulo 2³²). Where 64-bit arithmetic is used the text says so, and "modulo 2⁶⁴" where it
can wrap. floor(a / b) rounds toward minus infinity, trunc(a / b) toward zero. Integer divisions
are exact integer divisions (never a multiply by a reciprocal). "x mod m" is the non-negative
remainder. min(a, b) is the smaller.

**Command words.** The command being run starts at list address P (32-bit, unsigned; sums wrap
modulo 2³²). Wk is the word at P + 4k, read with hleRd32(n, P + 4k): W0 is the command's first word
(w0), W1 its second (w1). The opcode is byte 3 of W0.

**RDRAM reads.** Every RDRAM read is hleRd32 (unsigned word), hleRd16 (signed half) or a single
byte (written "RDRAM byte b": the byte at address b modulo 2²³, the 8 MiB RDRAM array, unsigned;
hleRd8 read with its result taken as unsigned gives the same). hleRd32 and hleRd16 wrap the
address into RDRAM and align it down to the access size. Two further reads are used:
- RS16(a): hleRd16(n, a with bit 1 inverted), a signed half (taken unsigned where the text says).
- RS8(a): RDRAM byte mirror(a), unsigned (mirror is defined below).

**Single precision and the rounding mode.** The rules of 30.1 ("Single precision", "The current
rounding mode", "Exact operations" and "c/255") apply to this microcode unchanged. In short:
- Every float is an IEEE-754 single-precision value. Every float operation (multiplication,
  division, addition, subtraction, and the conversion of an integer to a float) is one
  single-precision operation, done at run time on the run-time values, in the order the text gives,
  and rounded in the current rounding mode. There are no fused multiply-adds (the reference build is
  x86-64 with contraction off), no wider intermediates and no reassociation, and a division is a
  true division.
- The current rounding mode is the host's mode while the task runs, which the core keeps in step
  with bits 0 and 1 of the game's FCR31 (to nearest with ties to even, toward zero, toward
  +infinity, toward -infinity). It is not always to nearest: a game that leaves its FPU rounding
  toward zero has every float operation of this section rounded toward zero. The module must neither
  set nor assume the mode, and must not replace an operation by a value worked out in advance (a
  table such as hleUnit255, or an expression folded when the module is built), because those are
  rounded to nearest.
- The constants written in this section (0.01, 4, 16, 32, 255, 256, 1024, 65536 and the like) are
  the single-precision values nearest to them; only operations on run-time values round in the
  current mode.
- An integer of at most 24 significant bits converts to float exactly in every mode; a wider one is
  rounded in the current mode (an unsigned 32-bit value converts by its unsigned value). Multiplying
  or dividing such an exactly converted integer by a power of two is exact in every mode. Products
  of computed floats with 4 or 32 are exact unless they overflow, and then overflow as done at run
  time in the current mode. Negation, absolute value and the fractional part of a float are exact.
- One double-precision operation is used, a square root (40.12.5); its truncated result is the same
  in every mode.

**c/255.** "c divided by 255" for a byte c (0 to 255) is always a run-time single-precision division
of c, converted to a float exactly, by 255, rounded in the current mode. It is never hleUnit255's
entry for c: that table is worked out to nearest and matches the run-time quotient only while the
mode is to nearest. This microcode never uses that table.

**Float to integer.** trunc() of a float is conversion by truncation toward zero, whatever the
current rounding mode. For a NaN or an out-of-range value the x86-64 reference gives: for a signed
32-bit target, -2147483648; for an unsigned 32-bit target, the value converted to a signed 64-bit
integer first (NaN and magnitudes of 2⁶³ or more give -2⁶³) and its low 32 bits kept; for an
unsigned 64-bit target, exact below 2⁶⁴. These cases do not arise with real data except where the
text says.

**Matrices.** mvp is the core's combined matrix: 16 floats, row by row, row-vector convention;
m_rc is the element in row r, column c, stored at position 4r + c. f5bGenMtx has the same layout.

**Geometry bits.** The core keeps its geometry field in F3DEX2 layout. Used here: 0x4 shade, 0x200
cull front, 0x400 cull back, 0x10000 fog, 0x200000 smooth shading. This microcode's own geometry
commands are in Fast3D layout and go through hleSetGeometry with its last argument false, which
converts them.

**Buffer vertices.** "Vertex k" is entry k of the core field v (64 entries; fields x, y, z, w,
r, g, b, a, s, t). The buffer is never cleared by this microcode and lasts from task to task.


### 40.2 DMEM, the swapped view, and copies

#### 40.2.1 DMEM as the RSP sees it

DMEM is 4096 bytes. "DMEM byte a" is the byte the RSP sees at offset a. D16(a) is the big-endian
half at a (bytes a and a + 1, a even), D32(a) the big-endian word at a (a a multiple of 4), D8(a)
the byte. All offsets are taken modulo 4096.

#### 40.2.2 mirror and the swapped accesses

mirror(a) is a with its two lowest bits inverted (an offset ending in binary 00 becomes 11, 01
becomes 10, and so on); it maps each aligned group of four bytes onto itself, reversed.

Many of this microcode's reads use computed offsets that need not be aligned, and the reference
reads them in one particular way. Define, for n = 1, 2, 4 or 8 bytes:

- **Swapped read** S8(a), S16(a), S32(a), S64(a): the unsigned number of n bytes whose byte k (k = 0
  the least significant) is DMEM byte mirror((a + k) mod 4096), for k from 0 to n - 1.
- **Swapped write** of an n-byte value V at a: for each k from 0 to n - 1, DMEM byte
  mirror((a + k) mod 4096) becomes byte k of V.

Identities that hold when a is a multiple of 4 (offsets modulo 4096):
- S32(a) = D32(a); a swapped 32-bit write at a writes D32(a).
- S16(a) = D16(a + 2) and S16(a + 2) = D16(a); a swapped 16-bit write at a writes D16(a + 2), at
  a + 2 writes D16(a).
- S64(a) = D32(a) + 2³² × D32(a + 4).
- S8(a) = D8(a + 3), S8(a + 1) = D8(a + 2), S8(a + 2) = D8(a + 1), S8(a + 3) = D8(a).

For a = 4q + r with r = 1, 2 or 3: S32(a) is bits 8r to 8r + 31, and S16(a) bits 8r to 8r + 15, of
the 64-bit number D32(4q) + 2³² × D32(4q + 4). These unaligned results are observable (they change
colours, coordinates and commands) and must be reproduced exactly wherever the text says S16, S32.
Where the text writes D16 or D32 the offset is always aligned.

#### 40.2.3 DMEM points

A DMEM point at offset a is the triple P(a) = (X, Y, Z) with X = S16(a + 2), Y = S16(a),
Z = S16(a + 6), each as a signed half. When a is a multiple of 4 this is X = D16(a), Y = D16(a + 2),
Z = D16(a + 4), and D16(a + 6) is the point's flag half: the microcode's 8-byte vertex layout is x,
y, z, flag, big-endian.

#### 40.2.4 Copies between RDRAM and DMEM

- **Copy-in** of N bytes from RDRAM address r to DMEM offset d: for k = 0 to N - 1 in order, DMEM
  byte mirror((d + k) mod 4096) becomes RDRAM byte mirror(r + k) (r + k computed in 32 bits, then
  mirrored, then taken modulo 2²³). When d and r are both multiples of 4 and N is a multiple of 4,
  this is a plain copy of N bytes from r to d. N may be 0.
- **Copy-out** of N bytes from DMEM offset d to RDRAM address r: nothing at all when the task is dry
  or N is 0. Otherwise first call n64RdramWrite(n, r rounded down to a multiple of 8, N + 16) (the
  emulator's notice that RDRAM is about to change), then for k = 0 to N - 1 RDRAM byte mirror(r + k)
  (modulo 2²³) becomes DMEM byte mirror((d + k) mod 4096).

#### 40.2.5 Storage in f5bDmem

The struct field f5bDmem (4096 bytes, part of the saved state) holds the DMEM image. The reference
build stores it with each aligned group of four bytes reversed: field byte i holds DMEM byte
mirror(i). In that layout a swapped read of n bytes at a is simply the n consecutive field bytes
from a (wrapping at 4096) taken little-endian. Save states carry the field as it is, so a new
implementation that loads old states must keep this byte order in the field (or convert on load);
the behaviour below is stated in the RSP's view either way.


### 40.3 Recognition

The microcode has no ID text the core's name rules know: hleNamedFamily gives NONE and
hleNamedFlags gives no flags for it. It is recognised by hleHashedFamily: when the family given so
far (by name and by the core's own hash rules) is NONE and the hash is 0x5804274F or 0x3CCF37FF,
the family is F5B. The hash is the core's: 32-bit FNV-1a (offset basis 2166136261, prime 16777619,
each byte XORed in then the product taken modulo 2³²) over the 1024 bytes at the task's code address
(the low 24 bits of the word at task offset 0x10), each byte's address taken modulo 2²³. Both hashes
name the same microcode (two builds); they behave identically here. hleUseFlags sets nothing for
this family.


### 40.4 Task start

#### 40.4.1 What the task block gives

The task block is the 64 bytes at DMEM offset 0xFC0 of the real SP (big-endian words). This module
uses:
- offset 0x18, the data address: the low 24 bits;
- offset 0x1C, the data size: all 32 bits, unsigned;
- offset 0x30, the display list: the low 24 bits, a physical address (segments are not applied).

The core has already handled the task type, yielded tasks, the output buffer and the hash.

#### 40.4.2 The core's reset this family relies on

Before hleTaskStart, for every task (dry or not), the core sets: all 16 segments to 0 (so
hleAddress(h, a) is just the low 24 bits of a for this family, which never sets a segment);
modelview entry 0 and projection to identity and mvp to their product (identity); geometry to 0;
texOn to false; texScaleS and texScaleT to 1; modeH to 0x080CFF and modeL to 0. It does not reset
the vertex buffer, vscale and vtrans, fogMul and fogOffset, texTile and texLevel: those carry over.

#### 40.4.3 Loading the DMEM image

Let L = the smaller of the data size and 0xFC0, D = the data address. For every DMEM offset j with
mirror(j) < L (when L is a multiple of 4, exactly the offsets 0 to L - 1), DMEM byte j becomes RDRAM
byte (D + j) modulo 2²³. Every other DMEM byte keeps the value the previous F5B task (or dry run of
one) left in it, or 0 if no F5B task has run since the state was created. In particular offsets
0xFC0 to 0xFFF are never loaded and always carry over. Only F5B tasks touch f5bDmem.

This happens in dry runs too.

#### 40.4.4 Starting the list

1. The words D32(0x11C), D32(0x120), D32(0x124), D32(0x37C), D32(0x58C), D32(0x5B0) and D32(0x5B4)
   are set to 0 (after the load, so they are 0 whatever the data held).
2. The main list is entered on level 0 at the display-list address (40.5.1).
3. Commands are run (40.5.2) until the list ends at level 0, or until 2²² commands have been run on
   the main loop (commands run inside sub-lists are not counted against this limit), whichever comes
   first. Then hleF5bTask returns and the core finishes the task (flushing the output and accounting
   its time).


### 40.5 Display lists, levels and sub-lists

#### 40.5.1 Lists and levels

A list is entered at an address X on a level l (0 to 18). Every list begins with an 8-byte header:
its first word's low 24 bits are the list's continuation address, kept as the f5Jump entry for that
level; its second word is not used. Commands begin at X + 8. Entering a list at X on level l means:
f5Jump entry l becomes the low 24 bits of hleRd32(n, X), and level l's program address becomes
X + 8.

The run state is: the current level, a program address for each level 0 to 18, the f5Jump entries
0 to 18, and a "halted" flag. The program addresses and the halted flag are per-task scratch; the
f5Jump entries are kept in the struct field f5Jump but are always set before being read within a
task, so their old values never matter.

#### 40.5.2 Running one command

At the current level l with program address P: read W0 and W1, and run the command by its opcode
(40.6). The command's length decides where level l goes on: 8 bytes unless the command says
otherwise. After the command, if the current level is still l, level l's program address becomes
P plus that length. Commands that change the level (calls, jumps, ends) set the program addresses
themselves.

#### 40.5.3 Flow commands

- **0x06, call.** If l + 1 > 18, nothing happens (the command is skipped as 8 bytes). Otherwise
  level l's program address becomes P + 8, the level becomes l + 1, and the list at hleAddress(h,
  W1) is entered on level l + 1.
- **0x07, jump.** The list at hleAddress(h, W1) is entered on the same level l (its program address
  and f5Jump entry replaced).
- **0xB5, continue.** Let J = f5Jump entry l. The list at J is entered on level l (f5Jump entry l
  becomes the low 24 bits of hleRd32(n, J), level l goes on at J + 8).
- **0xB8, end.** On level 0 the task's list is halted (the main loop stops). On level l > 0 the
  level becomes l - 1 and that level goes on at its saved program address.

#### 40.5.4 Sub-lists

DMEM word D32(0x58C), low 24 bits, names a sub-list (set by 0xBC, by a DMA, or 0). Several commands
"run the sub-list" at a point of their work (listed in 40.18). Running it:

1. S = the low 24 bits of D32(0x58C). If S is 0, or the current level l + 1 > 18, nothing happens
   and D32(0x58C) is left as it is.
2. Otherwise, with l0 = l + 1, the level becomes l0 and the list at S is entered on level l0.
3. Loop, at most 2²⁰ times, while the task is not halted and the current level is at least l0:
   a. Let X be the current level's program address, w0 = hleRd32(n, X), w1 = hleRd32(n, X + 4).
   b. If w0 = 0xB8000000 and w1 = 0xFFFFFFFF, stop the loop (the command is not run). This test is
      made at whatever level is current, including deeper levels the sub-list has called.
   c. Let N = byte 3 of hleRd32(n, X + 8) (read before the command runs).
   d. Run the command (40.5.2), exactly as on the main loop: calls, jumps, continues and ends work
      the same, an end on level l0 leaves the sub-list, and commands that themselves run the
      sub-list do so (see below).
   e. If N = 0xBD: D32(0xE58) becomes this command's w0 and D32(0xE5C) its w1; stop the loop.
4. After the loop, however it stopped: the level becomes l0 - 1 (the level the sub-list was run
   from, whatever level the loop ended on), and D32(0x58C) becomes 0.

D32(0x58C) is only cleared after the loop, so a command inside the sub-list that runs the sub-list
(a drawn triangle, for instance) enters the same list again one level deeper. That repeats until the
depth limit makes step 1 do nothing; the innermost completed run then clears D32(0x58C), and the
outer runs carry on with it cleared. A sub-list's program address and level are discarded when it
stops: the command after the one that stopped it is never run.


### 40.6 The commands

The opcode is byte 3 of W0. Lengths are 8 bytes unless stated.

- 0x00: nothing.
- 0x01: move memory (40.7).
- 0x02: set the DMA list (40.7.2).
- 0x05: geometry generation; its kind is byte 0 of W1 (40.6.1).
- 0x06, 0x07: call, jump (40.5.3).
- 0xB4: two triangles, 0xBF: one triangle (40.10). Length 32 bytes when bit 9 of W0 is set, else 16.
- 0xB5: continue (40.5.3).
- 0xB6, 0xB7, 0xB9, 0xBA, 0xBB, 0xBC: state commands (40.8).
- 0xB8: end (40.5.3).
- 0xBE: terrain texture coordinates and walk (40.17.6).
- 0xE4: run the sub-list, then as 0xE5 (W0 and W1 were read before the sub-list ran, W2 and W3 are
  read after it).
- 0xE5 (and 0xE4 after its sub-list): two words sent as they are: hleEmit of W0 in bits 32 to 63
  and W1 in bits 0 to 31, then hleEmit of W2 in bits 32 to 63 and W3 in bits 0 to 31. Length 16.
  (No RDP-half handling and no address resolution: unlike hleRdpCommand.)
- 0xC0 to 0xFF other than 0xE4 and 0xE5: passed on with hleRdpCommand(n, h, 0, W0, W1) (40.8); its
  return value is ignored and the length is 8.
- Every other opcode (0x03, 0x04, 0x08 to 0xB3, 0xBD...): nothing, length 8.

#### 40.6.1 Geometry generation kinds (opcode 0x05, kind = byte 0 of W1)

- 0x09: terrain rows, unlit (40.17.3). Length 24.
- 0x0C: terrain rows, lit (40.17.3). Length 24.
- 0x0F: terrain set-up if D8(0x37E) is 0 (40.17.1, length 64), else terrain update (40.17.2,
  length 16).
- 0x15: single sprite (40.15). Length 32.
- 0x18: generated vertices (40.11). Length 8.
- 0x24: run the sub-list, then point sprites (40.14). Length 40.
- 0x27: particles (40.13). Length 24.
- 0x4F: D8(0x37E) becomes 0. Length 8.
- any other kind: nothing, length 8.


### 40.7 Move memory (opcode 0x01)

First a DMA into DMEM, then an action chosen by W0.

#### 40.7.1 The DMA

The DMEM destination is bits 8 to 19 of W0 (dest); the length field is bits 0 to 7 of W0 (len).

- **Direct** (when the low 24 bits of W1 are not 0): copy-in of 4 × floor((len + 1) / 4) bytes from
  RDRAM (W1 modulo 2²⁴) to dest.
- **From the DMA list** (when the low 24 bits of W1 are 0), 40.7.2.

#### 40.7.2 The DMA list

The DMA list is a chain of RDRAM blocks. Its state lives in DMEM above 0xFC0 and therefore lasts
from task to task: D32(0xFD4) = the RDRAM read pointer, D32(0xFD8) = the link (address of the next
block), D32(0xFDC) = the bytes left in the current block.

**0x02 (set the DMA list):** D32(0xFD4) becomes W1 + 8; D32(0xFD8) becomes hleRd32(n, W1 modulo
2²⁴); D32(0xFDC) becomes bits 0 to 8 of W0.

**A DMA from the list** (len as above):
1. If len is 0, nothing happens (no copy, no state change).
2. need = len + 1; R = D32(0xFDC) read now; d = dest. "R falls short" means that (R - need) modulo
   2³², taken as a signed 32-bit integer, is negative (for R below 2³¹ this is simply R < need); R
   is used as an unsigned 32-bit count when copying.
3. While R falls short, at most 4096 times:
   a. Read P = D32(0xFD4). Copy-in R bytes from RDRAM (P modulo 2²⁴) to DMEM d.
   b. d becomes d + R; need becomes need - R.
   c. Read K = D32(0xFD8) (after the copy). D32(0xFD8) becomes hleRd32(n, K modulo 2²⁴); D32(0xFDC)
      becomes 0x100; D32(0xFD4) becomes K + 8. R becomes 0x100.
4. Read P = D32(0xFD4). Copy-in need bytes from RDRAM (P modulo 2²⁴) to DMEM d. Then D32(0xFDC)
   becomes R - need (two's complement) and D32(0xFD4) becomes P + need.

So each block is a link word, a second header word, then 256 bytes of data (the first block holds
what 0x02 said). A DMA's destination may be any offset; bytes wrap at 4096.

#### 40.7.3 The action

Taken from bits 20 to 23 of W0 (k), after the DMA:

- **k = 0:** if W0 = 0x0101300F: hleViewport(n, h, hleAddress(h, W1)) (reads RDRAM, not DMEM; the
  DMA put the same 16 bytes at 0x130). If W0 = 0x0105C03F: hleReadMatrix(n, hleAddress(h, W1),
  mvp) — the combined matrix is replaced directly. If W0 = 0x010E403F: hleReadMatrix(n, W1 modulo
  2²⁴, f5bGenMtx), then the texture-coordinate matrix is loaded (40.12.1). Any other W0: nothing.
- **k = 1:** vertices from DMEM (40.9.2).
- **k = 3:** D8(0x58B) (the light count) becomes byte 3 of W1.
- **k = 5:** vertices by index (40.9.3).
- **any other k:** only if dest = 0x480: if bit 23 of W0 is set, the colours are rebuilt
  (40.12.4); then, if bit 7 of (byte 3 of W1 OR D8(0x58B)) is clear, lighting is run: lighting
  pass 1 when bit 22 of W0 is set, lighting pass 2 when it is clear (40.12); if that bit 7 is set,
  basic lighting (40.12.3). When dest is not 0x480 nothing more happens.

Note that when the DMA came from the list, the viewport and matrix are still read from RDRAM at
hleAddress(h, W1) (address 0 with segment 0), not from the data the DMA brought.


### 40.8 State commands

These are run both from lists and from the command pairs kept in DMEM (40.17.7).

- **0xB6:** hleSetGeometry(h, NOT W1, 0, false).
- **0xB7:** hleSetGeometry(h, 0, W1, false).
- **0xB9:** if bit 23 of W0 (0 or 1) differs from D32(0x11C) (the whole word), nothing. Otherwise as
  0xBA.
- **0xBA:** let a = bits 16 to 18 of W0, s = bits 8 to 12, c = bits 0 to 4. The mask has c + 1
  one-bits whose highest is bit 31 - s (bits 31 - s down to 31 - s - c; any that would fall below
  bit 0 are dropped), and all other bits zero. If a = 0: hleOtherModeMask(n, h, true, mask, W1); if
  a = 4: hleOtherModeMask(n, h, false, mask, W1); otherwise nothing. (hleOtherModeMask clears the
  mask's bits of modeH or modeL, ORs W1 in whole, and sends a set-other-modes command.)
- **0xBB:** texScaleS = hi(W1) / 65536 and texScaleT = lo(W1) / 65536 (each the half converted to
  float and divided by 65536, exact in every mode), texLevel = bits 11 to 13 of W0, texTile = bits 8
  to 10, texOn = (bits 0 to 7 not 0). D32(0x148) becomes W0.
- **0xBC:** a swapped 32-bit write of W1 at offset (bits 0 to 11 of W0) — the offset need not be
  aligned. Then if that offset is 0x160, fogMul becomes W1 taken as a signed 32-bit integer,
  converted to float at run time (rounded in the current mode when it has more than 24 significant
  bits), then divided by 256 (exact); if it is 0x164, fogOffset likewise.
- **0xC0 to 0xFF except 0xE4, 0xE5:** hleRdpCommand(n, h, 0, W0, W1) (it resolves image addresses,
  follows set-other-modes into modeH and modeL, and sends the command).
- **anything else** (including 0xE4 and 0xE5 when met as a DMEM command pair): nothing.


### 40.9 Vertex positions

#### 40.9.1 The position transform

Vertices come from integer coordinates X, Y, Z (signed halves, converted to float exactly). With the
matrix m in use (mvp, or f5bGenMtx for 40.11), vertex k gets:
- x = ((X × m_00 + Y × m_10) + Z × m_20) + m_30
- y = the negation of (((X × m_01 + Y × m_11) + Z × m_21) + m_31)
- z = ((X × m_02 + Y × m_12) + Z × m_22) + m_32
- w = ((X × m_03 + Y × m_13) + Z × m_23) + m_33

each product and sum one single-precision operation rounded in the current mode (40.1), left to
right as bracketed (X, Y and Z convert exactly); y is negated after it is computed (exact).
Only x, y, z and w change. This is the same transform as family F5A's (30.6), and is
not hleVertexPosition (which does not negate y).

#### 40.9.2 Vertices from DMEM (move memory k = 1)

count = bits 24 to 30 of W1; at = dest (bits 8 to 19 of W0, where the DMA put them). The base
(bx, by, bz) = (D16(0x128), D16(0x12A), D16(0x12C)), unsigned. For i = 0 to min(count, 64) - 1:
with a = at + 8i, vertex i gets the transform of
((S16(a + 2) + bx) mod 65536, (S16(a) + by) mod 65536, (S16(a + 6) + bz) mod 65536), each as a
signed half. (When at is a multiple of 4 these are the big-endian x, y, z halves of the 8-byte
vertex at a, plus the base.)

#### 40.9.3 Vertices by index (move memory k = 5)

count = bits 24 to 30 of W1; at = dest (the DMA brought the indices there); B = D32(0x154), an RDRAM
address; the base (bx, by, bz) as in 40.9.2. For i = 0 to min(count, 64) - 1:
1. idx = S16(at + 2 × (i with bit 0 inverted)), unsigned. (When at is a multiple of 4 this is
   D16(at + 2i), the i-th big-endian index.)
2. A = (idx × 6 + B) modulo 2²⁴, rounded down to an even number.
3. Vertex i gets the transform of ((hleRd16(A) + bx) mod 65536, (hleRd16(A + 2) + by) mod 65536,
   (hleRd16(A + 4) + bz) mod 65536), each as a signed half.

So the RDRAM table holds 6-byte vertices (x, y, z, big-endian) and the index list picks them.

#### 40.9.4 Clip flags

The clip flags of vertex k (from its x, y, z, w as they are now; y is the stored, negated value):
bit 0 if x > w, bit 1 if x < -w, bit 2 if y > w, bit 3 if y < -w, bit 4 if w < 0.01 (the
single-precision constant nearest 0.01). Comparisons with NaN are false. Three vertices are
"outside together" if a slot number is 64 or more, or if the AND of their three flag sets is not 0.

#### 40.9.5 Vertex slots from DMEM addresses

The microcode names vertices by DMEM addresses of 40-byte slots from 0x600. Three conversions are
used; they differ for addresses below 0x600:
- **unsigned** (triangle commands, terrain cells, terrain row loading): if A ≥ 0x600 the slot is
  floor((A - 0x600) / 40) (plus the row's i for row loading); if A < 0x600 there is no valid slot.
  A slot of 64 or more is not valid.
- **signed** (0xBE's corner setup only): the slot is trunc((A - 0x600) / 40) with A an unsigned half
  and the difference signed: addresses 0x5D9 to 0x5FF give slot 0, lower addresses give a negative
  (invalid) slot, and slots of 64 or more are invalid.
- **byte** (single sprite): bits 8 to 15 of W0 times 8, divided by 40, floored: floor(b / 5); always
  valid (at most 51).

For 12-bit addresses (triangles) every address of 0x600 or more gives a valid slot (at most 63).


### 40.10 Triangles (0xBF one, 0xB4 two)

The command reads W0 to W7 whatever its length. two = (opcode is 0xB4); count = 4 if two, else 3.
textured = bit 9 of W0.

1. Corner addresses: c0 = bits 16 to 27 of W1, c1 = bits 0 to 11 of W1, c2 = bits 16 to 27 of W3,
   c3 = bits 0 to 11 of W3. Slots by the unsigned rule of 40.9.5.
2. Colour indices: e0 = byte 2 of W2, e1 = byte 1, e2 = byte 0, e3 = byte 3.
3. Texture coordinates (used only when textured): if bit 11 of W0 is set they are generated from
   DMEM (40.12.5) for the count corners; otherwise corner i's (S, T) are (hi, lo) of W(4 + i).
4. For corner i = 0 to count - 1, in order:
   a. If corner i has no valid slot, the command ends here (length as above): nothing is drawn and
      the sub-list is not run, but the corners before it keep the changes of step b.
   b. With C = S32(0xD40 + ei) (ei need not be a multiple of 4): the vertex's r, g, b, a become
      byte 3, byte 2, byte 1, byte 0 of C, each divided by 255 at run time in the current mode
      ("c/255" in 40.1; not hleUnit255). If textured: its s and t become S and T, each as a signed
      half converted to float, divided by 32 if bit 19 of modeH (texture perspective) is set, else
      by 16 (exact in every mode).
5. Triangle 1 is (corner 0, corner 1, corner 2); triangle 2 (when two) is (corner 0, corner 2,
   corner 3). Each passes if its three vertices are not outside together (40.9.4), tested now.
6. If either passes, run the sub-list (40.5.4).
7. Draw triangle 1 if it passed, then triangle 2 if it passed, each as in 40.10.1 with textured as
   above. The pass decisions are those of step 5; the vertex data used is whatever the sub-list
   left.

#### 40.10.1 Drawing one triangle

To draw a triangle on buffer vertices i, j, k with a textured flag:
1. Keep the geometry word.
2. If the shade bit (0x4) is set, set smooth shading (0x200000).
3. If not textured: clear both cull bits (0x200, 0x400). If textured and both cull bits are set:
   clear cull front (0x200), leaving cull back.
4. hleDrawTriangle(n, h, i, j, k).
5. Put the kept geometry word back.

texOn, texTile and texLevel are not changed: a triangle the command calls untextured is still sent
with texture coefficients when texOn is set. (The core does not cull when both cull bits are set
for this family, which is why step 3 matters.)


### 40.11 Generated vertices (0x05, kind 0x18)

The mask is lo(W0) in bits 0 to 15 and hi(W1) in bits 16 to 31. For each set bit i (0 to 31), in
increasing order, vertex i gets the transform of P(0x170 + 8i) (40.2.3) with f5bGenMtx as the
matrix. mvp itself is not changed (the reference swaps f5bGenMtx in and back out; nothing else reads
mvp in between). Vertices whose bit is clear are untouched.


### 40.12 Lighting, colours and texture-coordinate generation

#### 40.12.1 Loading the texture-coordinate matrix

After move memory with W0 = 0x010E403F (the DMA has just put 64 bytes at 0xE40), f5bStMtx entry i
(i = 0 to 15) becomes the signed 32-bit integer D16(0xE40 + 2i) × 65536 + D16(0xE60 + 2i) (the
integer half as the high half, the fraction as the low half: the matrix's s15.16 element as a raw
integer). M_rc below is entry 4r + c. The field lasts from task to task and is only reloaded by this
command.

#### 40.12.2 The colours, factors and lights

Lighting reads input colours at 0x480 and writes output colours at 0xD40.
- Input colour n: C_n = D32(0x480 + 4n), with channels R = byte 3, G = byte 2, B = byte 1, A = byte
  0.
- Output colour n: O_n = D32(0xD40 + 4n), channels oR, oG, oB, oA likewise (written byte by byte).
- In every formula of this section, R, G, B and A (and X standing for any one of them) are always
  the input colour's channels, read from C_n at 0x480; only names starting with o (oR, oX, ...) are
  the output colour's. An output channel is read only where an o name appears on the right-hand
  side.
- Factor words: F_even = D32(0x158), F_odd = D32(0x15C), channels fR, fG, fB, fA likewise. Colour n
  uses F_even when n is even and F_odd when n is odd.
- Colour count: c7 = bits 24 to 30 of W1; pairs = floor((c7 + 1) / 2); colours processed =
  2 × pairs (bytes = 8 × pairs).
- Light count: LC = D8(0x58B), unsigned.
- Light number q (0 to LC - 1) has its record at Lq = 0xB10 + 24q: D32(Lq) holds lR (byte 3), lG
  (byte 2), lB (byte 1) and the light's type (byte 0); Fo = D32(Lq + 4) is its falloff word;
  position A = P(Lq - 16) and position B = P(Lq - 8) (aligned: big-endian x, y, z halves at Lq - 16
  and Lq - 8).
- The position-select mask MS = S64(0x5B0) = D32(0x5B0) + 2³² × D32(0x5B4), read at the start of
  each light that uses it. Colour n uses position B when n < 64 and bit n of MS is set, otherwise A.

**Distance intensity p** of a vertex point V = (vx, vy, vz) from a light position Q = (qx, qy, qz):
dx = (vx - qx), dy, dz likewise, each wrapped to a signed half. Sq = dx² + dy² + dz² computed as a
signed 32-bit integer with wrap-around (three differences of -32768 overflow it), then sign-extended
to 64 bits. T = the 64-bit number whose bits 48 to 63 are all ones, bits 16 to 47 hold Fo, and bits
0 to 15 are zero. K = Sq × T modulo 2⁶⁴. If bits 48 to 63 of K are all ones, p = bits 32 to 47 of K;
otherwise p = 0.

**Ambient pass** (a light of type 0), the same in both lighting passes: for each colour n (pairs in
order, the even colour first): oA becomes floor(A × fA / 256); then for each channel X of B, G, R:
oX becomes min(floor(X × fX × lX / 65536) + oX, 255).

#### 40.12.3 The three lighting routines

**Lighting pass 1** (bit 22 of W0 set):
1. The output bytes 0xD40 to 0xD40 + 8 × pairs - 1 become 0.
2. If LC = 0: D32(0x5B0) and D32(0x5B4) become 0, and the pass ends.
3. For each light q = 0, 1, ..., LC - 1 in order, by its type:
   - type 0: the ambient pass.
   - any other type: read MS. For each colour n = 0 to 2 × pairs - 1: Q = position A or B by MS;
     V = P(a) with a = (0x170 + D8(0x380 + n)) rounded down to a multiple of 4; p from V and Q;
     d = floor(lR × p / 65536), e = floor(lG × p / 65536), f = floor(lB × p / 65536);
     j = floor(fA × A / 256).
     - type 4: oA becomes j; oB becomes min(oB + f, 255); oG becomes min(oG + e, 255); oR becomes
       min(oR + d, 255).
     - other non-zero types: d becomes d + floor(fR × R / 256), e becomes e + floor(fG × G / 256),
       f becomes f + floor(fB × B / 256); then oA becomes j, oB becomes min(floor(f / 2), 255), oG
       becomes min(floor(e / 2), 255), oR becomes min(floor(d / 2), 255) (replacing, not adding to,
       what earlier lights left).
4. After the last light: D32(0x5B0) and D32(0x5B4) become 0. Then, unless D32(0x5A8) = 0xFFFFFFFF,
   every output byte from 0xD40 to 0xD40 + 8 × pairs - 1 becomes floor(byte × s / 256), where s is
   the byte of D32(0x5A8) in the same position of its word (R with R, ..., A with A).

**Lighting pass 2** (bit 22 of W0 clear):
1. The output bytes 0xD40 to 0xD40 + 8 × pairs + 7 become 0 (eight bytes more than pass 1).
2. If LC = 0: D32(0x5B0) and D32(0x5B4) become 0, and the pass ends.
3. For each light q in order, by its type:
   - type 0: the ambient pass.
   - type 1 (directional): read MS. For each colour n: Q = position A or B by MS, used as a
     direction (qx, qy, qz); the normal is (nx, ny, nz) = D8(0x380 + 4n), D8(0x381 + 4n),
     D8(0x382 + 4n), each as a signed byte. dot = qx × nx + qy × ny + qz × nz (exact). i = the low
     16 bits of floor(dot / 256) (two's complement); if i ≥ 0x8000, i = 0. d = floor(lR × i / 256),
     e = floor(lG × i / 256), f = floor(lB × i / 256). Then oA becomes floor(fA × A / 256);
     oB becomes min(oB + floor(f × fB × B / 2²²), 255); oG becomes min(oG + floor(e × fG × G / 2²²),
     255); oR becomes min(oR + floor(d × fR × R / 2²²), 255). (The products f × (fB × B) and so on
     fit in 32 bits.)
   - any other type (point): for each colour n: Q = position A always (MS is not read);
     V = P(0x170 + D8(0x383 + 4n)) (not rounded down: the swapped point read of 40.2.3); p from V
     and Q. oA becomes floor(A × fA / 256). For each channel X of B, G, R: li = floor(lX × p /
     65536); oX becomes min(floor((li × X × fX + 0x8000) / 65536) + oX, 255).
4. After the last light: D32(0x5B0) and D32(0x5B4) become 0. (No 0x5A8 scaling in this pass.)

The per-colour index n restarts at 0 for each light. The output colours accumulate across lights
except where the text says "becomes".

**Order of reads and writes.** A light's record spans Lq - 16 to Lq + 7, so from light 24 on
(Lq - 16 is 0xD40 for light 24) the records lie in the output area. They are then read after step
1's clear and after the earlier lights' writes, and a light's own writes can change what it reads
for later colours. Only the light records overlap the output: the input colours, the factor words,
MS, the normals and the vertex points never do. Exactly:
- The type byte D8(Lq + 3) is read once when the light starts, to choose its branch (in pass 2: type
  0, type 1 or other). In pass 1 a light of non-zero type reads it again for each colour, after that
  colour's other reads and before its writes, to choose between type 4 and the other types.
- MS and the factor words F_even and F_odd are read once when the light starts, in pass 1 for
  non-zero types and in pass 2 for type 1.
- Ambient, for each colour in order: oA is written; then for B, G and R in that order, lX is read,
  then oX is read and written.
- Pass 1, non-zero types, for each colour in order: the light position (A or B), the vertex point,
  Fo and D32(Lq) are read, in that order, before any of the colour's writes; then oA, oB, oG and oR
  are written in that order.
- Pass 2, type 1, for each colour in order: the light position, the normal and D32(Lq) are read, in
  that order, before any of the colour's writes; then oA, oB, oG and oR are written in that order.
- Pass 2, other types, for each colour in order: position A, the vertex point and Fo are read; oA is
  written; then for B, G and R in that order, lX is read, then oX is read and written.
Wherever an output channel is added to, it is read just before it is written.

**Basic lighting** (bit 7 of (byte 3 of W1 OR D8(0x58B)) set): the input colours scaled by the
factors, copied into the output. For blocks of four colours while the count c7 (bits 24 to 30 of W1)
is above 0, decreasing it by 4 per block (so 4 × ceil(c7 / 4) colours, none when c7 = 0): for each
colour n of the block, oR becomes floor(R × fR / 256), oG becomes floor(G × fG / 256), oB becomes
floor(B × fB / 256) and oA becomes floor(A × fA / 256), where R, G, B, A are the input colour C_n's
channels (at 0x480 + 4n) and the factor word is chosen by n's parity. The old output values are
never read: each written colour replaces what was there. Nothing is cleared first, so output colours
past the last block keep their values. There is no clamp (the results are at most 254). 0x5B0 and
0x5B4 are not touched.

**Light count bound.** A light's type byte is D8(Lq + 3). For q ≥ 53 (LC of 54 or more, which needs
a count of 54 to 127 in D8(0x58B)) that offset is past 0xFFF; the reference then reads that one byte
from beyond its DMEM array (the following struct fields), not wrapping. All the light's other reads
wrap at 4096. Real lists do not do this; an implementation may treat it as unspecified.

#### 40.12.4 Rebuilding colours (bit 23 of W0)

N = min(byte 3 of W1, 66). First read the N halves h_i = D16(0x480 + 2i); then for i = 0 to N - 1
write D32(0x480 + 4i) as the word with byte 3 = (bits 11 to 15 of h_i) × 8, byte 2 = (bits 5 to 10
of h_i) × 4, byte 1 = (bits 0 to 4 of h_i) × 8, byte 0 = 0xFF. (RGB565 to RGBA8888 in place, all
reads before any write.) This happens before the lighting of the same command.

#### 40.12.5 Generated texture coordinates

For a triangle command with bit 11 of W0 set, corner i (0 to count - 1) gets (S, T) as follows,
all integer arithmetic exact unless stated:
1. a = 0x170 + byte 0 of W(4 + i). (x, y, z) = P(a).
2. With M = f5bStMtx (40.12.1), each modulo 2³² and then taken as signed 32-bit:
   x1 = x × M_00 + y × M_10 + z × M_20 + M_30;
   y1 = x × M_01 + y × M_11 + z × M_21 + M_31;
   z1 = x × M_02 + y × M_12 + z × M_22 + M_32.
3. Subtract the reference point: x1 becomes x1 - D16(0x0F0) × 65536, y1 becomes
   y1 - D16(0x0F2) × 65536, z1 becomes z1 - D16(0x0F4) × 65536 (each modulo 2³², as signed 32-bit).
4. r = floor(x1² / 65536) + floor(y1² / 65536) + floor(z1² / 65536), exact (64-bit).
5. If r < 2³², r1 = r; otherwise r1 = 0x7FFF0000 + (r mod 65536).
6. dq = trunc of the double-precision square root of r1 (r1 converted to double exactly). The root
   is rounded in the current mode, but its truncation is the same in every mode: r1 is an integer
   below 2³², so the root is an integer exactly or lies far more than one unit in the last place
   from the nearest integers.
7. If dq is 0, dd = 0xFFFFFFFF; otherwise dd = floor(0xFFFFFFFF / (dq × 768)) (unsigned 32-bit
   division; dq × 768 cannot wrap).
8. vs = floor(dd × x1 / 65536) modulo 2³², vt = floor(dd × y1 / 65536) modulo 2³² (64-bit signed
   products, then the low 32 bits of the floored quotient).
9. S = floor(((vs × D16(0x0EC)) mod 2³²) / 65536); T = floor(((vt × D16(0x0EE)) mod 2³²) / 65536).
   Both are 16-bit; the triangle uses them as signed halves.

z1 is computed and enters r; it is not otherwise used.


### 40.13 Particles (0x05, kind 0x27)

Words W0 to W5. corr = lo(W0) (unsigned); mode = lo(W5).

1. Let LA = W3 modulo 2²⁴. D32(0xC10) becomes hleRd32(n, LA); D32(0xC14) becomes hleRd32(n, LA + 4).
   live = D32(0xC10). If live is 0, the command ends.
2. Copy-in 256 bytes from RDRAM (W2 modulo 2²⁴) to DMEM 0x170 (32 particle points of 8 bytes).
3. gone = 0. For slot k = 0, 1, 2, ... up to the highest set bit of live (every slot in that range,
   whether its own bit of live is set or not): with v = 0x170 + 8k (the point: x, y, z, flag at v,
   v + 2, v + 4, v + 6), rc = 0xB00 + 8k (the timer record: age D16(rc), rate D16(rc + 2), table
   bytes D8(rc + 4) and D8(rc + 5)):
   a. f = bits 12 to 27 of (D16(rc) × 4096 + D16(rc + 2) × corr) modulo 2³² (all unsigned).
   b. If bit 13 of mode is clear, repeat:
      - f = the same expression, re-read.
      - If f < 0x1000 or f ≥ 0x9000: D16(rc) becomes f. Let fl = D16(v + 6) and c6 =
        floor(f / 16) mod 256 with its two lowest bits cleared. If bit 6 of mode is set, byte 1 of
        fl becomes c6; if bit 5 is set, byte 0 of fl becomes c6. D16(v + 6) becomes fl. Leave the
        repeat.
      - Otherwise (0x1000 ≤ f ≤ 0x8FFF): D16(rc) becomes 0. If bit 14 of mode is set (respawn): read
        the RDP clock c = busRead32(n, 0x04100010) (DPC_CLOCK, read as the CPU reads it); with
        m0 = D32(0xC18), m1 = D32(0xC1C), o0 = D32(0xC20), o1 = D32(0xC24):
        D16(v) becomes ((c AND hi(m0)) + hi(o0)) mod 65536;
        D16(v + 2) becomes ((floor(c / 8) AND lo(m0)) + lo(o0)) mod 65536;
        D16(v + 4) becomes ((floor(c / 64) AND hi(m1)) + hi(o1)) mod 65536;
        D16(v + 6) becomes D16(v + 6) AND lo(m1);
        and repeat. If bit 14 is clear: set bit k of gone and go on to the next slot. Steps c to h
        are skipped for this slot, so its point keeps the values the copy-in gave it (only its age,
        now 0, has changed).
   c. Let f be its last value (from a, or the last repeat). Move:
      X = D16(v) × 4096 + sx × corr, Y = D16(v + 2) × 4096 + sy × corr,
      Z = D16(v + 4) × 4096 + sz × corr, each modulo 2³², where sx = hi(W4), sy = lo(W4),
      sz = hi(W5) as signed halves (each product is a signed 32-bit value that cannot overflow).
   d. If mode has any of bits 7 to 9 set: o = 8k; but if bit 9 is clear, o = (floor(f / 16) mod 256
      with its three lowest bits cleared) when bit 7 is set, else D8(rc + 4) × 8. Add
      hi(D32(0x380 + o)) × corr to X, lo(D32(0x380 + o)) × corr to Y, hi(D32(0x384 + o)) × corr to Z
      (the halves signed, modulo 2³²).
   e. If mode has any of bits 10 to 12 set: o = 8k; but if bit 12 is clear, o = (floor(f / 16) mod
      256 with its three lowest bits cleared) when bit 10 is set, else D8(rc + 5) × 8. Add from
      D32(0x480 + o) and D32(0x484 + o) the same way.
   f. x' = bits 12 to 27 of X as a signed half; y', z' likewise from Y, Z.
   g. If bit 3 of mode is set (wrap box): lo = (D16(0xC00), D16(0xC02), D16(0xC04)) and span =
      (D16(0xC08), D16(0xC0A), D16(0xC0C)), all signed. For each coordinate c with its lo and span:
      if c < lo, c becomes (c + span) wrapped to a signed half; then, with that c, if c > lo + span
      (the exact sum, not wrapped), c becomes (c - span) wrapped to a signed half.
   h. D16(v) becomes x', D16(v + 2) y', D16(v + 4) z'.
4. Copy-out 256 bytes from DMEM 0x170 to RDRAM (W2 modulo 2²⁴).
5. Only when bit 2 of mode is clear and the task is not dry, both of the following are done, in this
   order; otherwise neither is. First, with a = W3 modulo 2²⁴, call n64RdramWrite(n, a, 4) and write
   (live AND NOT gone) big-endian into RDRAM bytes a to a + 3 (each modulo 2²³; not mirrored). Then
   copy-out 8 × K bytes from DMEM 0xB00 to RDRAM (bits 8 to 31 of W1), where K is the number of
   slots visited in step 3. (Step 4's copy-out depends only on the task not being dry.)

All six words are read when the command starts.

The command draws nothing. After a respawn the age is 0, and nothing in the repeat changes the age
again, the rate or corr, so every later pass gives the same f: bits 12 to 27 of rate × corr. The
repeat therefore ends on its second pass or never. It never ends when that f is in 0x1000 to 0x8FFF
(which needs rate × corr ≥ 2²⁴); the reference then repeats step b forever. A bound on the repeat
changes nothing for any task the reference completes.


### 40.14 Point sprites (0x05, kind 0x24)

The kind (byte 0 of W1) comes from W0 and W1 as read when the command starts. Then the sub-list is
run. After it, all ten words W0 to W9 are read from P to P + 36 (W0 and W1 a second time), and
everything below uses those values, with DMEM, the vertex buffer, mvp, vscale and vtrans as the
sub-list left them. The length is 40 whatever the sub-list did.

1. vpx = floor(D16(0x130) / 2), vpy = floor(D16(0x132) / 2) (the DMEM copy of the viewport scale,
   unsigned).
2. maxX = floor(lo(W0) × vpx / 65536); maxY = floor(hi(W1) × vpy / 65536).
3. 64-bit unsigned, exact: xs = (hi(W4) × 65536 + hi(W5)) × hi(W7) × vpx;
   ys = (lo(W4) × 65536 + lo(W5)) × lo(W7) × vpy.
4. q = hi(W6) × 65536 + D16(0x5C8); r = lo(W6) × 65536 + D16(0x5CA) (D16(0x5C8), D16(0x5CA) are
   from the DMEM copy of the combined matrix).
5. scale = W3; blocks = byte 2 of W0; V0 = W2 modulo 2²⁴.
6. For each block b = 0 to blocks - 1, with V = V0 + 256b:
   a. For i = 0 to 31: vertex i gets the transform (mvp) of (hleRd16(V + 8i), hleRd16(V + 8i + 2),
      hleRd16(V + 8i + 4)).
   b. keep = W8. For each box j = 0 to (byte 0 of W9) - 1, with E = 0xC28 + 16j (modulo 4096): lower
      corner (D16(E), D16(E + 2), D16(E + 4)), upper corner (D16(E + 8), D16(E + 10), D16(E + 12)),
      signed. For i = 0 to 31: with (x, y, z) = hleRd16 at V + 8i, + 2, + 4, if each coordinate is
      strictly greater than the lower corner's and strictly less than the upper corner's, clear bit
      i of keep.
   c. For i = 0 to 31, in order: skip vertex i unless bit i of keep is set and its clip flags
      (40.9.4) are 0. Otherwise:
      1. sx = ((x / w) × vscale0) + vtrans0; sy = (((-y) / w) × vscale1) + vtrans1 (vertex i's x, y,
         w; each division, product and sum rounded in the current mode, in that order; the negation
         is exact; no widescreen squeeze).
      2. wi = trunc(w) as unsigned 32-bit if w > 1, else 1; inv = floor(0xFFFFFFFF / wi). (For w of
         2³² or more the conversion rule of 40.1 can give 0, and the reference build then divides by
         zero.)
      3. flag = hleRd16(V + 8i + 6), unsigned. sz = S32(0x480 + byte 1 of flag) (any alignment):
         size factors sa = hi(sz), sc = lo(sz).
      4. ox = floor((xs × inv modulo 2⁶⁴) / 2³²); ox becomes floor(ox × sa / 2³²); then if ox >
         maxX, ox = maxX, else if ox < 4, ox = 4.
      5. hx = float(ox) / 4 (exact in every mode: ox is at most 32766 here). ulx = sx - hx and
         sx + hx are rounded in the current mode; lrx = sx + hx if that is greater than 0, else 0.
         gx = 0 if ulx > 0, else trunc(ulx) (signed 32-bit). If lrx - ulx ≤ 0, skip the vertex.
      6. oy likewise from ys, sc and maxY; uly, lry and gy likewise from sy. If lry - uly ≤ 0, skip.
      7. 64-bit unsigned: q1 = floor(64q / ox), r1 = floor(64r / oy). (ox of 0 is possible only when
         maxX is 0, and then passes step 5 only when sx is negative; oy likewise. The reference
         build then divides by zero and faults.)
      8. dsdx = bits 16 to 31 of q1, dtdy = bits 16 to 31 of r1.
      9. u = min(64 × q1, 0x7FFFFFFF), uu = min(64 × r1, 0x7FFFFFFF). gx and gy are never positive.
         S = ((floor(u × (-gx) / 65536) mod 65536) - 2) × 8, taken modulo 65536 as a signed half; T
         likewise from uu and -gy. (u × (-gx) is exact in 64 bits.)
      10. pw = S32(0x380 + byte 0 of flag) (any alignment); the primitive colour has, for each byte
          position, floor(pw's byte × scale's byte / 256).
      11. Send the primitive depth and colour (40.16.2) from vertex i and that colour, then the
          rectangle (40.16.1) with ulx, uly, lrx, lry, tile 0, S, T, dsdx, dtdy, not flipped.


### 40.15 Single sprite (0x05, kind 0x15)

All eight words W0 to W7 are read when the command starts, before anything else, so W7 is read
before the sub-list. Steps 1 to 15 use the vertex, D16(0x130), D16(0x132) and mvp as they are before
the sub-list (step 16); steps 17 to 19 use the vertex, the geometry word, vscale, vtrans and texTile
as the sub-list left them.

1. The vertex: slot g = floor((bits 8 to 15 of W0) / 5). If its clip flags are not 0, the command
   ends (no sub-list).
2. sx, sy as in 40.14 step 6c.1 from vertex g. flip = bit 0 of W0.
3. wg = trunc(w) as unsigned 64-bit if w > 1, else 1.
4. vx = floor(D16(0x130) / 2), vy = floor(D16(0x132) / 2).
5. px = hi(W5) × 65536 + hi(W6); py = lo(W5) × 65536 + lo(W6).
6. ax = hi(W3), ay = lo(W3); if flip, exchange ax and ay.
7. 64-bit unsigned, exact products: ox = floor(floor(ax × vx × px / wg) / 65536) modulo 2³²;
   oy = floor(floor(ay × vy × py / wg) / 65536) modulo 2³².
8. hx = float(ox) / 4, hy = float(oy) / 4: ox converted to float at run time by its unsigned
   value (rounded in the current mode when it has more than 24 significant bits), then divided by 4
   (exact); oy likewise. ulx = sx - hx, lrx = sx + hx, uly = sy - hy, lry = sy + hy, each rounded
   in the current mode (no clamping). If lrx - ulx ≤ 0, or lry - uly ≤ 0, or ox = 0, or oy = 0, the
   command ends (no sub-list).
9. fx = trunc(the absolute value of the fractional part of m_00 of mvp, times 65536), and fy
   likewise from m_01. The fractional part is the value minus its integer part truncated toward zero
   (so it has the value's sign). The subtraction, the absolute value and the product with 65536 are
   exact in every mode, and the result is below 65536.
   p4x = hi(W4) × 65536 + fx; p4y = lo(W4) × 65536 + fy.
10. If flip, exchange ox and oy.
11. dsdx = floor(floor(p4x / ox) / 1024) mod 65536; dtdy = floor(floor(p4y / oy) / 1024) mod 65536
    (unsigned 32-bit divisions). es = 0, et = 0.
12. If bit 1 of W0 is set: dsdx becomes (65536 - dsdx) mod 65536, es = hi(W4). If bit 2 of W0 is
    set: dtdy becomes (65536 - dtdy) mod 65536, et = lo(W4).
13. The rectangle's steps (40.16.1) are these dsdx and dtdy, as they are now.
14. If flip, exchange dsdx and dtdy (for step 15 only).
15. S = (es + 0xFFF0) mod 65536 if ulx > 0; otherwise S = (512 × dsdx × (-trunc(ulx × 4)) + es +
    0xFFF0) mod 65536, with trunc(ulx × 4) a signed 32-bit integer (ulx × 4 done at run time, exact
    unless it overflows).
    T likewise from dtdy, uly and et. Both are taken as signed halves.
16. Run the sub-list.
17. Send the primitive depth and colour (40.16.2) from vertex g (as it is after the sub-list) with
    colour W7.
18. If the geometry's fog bit is set: hleEmit of the set-fog-colour command: bits 56 to 63 = 0x38,
    bits 32 to 55 zero, bits 0 to 31 = (W7 with byte 0 cleared) OR trunc(a × 255) as unsigned
    32-bit, a being vertex g's alpha after the sub-list (a × 255 one run-time single-precision
    multiplication, rounded in the current mode).
19. Send the rectangle (40.16.1) with ulx, uly, lrx, lry, tile texTile (as it is after the
    sub-list), S, T, the steps of step 13, flipped if flip.


### 40.16 Rectangles and primitive commands

#### 40.16.1 The texture rectangle

Given ulx, uly, lrx, lry (floats), a tile, S, T (halves), dsdx, dtdy (halves) and a flip flag:
XH = trunc(ulx × 4) if ulx > 0, else 0; YH = trunc(uly × 4) if uly > 0, else 0; XL = trunc(lrx × 4);
YL = trunc(lry × 4) (signed 32-bit; the products by 4 done at run time, exact unless they
overflow). If XL ≤ XH or YL ≤ YH,
nothing is sent. Otherwise two hleEmit calls:
- first word: bits 56 to 63 = 0x25 if flipped, else 0x24 (texture rectangle, flipped or not);
  bits 44 to 55 = XL mod 4096; bits 32 to 43 = YL mod 4096; bits 24 to 26 = the tile mod 8;
  bits 12 to 23 = XH mod 4096; bits 0 to 11 = YH mod 4096; other bits zero.
- second word: bits 48 to 63 = S; bits 32 to 47 = T; bits 16 to 31 = dsdx; bits 0 to 15 = dtdy.

#### 40.16.2 Primitive depth and colour

From a vertex (x, y, z, w) and a colour word: zs = ((z / w) × vscale2) + vtrans2 (the division,
product and sum each rounded in the current mode, in that order); zi = trunc(zs × 32) as a signed
32-bit integer (zs × 32 done at run time, exact unless it overflows). Two hleEmit calls:
- set primitive depth: bits 56 to 63 = 0x2E, bits 16 to 31 = zi mod 65536, all other bits zero
  (delta z 0);
- set primitive colour: bits 56 to 63 = 0x3A, bits 32 to 55 zero, bits 0 to 31 = the colour.

These are sent before the rectangle's own check, so they are sent even when 40.16.1 sends nothing.


### 40.17 Terrain

The terrain commands generate two rows of vertices from height and colour data, then walk a mask of
cells and draw a triangle per cell (two cells per step), switching render state between blended
and plain cells with command pairs kept in DMEM.

#### 40.17.0 The walk state

These struct fields last from task to task (a 0xBE command may use what an earlier task left):
- f5bWalkA (unsigned half): the first cell mask, written mask1 below.
- f5bWalk16 entry 0 (signed half): the second cell mask, mask2.
- f5bWalk16 entry 1 (signed half): the row descriptor's DMEM offset, desc.
- f5bWalk16 entry 2 (signed half): the colour offset, hoff.
- f5bWalk8 entry 0 (byte): the cell selector, sel (0 or 0x10).
- f5bWalk8 entry 1 (byte): the corner index base, cb.
- f5bWalk8 entry 2 (byte): the corner index step, cs.

#### 40.17.1 Set-up (kind 0x0F while D8(0x37E) is 0)

Words W0 to W15 (64 bytes). In this order:
1. D32(0x0F8) becomes W3 (the RDRAM address of the height table, 40.17.3).
2. D8(0x0FC) becomes byte 2 of W0; D8(0x0FD) becomes byte 0 of W10; D8(0x0FE) and D8(0x0FF) become
   0.
3. The parameter block (each entry a big-endian half; "kept" means unchanged):
   0xDD0 = hi(W2), 0xDD2 = hi(W14), 0xDD4 = lo(W2), 0xDD6 kept, 0xDD8 = hi(W2), 0xDDA = lo(W14),
   0xDDC = lo(W2), 0xDDE = 0x0100,
   0xDE0 = hi(W4), 0xDE2 kept, 0xDE4 = hi(W6), 0xDE6 = hi(W8), 0xDE8 = hi(W4), 0xDEA kept,
   0xDEC = hi(W6), 0xDEE = hi(W8),
   0xDF0 = lo(W4), 0xDF2 kept, 0xDF4 = lo(W6), 0xDF6 = lo(W8), 0xDF8 = lo(W4), 0xDFA kept,
   0xDFC = lo(W6), 0xDFE = lo(W8),
   0xE00 = hi(W5), 0xE02 kept, 0xE04 = hi(W7), 0xE06 = hi(W9), 0xE08 = hi(W5), 0xE0A kept,
   0xE0C = hi(W7), 0xE0E = hi(W9),
   0xE10 = lo(W5), 0xE12 kept, 0xE14 = lo(W7), 0xE16 = lo(W9), 0xE18 = lo(W5), 0xE1A kept,
   0xE1C = lo(W7), 0xE1E = lo(W9),
   0xE20 = lo(W0), 0xE22 = hi(W13), 0xE24 = hi(W15), 0xE26 kept,
   0xE28 = ((lo(W0) + 255) mod 65536) with its low eight bits cleared,
   0xE2A = byte 0 of W11 sign-extended to a half (0x00nn for 0 to 127, 0xFFnn for 128 to 255),
   0xE2C = lo(W15), 0xE2E kept,
   and the words D32(0xE30) = 0x7FFF7FFF, D32(0xE34) = W12, D32(0xE38) = 0x7FFF7FFF,
   D32(0xE3C) = W12, D32(0xE40) = W10, D32(0xE44) = W10, D32(0xE48) = W11, D32(0xE4C) = W11.
4. Copy-in 240 bytes from RDRAM (bits 8 to 31 of W1) to DMEM 0xC68 (it fills 0xC68 to 0xD57).
5. D8(0x37E) becomes 0xFF (set-up done; D32(0x37C) is cleared at every task start and 0x4F clears
   the byte, so the first 0x0F of each task is a set-up).
6. The corner table: D16(0xD58 + 2k) becomes 0x600 + 40k for k = 0 to 27, and D16(0xD90) becomes
   0x0A60 (D16(0xD92) kept). Entry k is the DMEM address of vertex slot k.

#### 40.17.2 Update (kind 0x0F while D8(0x37E) is not 0)

Words W0 to W3 (16 bytes). D32(0x100) becomes 0. Then, with v = byte 2 of W0 and u = byte 3 of W1:
D16(0xDB8) = 0 (0xDBA kept); D16(0xDBC) = lo(W0) (0xDBE kept); D32(0xDC0) = v × 2²⁴ + 0xFFFF;
D32(0xDC4) = 2v; D32(0xDC8) = v × 2²⁴; D32(0xDCC) = u; D16(0xDD6) = 2u (0xDD4 kept);
D16(0xDE2) and D16(0xDEA) = hi(W2); D16(0xDF2) and D16(0xDFA) = lo(W2); D16(0xE02) and D16(0xE0A) =
hi(W3); D16(0xE12) and D16(0xE1A) = lo(W3); D16(0xE26) and D16(0xE2E) = bits 8 to 23 of W1. All
other bytes of 0xDB8 to 0xE2F are kept.

#### 40.17.3 Rows (kind 0x09 unlit, 0x0C lit)

Words W0 to W5 (24 bytes); lit = (kind is 0x0C). In this order:

1. If lit: copy-in 512 bytes from RDRAM (D32(0x0F8) modulo 2²⁴) to DMEM 0x380 (the height table).
2. src = bits 0 to 11 of W0 (the row descriptor). dst0 = hi(S32(src)), dst1 = hi(S32(src + 8)),
   stride = D16(0xDBC), all read now. (For aligned src: dst0 = D16(src), dst1 = D16(src + 8).)
3. Copy-in 40 bytes from RDRAM (W4 modulo 2²⁴) to DMEM dst0, and 40 bytes from RDRAM
   ((W4 modulo 2²⁴) + stride) to dst1. If bit 15 of W0 is set: copy-in 40 bytes from (W5 modulo 2²⁴)
   to dst0 + 0x78 and from ((W5 modulo 2²⁴) + stride) to dst1 + 0x78.
4. cx = ((byte 3 of W1 as a signed byte) × 65536 - D16(0xDD0)) modulo 2³², taken as signed 32-bit.
   c2 = floor(cx² / 65536) modulo 2³² (cx² exact in 64 bits).
   g = (cx × D16(0xDC6) + D16(0xDCE) × 65536) modulo 2³².
5. Two row states, row 0 from s0 = (W1 + D16(0xDC0)) modulo 2³² and row 1 from s1 = W1. For each
   row r with its sr: x = (byte 3 of sr) × 256, z = (byte 1 of sr) × 256, flag = (byte 0 of sr) ×
   256 (unsigned halves); dz = ((byte 1 of sr as a signed byte) × 65536 - D16(0xDD4) for row 0 or
   D16(0xDDC) for row 1) modulo 2³², as signed 32-bit; e = (c2 + floor(dz² / 65536)) modulo 2³².
6. Read once now: I = D16(0xE2C) × 65536 + D16(0xE24) (unsigned);
   KK = D16(0xDF0) × 65536 + D16(0xDE0), LL = D16(0xDF2) × 65536 + D16(0xDE2),
   MM = D16(0xDF4) × 65536 + D16(0xDE4), NN = D16(0xDF6) × 65536 + D16(0xDE6),
   OO = D16(0xE10) × 65536 + D16(0xE00), PP = D16(0xE12) × 65536 + D16(0xE02),
   QQ = D16(0xE14) × 65536 + D16(0xE04), RR = D16(0xE16) × 65536 + D16(0xE06) (all as signed
   32-bit); mmax = D16(0xE34), nmax = D16(0xE36); the words E40 = D32(0xE40), E48 = D32(0xE48);
   the halves h20 = D16(0xE20), h22 = D16(0xE22), h26 = D16(0xE26), h28 = D16(0xE28),
   h2A = D16(0xE2A), hD2 = D16(0xDD2), hDA = D16(0xDDA); gstep = D16(0xDD6) × 65536; and the bytes
   sh0 = D8(0x0FC), sh1 = D8(0x0FD).
7. For at = byte 3 of W4, then at + 4, ..., while at ≤ byte 3 of W5 (none if the first is larger):
   a. For row 0 then row 1, from its e:
      - jv = floor(e × I / 65536) (exact), then jv becomes jv² modulo 2⁶⁴; j = bits 47 to 62 of jv,
        then j = min(j, 0x7FFF).
      - k = clamp(KK - e, OO, 0x7FFF); l = clamp(LL - e, PP, 0x7FFF); m = clamp(MM - e, QQ, mmax);
        nn = clamp(NN - e, RR, nmax). Here "KK - e" is a signed 32-bit difference with wrap-around,
        and clamp(s, t, max) is 0 if s and t differ in sign bit (bit 31), otherwise
        min(floor(s × t / 2³²), max) with the product exact in 64 bits. Each result is 0 to 65535.
   b. For row 0 then row 1 (row 1 sees what row 0 wrote):
      - a = hi(S32(src + 8r)) + at (read now). fac = (65534 - m - nn) modulo 2³² (it can wrap when
        m + nn > 65534); f3 = 0x7FFF - k.
      - **Lit:** u1 = S32(a), u2 = S32(a + 0x78). For each channel X of R (byte 3), G (byte 2), B
        (byte 1), with u1X, E40X, E48X that byte of u1, E40, E48:
        c1X = bits 16 to 23 of (fac × u1X + m × E40X + nn × E48X) modulo 2³².
        i1 = (byte 0 of u1 + sh0) mod 256, i2 = (byte 0 of u2 + sh1) mod 256; t1 = D8(0x380 + i1)
        and t2 = D8(0x380 + i2), each as a signed byte.
        y5 = bits 16 to 31 of (t1 × (h2A × 65536 + h22) + t2 × (hDA × 65536 + hD2)) modulo 2³²
        (signed bytes times unsigned words, wrapped). y6 = (y5 + h20) mod 65536.
        y7 = bits 16 to 31 of ((0x7FFF - k) × y6 + k × h28). y = bits 16 to 31 of
        ((0x7FFF - j) × y7 + j × h26). (These sums fit in 32 bits.)
        a1 = D8(0x4FF + t2) (t2 signed: offsets 0x47F to 0x57E). For each channel X of R, G, B:
        vc = floor(((255 - a1) × u2X + 255 × a1) / 256); c2X = bits 16 to 23 of
        (fac × vc + m × E40X + nn × E48X) modulo 2³²; then c2X becomes
        (floor(((f3 × c2X + k × c1X) × 2 modulo 2³²) / 65536) + 1) mod 256.
        c1A = floor(k² / 2²²); c2A = (floor((((0x7FFF - l) × a1 + l × 255) × 2 modulo 2³²) / 65536)
        + 1) mod 256.
      - **Unlit:** vv = S32(src + 0x20 + 4r); dlt = 4 if bit 2 of at is set, else 0;
        a3 = hi(vv) + at + dlt, a4 = lo(vv) + at - dlt. f1 = 0x7FFF - l.
        For half 0 (offset 0, into c1) then half 1 (offset 0x78, into c2):
        - uw = S32(a + offset); tw = the word whose byte b (b = 0 to 3) is floor((S8(a3 + offset +
          b) + S8(a4 + offset + b)) / 2), i.e. the byte-wise floor average of S32(a3 + offset) and
          S32(a4 + offset).
        - For each channel X of R, G, B: va = f1 × uwX + l × twX (exact, below 2³²); then va =
          floor(va × fac / 65536) with an exact 64-bit product (fac unsigned 32-bit); the channel
          becomes bits 16 to 23 of (2 × va + m × E40X + nn × E48X) computed in 64 bits without
          wrapping at 32.
        - ta = 128 × (byte 0 of S32(a3 + offset)) + 128 × (byte 0 of S32(a4 + offset)).
          vy = floor(f1 × (byte 0 of uw) × 256 / 65536) + floor(l × ta / 65536).
          ysh = bits 16 to 31 of (vy × (0x7FFF - j) + j × h26) modulo 2³².
        Then for each channel X of R, G, B: c2X becomes
        (floor(((f3 × c2X + k × c1X) × 2 modulo 2³²) / 65536) + 1) mod 256.
        y = bits 16 to 31 of ((f3 × ys1 + k × ys0) × 2 modulo 2³²) (ys0 from half 0, ys1 from half
        1). c1A = c2A = floor(k² / 2²²).
      - Swapped 32-bit write at a + 0xF0 of the word with bytes 3 to 0 = c1R, c1G, c1B, c1A; swapped
        32-bit write at a + 0x168 of c2R, c2G, c2B, c2A. (For aligned a these are the big-endian
        RGBA words at a + 0xF0 and a + 0x168.)
   c. Write the row points: for row 0 at pv = 0x170 + 2 × at, for row 1 at pv = 0x1C0 + 2 × at,
      swapped 16-bit writes of y at pv, x at pv + 2, flag at pv + 4, z at pv + 6. (For pv a multiple
      of 4, which it is whenever at is even: the big-endian point x, y, z, flag at pv.)
   d. Read D16(0xDC0), D16(0xDC6), D16(0xDCE) now. Both rows' x become (x + D16(0xDC0)) mod 65536;
      row 0's flag becomes (flag + D16(0xDC6)) mod 65536 and row 1's (flag + D16(0xDCE)) mod 65536;
      both rows' e become (e + g) modulo 2³²; then g becomes (g + gstep) modulo 2³². z stays.
8. Load the rows into the vertex buffer. The base (bx, by, bz) = (D16(0x128), D16(0x12A),
   D16(0x12C)) read now. For row 0 (descriptor half rd = hi(W2), points from 0x170, slot word at src
   + 0x10) and then row 1 (rd = lo(W2), points from 0x1C0, slot word at src + 0x18): cnt = bits 0 to
   4 of rd, off = bits 5 to 15 of rd; first point at pbase + off; to = hi(S32(slot word offset)) + 5
   × off. For i = 0 to cnt - 1: with pa = pbase + off + 8i, the slot is floor((to - 0x600) / 40) + i
   if to ≥ 0x600 (none otherwise); if it is below 64, that vertex gets the transform (mvp) of
   ((S16(pa + 2) + bx + bz) mod 65536, (S16(pa) + by) mod 65536, S16(pa + 6)), each as a signed
   half. (x gets the base's z added as well as its x; z gets no base.)
9. Set the walk state: mask1 = RS16(P + 14) as unsigned, mask2 = RS16(P + 12), cb = RS8(P + 2),
   cs = RS8(P + 6), desc = src, hoff = D16(0xDB8) as a signed half, sel = 0. (For a command address
   P that is a multiple of 4: mask1 = hi(W3), mask2 = lo(W3), cb = byte 2 of W0, cs = byte 2 of W1.)
10. Run the walk (40.17.4) from state A.

#### 40.17.4 The walk

The walk is a small state machine over states CELLS, NEXT, A and B. Each state run counts as one
step; after 4096 steps the walk ends wherever it is.
- **CELLS:** draw the cell (40.17.5) at G = desc - sel (a 32-bit value; offsets from it wrap at
  4096), then the cell at G + 8. Go to NEXT.
- **NEXT:** if sel = 0x10, go to B. Otherwise cb becomes (cb + cs) mod 256; then if byte 0 of mask1
  and byte 0 of mask2 are both 0, the walk ends; otherwise go to A.
- **A:** sel becomes 0x10. Look at bits 7 and 15 of mask1 before shifting; mask1 becomes
  (2 × mask1) mod 65536. If bit 7 was clear, go to B; else if bit 15 was clear, go to CELLS; else
  the walk ends.
- **B:** sel becomes 0. The same with mask2 (bits 7 and 15 of its 16-bit pattern, then doubled
  modulo 65536 and kept as a signed half): if bit 7 was clear, go to NEXT; else if bit 15 was clear,
  go to CELLS; else the walk ends.

#### 40.17.5 A cell

Drawing the cell at G (one triangle):
1. Corner indices: i0 = S16(G + 16) + cb, i1 = S16(G + 22) + cb, i2 = S16(G + 20) + cb (unsigned
   halves plus a byte; for G a multiple of 4 these are D16(G + 18), D16(G + 20), D16(G + 22) plus
   cb).
2. For corner t = 0, 1, 2 in order:
   a. Its DMEM address is D16(0xD58 + 2 × floor(it / 2)) (offset modulo 4096; this equals
      S16(0xD58 + 2 × (floor(it / 2) with bit 0 inverted))). Its slot by the unsigned rule (40.9.5).
      If there is no valid slot, the cell ends here (earlier corners keep what step b gave them, and
      0x100 to 0x103 are not touched).
   b. ca = 0xB78 + 2 × it + (hoff mod 4096) (32-bit; reads wrap at 4096). C = S32(ca). The vertex's
      r, g, b, a become byte 3, 2, 1, 0 of C, each divided by 255 at run time in the current mode
      ("c/255" in 40.1). alphaSum adds byte 0 of C.
3. The blend flag, D8(0x103):
   - if hoff = 0: D32(0x100) becomes 0;
   - else if alphaSum = 0: D8(0x103) becomes 0;
   - else if hoff > 0: D8(0x103) becomes 0x10;
   - else if alphaSum ≠ 765: D8(0x103) becomes 0;
   - else (hoff < 0 and all three alphas 255): with at_t = S8(0xB00 + 2 × it + (hoff mod 4096)) for
     each corner: if the three are all 0, corner 0's vertex alpha becomes at_0 divided by 255 (that
     is +0 in every mode) and D8(0x103) becomes 0x20; otherwise D8(0x103) becomes 0x10 and each
     corner's vertex alpha becomes at_t divided by 255, at run time in the current mode ("c/255" in
     40.1).
4. Draw the terrain triangle (below) on the three slots.

**Terrain triangle** (slots v0, v1, v2):
1. If the three are outside together (40.9.4), nothing more.
2. a16 = D8(0x101) × 256 + D8(0x102); b = D8(0x103); c = a16 OR b. D16(0x100) becomes c (so
   D8(0x100) takes the old D8(0x101), and D8(0x101) becomes the old D8(0x102) OR D8(0x103)).
3. If the low 24 bits of D32(0x58C) are 0 (no sub-list): if c is not 0, replay the command pair at
   0xE50 + b (40.17.7). Draw the triangle (40.10.1) on v0, v1, v2, textured. Done.
4. Otherwise: run the sub-list. Then mh = 0xEF000000 OR modeH (bitwise; modeH as it is now);
   D32(0xE50) becomes mh, D32(0xE54) becomes modeL; ec = mh with bits 20 and 21 cleared;
   D32(0xE70) becomes ec; D32(0xE60) becomes ec with bit 20 set. Then gsel = D8(0x101) (as it is
   now, after step 2 and the sub-list); if gsel is not 0, replay the command pair at 0xE50 + gsel.
   Draw the triangle on v0, v1, v2, textured.

#### 40.17.6 0xBE: texture coordinates, then the walk

hoff becomes lo(W0) as a signed half. Then, with G = desc - sel:
1. Corner indices: for the offsets 16, 22, 20 and 30 (corners 0 to 3), ic = floor((S16(G + offset) +
   cb) / 2).
2. Each corner's DMEM address is D16(0xD58 + 2 × ic) (modulo 4096); its slot by the **signed** rule
   (40.9.5). If any of the four is invalid, the command ends here (no walk).
3. t1 = (lo(W1) as a signed half) / 32, s2 = (hi(W1) as a signed half) / 32 (each converted to
   float and divided by 32, exact in every mode). In order: corner
   0's vertex gets s = 0, t = t1; corner 1's s = s2, t = 0; corner 2's s = 0, t = 0; corner 3's
   s = s2, t = t1 (when two corners share a vertex, the later wins).
4. Run the walk from state CELLS.

Length 8.

#### 40.17.7 Command pairs kept in DMEM

Replaying the pair at offset A: keep modeH and modeL; run the state command (40.8) with w0 = S32(A),
w1 = S32(A + 4); then read S32(A + 8) and S32(A + 12) (after the first ran) and run that as a state
command; then put modeH and modeL back. Whatever the two commands sent (set-other-modes commands
with the temporary modes, RDP commands) stays sent; DMEM writes they made (0xBC) stay.

The pairs used: at 0xE50, the saved set-other-modes command (D32(0xE50), D32(0xE54)) and the command
a sub-list ended with before a 0xBD (D32(0xE58), D32(0xE5C)); at 0xE60, the modes with cycle type 1
and whatever is at 0xE68; at 0xE70, the modes with cycle type 0 and whatever is at 0xE78. Other
values of b or gsel read other offsets as they are.


### 40.18 What runs the sub-list, and RDP output order

The sub-list (40.5.4) is run by:
- a triangle command, after its corners are set and before drawing, when at least one of its
  triangles passed the clip test;
- 0x05 kind 0x24, first;
- 0x05 kind 0x15, after its checks and computations, before anything is sent;
- 0xE4, first;
- a terrain triangle, when D32(0x58C) names a list, before its pair replay and drawing.

RDP words, in order, per command (all through hleEmit, directly or inside the interface functions):
- 0xB9, 0xBA: one set-other-modes command (hleOtherModeMask).
- 0xC0 to 0xFF passed on: whatever hleRdpCommand sends.
- 0xE4, 0xE5: the sub-list's output (0xE4), then the two words.
- Triangles: the sub-list's output, then triangle 1's RDP triangles, then triangle 2's.
- Point sprites: the sub-list's output; then per kept vertex: set primitive depth, set primitive
  colour, and the two rectangle words if the rectangle is not empty.
- Single sprite: the sub-list's output, set primitive depth, set primitive colour, set fog colour
  (fog on), the two rectangle words (if not empty).
- Terrain rows and 0xBE: per drawn cell: the sub-list's output (when D32(0x58C) names one), the
  replayed pair's output, the triangle.
- Everything else sends nothing.


### 40.19 What lasts, dry mode, timing, bounds

#### 40.19.1 What lasts

**Within a task**, from command to command: all of DMEM; the vertex buffer; the core state the
commands set (mvp, viewport, geometry, other modes, texture state, fog); f5bGenMtx, f5bStMtx; the
walk state; the list levels and f5Jump entries.

**From task to task** (and from a dry run to the run that follows it, as with the dry run MLE makes
before taking a task over):
- f5bDmem: every byte except those reloaded from the data (40.4.3) and the words cleared at list
  start (40.4.4). Notably the DMA list state at 0xFD4 to 0xFDF always carries over, and so does
  everything above the data's size.
- f5bGenMtx and f5bStMtx (set only by move memory 0x010E403F).
- The walk state (40.17.0).
- The core's vertex buffer (all fields), vscale and vtrans, fogMul and fogOffset, texTile and
  texLevel.
- The f5Jump entries keep their values but are never read before being set.

Reset per task: by the core, mvp (identity), geometry, texOn, texScaleS/T, modeH, modeL, segments;
by this module, the DMEM data part and the words of 40.4.4.

#### 40.19.2 Dry mode

In dry mode (the dry field: N64HLECHECK's counting and MLE's dry run) the module does exactly the
same, with all DMEM, struct and vertex-buffer changes, except that nothing is written to RDRAM: the
copy-outs (40.2.4) and the particles' live-mask write are skipped. The DPC clock is still read. The
core counts the RDP words instead of sending them.

#### 40.19.3 Timing

This family has no costs: hleCharge counts nothing for it and the module makes no hleCharge calls
(the charges inside hleDrawTriangle count nothing either). The task's time is the core's, from the
number of RDP words sent through hleEmit.

#### 40.19.4 Bounds and edge cases

- At most 2²² main-loop commands per task; at most 2²⁰ commands per sub-list run; at most 4096
  block changes per list DMA; at most 4096 walk steps per walk.
- Levels 0 to 18; a call or sub-list run that would go past 18 is skipped (a call as 8 bytes; a
  sub-list run without clearing D32(0x58C)).
- Triangle commands read 32 bytes whatever their length. A corner address below 0x600 ends the
  command after the earlier corners were updated.
- Every DMEM offset computed from data wraps at 4096 (through the swapped reads and writes), except
  the light type byte of 40.12.3.
- The DMA-list remaining count is tested through a wrapped signed difference (40.7.2): a D32(0xFDC)
  of 2³¹ or more usually counts as short and then copies that many bytes (as unsigned) one by one;
  real lists never do this.
- Copies with RDRAM addresses that are not multiples of 4 scramble the bytes within each group of
  four (40.2.4); this is the reference behaviour.
- A DMEM data size that is not a multiple of 4 loads the mirrored set of offsets (40.4.3).
- Point sprites divide by wi, ox and oy: wi can be 0 when w is 2³² or more, and ox or oy can be 0
  when maxX or maxY is 0; the reference build then faults (40.14).
- The particle respawn loop may not end for extreme rates (40.13).
- RDRAM addresses are taken modulo 2²³ on access.
- Unknown opcodes and unknown 0x05 kinds are skipped as 8 bytes; there is no error and no rejection.


### 40.20 Notes (where the reference departs from GLideN64 or the hardware)

1. DMEM is kept the way GLideN64 keeps it, each aligned group of four bytes reversed, and computed
   offsets are read through that layout (40.2.2). On the RSP an unaligned access would read the
   bytes in order; the swapped results differ and are the reference.
2. RDRAM-to-DMEM copies mirror each byte address on both sides (40.2.4), as GLideN64's byte copies
   do; the RSP's DMA works on 8-byte-aligned addresses instead. The two agree for aligned addresses
   and lengths.
3. The particle respawn reads the emulated RDP clock register (DPC_CLOCK); GLideN64 uses host time.
4. The particle loop visits every slot up to the highest live bit, live or not, as GLideN64 does.
5. 0xBE's corner slots use a signed division truncating toward zero (addresses 0x5D9 to 0x5FF give
   slot 0, lower ones end the command); GLideN64's is unsigned. Terrain cells and triangle commands
   stop at an invalid slot; GLideN64 does not check.
6. Terrain rows add the base's z to x when loaded, as GLideN64 does.
7. The single sprite stops when ox or oy is 0; GLideN64 would divide by zero. The point sprites do
   not have that check (40.14).
8. Sprite positions on screen are computed without the widescreen squeeze that hleDrawTriangle
   applies to triangles, and the rectangles go out through hleEmit unchanged.
9. Calls and sub-lists nest to level 18.
10. The set-up flag D8(0x37E) is cleared at every task start (with D32(0x37C)), so each task's first
    0x0F command does the set-up.
11. Untextured triangles are never culled, and textured ones with both cull bits are culled at the
    back only; shading is smooth whenever shade is on (as GLideN64).
