# UMCS v2.0 Execution ABI

Defines what the opcodes in `umcs.h` mean at run time. Constants live in
`umcs.h`; this file is the semantics. The MB2GPU interpreter
(`modules/mb2gpu_umcs.h`) is the reference implementation. Structural
validation of binaries is MVC3's job; the interpreter is still safe on any
word stream (see Faults).

## Machine state

- 1024 x 32-bit registers, untyped bit patterns. `r1023` (`UMCS_REG_RZ`) reads
  0 and discards writes. All registers are zeroed at invocation start.
- 16 predicates `p0..p15`, `p0` hardwired true, all others false at start.
- 256 words of private local memory (`LDL`/`STL`), 8-deep call stack.
- Per invocation: at most `UMCS_MAX_STEPS` (65536) executed instructions.

Execution model is scalar: one invocation at a time. `SSY`/`SYNC` are no-ops
and the divergence stack is unused. A wave backend may add it later without
changing program semantics.

## Predication

Every instruction carries a 4-bit `pred` field. 0 or `p0` means always
execute; otherwise the instruction executes only if `p[pred]` is true.
Skipped instructions have no effect. Exceptions: `BRAP` takes the branch when
`p[pred]` is true, `BRAPN` when it is false (`BRAPN` with `pred=0` never
branches).

## Modifiers (format R, float ops)

| bit | meaning |
|-----|---------|
| 0 / 1 / 2 | negate `rs` / `rt` / `ra` |
| 3 / 4 / 5 | absolute value of `rs` / `rt` / `ra` (applied before negate) |
| 6 | saturate result to [0,1], NaN -> 0 |

`MOV` honours the `rs` abs/neg bits (bit-level sign operations). Integer ops
ignore modifiers except `ICMP`/`FCMP`/`SWZL`/`MOVP`, below. `FSAT` ignores
bit 6.

## Operand roles (format R)

| op | semantics |
|----|-----------|
| `MOV` | `rd = rs` |
| `MOVI` (I) | `rd = imm32` |
| `MOVHI` (I) | `rd = (rd & 0xFFFF) \| (imm32 << 16)` |
| `MOVP` | mod bit0 = 0: `rd = p[rs&15] ? 0xFFFFFFFF : 0`; bit0 = 1: `p[rd&15] = (rs != 0)` (`p0` unchanged) |
| `SWZL` | `rd+i = rs + sel(i)` for i = 0..3, `sel(i) = mod[2i+1:2i]`; all four sources read before any write |
| `PACK` | `rd = ` four floats `rs..rs+3` saturated to unorm8, component 0 in the low byte |
| `UNPACK` | inverse of `PACK` into `rd..rd+3` |
| `IADD ISUB IMUL` | wrapping 32-bit on `rs`, `rt` |
| `IADDI` (I) | `rd += (int32)imm32` |
| `IMULHI` | high 32 bits of signed 64-bit product |
| `IDIV IMOD` | signed; divide by 0 gives 0; `INT_MIN / -1` gives `INT_MIN` (`IMOD` gives 0) |
| `AND OR XOR NOT` | bitwise (`NOT` uses `rs`) |
| `SHL SHR SAR` | `rs` shifted by `rt & 31` |
| `ICMP` | `p[rd&15] = cmp(rs, rt)`; condition = `mod[2:0]` (`UMCS_CMP_*`: EQ NE LT LE GT GE LTU GEU) |
| `FCMP` | as `ICMP` on floats; only the abs bits apply (`mod[2:0]` is the condition, so there is no negate); unordered is false except NE |
| `ISEL FSEL` | `rd = p[ra&15] ? rs : rt` |
| `CLZ POPCNT BREV` | on `rs`; `CLZ(0) = 32` |
| `FADD FSUB FMUL` | `rs op rt` |
| `FFMA` | `rs*rt + ra`, separately rounded (no fusion) |
| `FDIV` | `rs / rt` |
| `FRCP FRSQ FSQRT` | on `rs` |
| `FMIN FMAX` | NaN operand is ignored in favour of the other |
| `FSAT` | clamp to [0,1], NaN -> 0 |
| `F2I` | truncate toward zero, saturating, NaN -> 0 |
| `I2F` | signed int to float |
| `F2H H2F` | IEEE half, round-to-nearest-even on `F2H`; half bits in the low 16 bits |
| `FSIN FCOS` | radians. Polynomial, absolute error <= 1e-5 for \|x\| < 1e6 |
| `FLOG2 FEXP2` | polynomial, relative error <= 1e-5; `log2(0) = -inf`, `log2(<0) = NaN`; `exp2` clamps its input to [-126, 127] |

Compare results are only ever written to predicates, never to `rd` as a value
(use `MOVP` to materialise one).

## Control flow (format B)

Branch offsets are in words, relative to the branch instruction itself. A
target outside the program is a fault.

`BRA` (guarded by `pred`), `BRAP`, `BRAPN`, `CALL` (pushes the next pc, depth
8), `RET` (empty stack = exit), `EXIT` (format R, no operands), `KILL`
(discards the fragment; honours predication, so `KILL` with `pred=n` is a
conditional discard). Falling off the end of the program is a fault, not an
exit. `EMIT`/`ENDPRIM` fault: there is no geometry stage.

## Memory and texture (format M)

Address = `r[rs] + offset` (bytes, `offset` signed 19-bit). Use `r1023` as the
base for absolute addressing.

| op | semantics |
|----|-----------|
| `LDU` | 32-bit load from constant buffer slot `tex` (0..3), `sz` must be `UMCS_SZ_32`. Out-of-range reads return 0. Slot is bound per stage by `SET_CONSTANT_BUFFER` |
| `LDL STL` | 32-bit local memory, byte address, `sz` must be `UMCS_SZ_32`. Out-of-range loads return 0, stores are dropped |
| `TEX TEXB TEXL` | sample texture slot `tex` (0..7) at normalised `(r[rs], r[rs+1])`; result `rd..rd+3` = RGBA floats. Unbound slot returns (0,0,0,1). No mip chain exists yet, so bias/LOD registers are ignored and `TEXB`/`TEXL` behave as `TEX`. Filtering uses the sampler's `mag_filter`, wrap from `SET_SAMPLER` |
| `TEXF` | integer texel fetch at `(r[rs], r[rs+1])`, no filtering; out-of-range returns (0,0,0,0) |
| `MEMBAR PREFETCH` | no-ops |
| `LDS STS LDG STG ATOMIC BAR` | compute stage only (see "Compute stage" below); fault in the graphics stages |
| `TEXG` | faults in the software backend |

## Stage I/O

Every attribute and varying is a vec4 occupying four consecutive registers.

**Vertex stage**

- Inputs: attribute at layout `location` L is in `r(4L)..r(4L+3)`, locations
  0..7. Missing components default to `(0, 0, 0, 1)`. Integer formats
  (`R32_UINT`, `R16_UINT`) deliver raw integer bits.
- Outputs: clip-space position `r32..r35` (x, y, z, w); varying i at
  `r(36+4i)`, i = 0..7.

**Fragment stage**

- Inputs: perspective-correct varying i at `r(4i)`; fragment coordinate at
  `r32..r35` = (x + 0.5, y + 0.5, z in [0,1], 1/w).
- Output: colour `r64..r67` (RGBA, float, clamped on write to the target).
- `KILL` discards. The fragment depth cannot be written by a shader.

A program may use registers freely outside these windows.

## Fixed-function conventions

- Clip volume: `0 <= z <= w`, `w > 0`. Near, far and eps-`w` are clipped;
  x/y are limited by the bounding box.
- NDC y is up; window y is down. Pixel centres at +0.5; top-left fill rule.
- A triangle is counter-clockwise when it appears CCW in NDC; `front_ccw`
  selects which winding is front.
- Depth = `zmin + z/w * (zmax - zmin)`, interpolated linearly in window
  space; compared in `D32_FLOAT` surfaces.
- With no vertex shader bound: location 0 is the position and location 1
  (default white) becomes varying 0. With no fragment shader: output colour is
  varying 0.
- Supported draws: `TRIANGLE_LIST`, `TRIANGLE_STRIP` (strip winding is
  alternated), `DRAW` and `DRAW_INDEXED` (16/32-bit). Lines, points, compute
  and `PRESENT` return `GPU3D_ERR_NOSYS`.

## Container and faults

`shader_create` accepts a module with magic `UMCS_MAGIC`, major version 2,
`capability_bits == 0`, 1..4096 instructions and exact size
`20 + 8 * instr_count`. A stage other than vertex or fragment returns
`GPU3D_ERR_NOSYS` on the software backend; the compute stage is only accepted
by backends that advertise `GPU3D_CAPF_COMPUTE` (see below).

A fault (unknown opcode, branch out of range, call overflow, step cap
exceeded, a faulting op above) aborts the job with `GPU3D_ERR_INVAL`. Reads
of undefined state never fault; they return 0.

## Compute stage (UMCS 2.1)

Compute is an extension, not a change: graphics modules stay 2.0 and behave as
above. It exists only on backends that set `GPU3D_CAPF_COMPUTE`. The software
backend (MB2GPU) does not implement it and never will; `shader_create` for
`GPU3D_STAGE_COMPUTE` returns `GPU3D_ERR_NOSYS` there.

### Module

Version 2.1 (`UMCS_VERSION_MINOR_COMPUTE`), `capability_bits == 0`, same size
rule as above. The header's `reserved` word carries the work-group shape and
the shared-memory size (`UMCS_CS_PACK` in `umcs.h`):

| bits | meaning |
|------|---------|
| 7:0 | local size x, 1..128 |
| 15:8 | local size y, 1..128 |
| 22:16 | local size z, 1..64 |
| 31:23 | shared memory in units of 64 bytes, 0..256 (16 KiB) |

`x * y * z` is at most 128. A dispatch gives only the number of work groups;
the group shape belongs to the shader. A shader reading shared memory it did
not declare is rejected at creation when the address is static.

### Registers

Same machine as above (1024 untyped 32-bit registers, 16 predicates, 256 words
of local memory, 8-deep call stack). The stage fills these with unsigned
integers; everything else starts at 0.

| registers | contents |
|-----------|----------|
| `r0..r2` | local invocation id x, y, z |
| `r3` | flat local index, `x + y*sx + z*sx*sy` |
| `r4..r6` | work-group id |
| `r8..r10` | global invocation id, `group_id * local_size + local_id` |
| `r12..r14` | number of work groups in the dispatch |
| `r16..r18` | local size |

Invocations whose global id lies past the logical problem size are the
shader's business: a dispatch is always a whole number of groups.

### Memory ops (format M)

All access is 32-bit (`sz` must be `UMCS_SZ_32`; `ATOMIC` reuses `sz`, below).
Address is `r[rs] + offset` in bytes and must be 4-byte aligned.

| op | semantics |
|----|-----------|
| `LDG` | `rd = *(u32*)(storage[tex] + addr)` |
| `STG` | `*(u32*)(storage[tex] + addr) = rd` (note: `rd` is the source) |
| `LDS` / `STS` | the same on work-group shared memory; `tex` is ignored |
| `ATOMIC` | `v = rd; rd = old; mem = op(old, v)`, atomically; `sz` is the operation: 0 add, 1 signed min, 2 signed max, 3 unsigned min, 4 unsigned max, 5 and, 6 or, 7 xor. `tex` is the storage slot, or `0xFF` for shared memory |
| `LDU` | constant buffer slot `tex` (0..3), as in the graphics stages |
| `LDL` `STL` | private local memory, as above |
| `MEMBAR` | orders this invocation's storage and shared accesses within the work group |
| `BAR` | work-group barrier, see below |

`tex` selects one of 4 storage slots, bound with `GPU3D_OP_SET_STORAGE_BUFFER`.
Storage buffers are plain bytes with no type. The address must lie inside the
bound range: out-of-range access is undefined on the host backends (typically
loads return 0 and stores are dropped, but nothing guarantees it). Shared
memory is **not** zeroed; reading what no invocation wrote is undefined.
Texture ops and `KILL` are not available in compute.

### Barrier

`BAR` makes every invocation of the work group wait until all of them have
reached it, and orders their shared-memory and storage writes before it against
reads after it, for the whole group. Rules, because hardware gives you no
second chance:

- it must not be predicated (`pred` must be 0);
- every invocation of the group must execute it the same number of times, so a
  `BAR` inside a loop needs a loop count that is the same for the whole group,
  and no invocation may `EXIT` or `RET` out of the program while others are
  still headed for a `BAR`. Guard loads and stores with predicates or bounds
  tests instead of leaving early.

Breaking this is undefined behaviour (typically a GPU hang). Between work
groups there is no ordering at all. Between *dispatches* of one job there is a
full barrier, and the last dispatch is finished before the job's fence signals.

### Atomics and ordering

Atomics are coherent across the whole dispatch, so a histogram or reduction can
combine results from different work groups. Plain `STG`/`LDG` from different
groups to the same word are a data race.

### Limits

128 invocations per group, 16 KiB shared memory, 65535 groups per dimension,
4 storage buffers, 4 constant buffers, 4096 instructions. The 65536-step cap
is a property of the software interpreter and is **not** enforced by the host
backends, which run whatever the GPU runs: keep loops bounded, because an
endless one is a hung GPU, not a fault.
