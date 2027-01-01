# MDSL - ModuOS Shader Language

C-style shaders for UMCS v2.0 (vertex, fragment) and v2.1 (compute).

    python3 mdslc.py shader.mdsl -a UMCS  -o shader.umcs
    python3 mdslc.py shader.mdsl -a WUMCS -o shader.wumcs

## A shader

    shader fragment;          // or: shader vertex; or: shader compute;

    uniform float3 tint;
    texture albedo;           // slot 0 (or: texture albedo : 3;)
    in float2 uv;             // varying 0

    void main() {
        color = texture(albedo, uv) * float4(tint, 1.0);
    }

## Built-ins

| Name | Stage | Meaning |
|---|---|---|
| `position` | vertex, write | clip-space float4 |
| `color` | fragment, write | output RGBA |
| `fragcoord` | fragment, read | x, y, z, 1/w |
| `discard;` | fragment | drop the pixel |

## Inputs, outputs, uniforms

- `in` (vertex) is an attribute. `out` (vertex) and `in` (fragment) are varyings.
- Each takes one location (0..7), numbered in declaration order. Use
  `in float2 uv : 1;` to pick one. Vertex `out` and fragment `in` match by
  location, not by name.
- `uniform` values live in constant buffer 0, tightly packed, 4 bytes per
  number, matrices column by column. The WUMCS header lists each byte offset.

## Language

- Types: `float int bool float2 float3 float4 mat2 mat3 mat4` (`vec*` also work).
- `if else for while break continue return`, `?:`, functions (define before or
  after use, no recursion), `const`, globals.
- Operators as in C. `*` with a matrix is matrix multiplication. Swizzles
  `.xyzw` / `.rgba`, constant indexing `m[1]`, `v[2]`.
- Math: `sin cos sqrt rsqrt pow exp exp2 log log2 abs min max clamp saturate
  mix lerp step smoothstep floor fract mod dot cross length distance normalize
  reflect`
- Textures: `texture(t, float2)` (or `sample`), `fetch(t, float2 texel)`.
- `%` on floats is GLSL-style `mod` (floored). On ints it is C-style.

Not supported yet: arrays (other than compute memory, below), structs,
`#include`, preprocessor.

## Compute

    shader compute;
    local_size(64, 1, 1);          // required: x, y, z invocations per group

    buffer float src : 0;          // storage buffer, slot 0..3 (default: next free)
    buffer int   hist;
    uniform int  n;                // constant buffer 0, as in the other stages
    shared int   tile[64];         // work-group shared memory, constant size

    void main() {
        int i = global_x;
        tile[local_x] = int(src[i]);
        barrier();
        atomic_add(hist[tile[(local_x + 1) % 64] & 255], 1);
        src[i] += 1.0;
    }

A compute shader has no `in`, `out`, `texture`, `position` or `color`, and
`mdslc` writes the shape and shared size into the module header. It needs a GPU
that advertises compute (`GPU3D_CAPF_COMPUTE`); see sdk/UMCS_ABI.md.

| Name | Type | Meaning |
|---|---|---|
| `local_x/y/z` | int | invocation id inside the group |
| `local_index` | int | flat id, `x + y*sx + z*sx*sy` |
| `group_x/y/z` | int | work-group id |
| `global_x/y/z` | int | `group * local_size + local` |
| `num_groups_x/y/z` | int | groups in the dispatch |
| `local_size_x/y/z` | int | the `local_size(...)` values |

- `name[i]` reads or writes a `buffer` or `shared` element (`float` or `int`,
  4 bytes, indexed by element, not byte). Every assignment form works: `=`,
  `+=`, `++`. There is no bounds check: stay inside the bound range. A dispatch
  is a whole number of groups, so guard with `if (global_x < n)`.
- `barrier();` waits for the whole group and orders shared and buffer writes.
  Every invocation of the group must reach it the same number of times: put the
  guard inside the loop body, not around the barrier, and never `return` early
  in a shader that has one. Kernels with a barrier run on a slower scheduling
  path on the host (about two group barriers per basic block), so keep their
  loops tight; kernels without one are not affected.
- `memory_barrier();` orders this invocation's memory accesses within the group.
- `atomic_add atomic_min atomic_max atomic_umin atomic_umax atomic_and
  atomic_or atomic_xor (buffer[i], value)` work on `int` memory and return the
  old value. `float` buffers have no atomics.
- Shared memory starts undefined. Total shared memory is at most 16 KiB (16320
  bytes if the shader uses `barrier()`).
- `texture`, `discard`, `fetch` are not available.

Run a compute shader from a program with `gfx2d_compute_*` (userland/gfx2d.h);
userland/computedemo.c is a complete example, and
`python3 tools/umcs/wumcs-emu-test.py` checks the compiler against a reference
interpreter without needing a GPU.

## Limits (from the ABI)

4096 instructions per shader, 65536 executed steps per invocation (graphics;
the host compute path does not enforce the step cap, see UMCS_ABI.md). Function
calls are inlined, so big functions called often add up.
