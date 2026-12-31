# Slang's own uniformity validation

Why JAGE does not use Slang's `dynamic_uniform` and `-validate-uniformity` for the non-uniform
resource index rule (manual chapter 07, "Non-uniform resource indexing").

- `bl.slang`: a bindless module whose functions mark their index parameters `dynamic_uniform`;
  `sample_bindless(texture, sampler, uv)` takes the indices and the texture coordinate.
- `prototype.slang`: six fragment entries. In every one the resource indices are push-constant
  values or values read from a buffer at a push-constant address, so they are uniform per draw.
  Only the texture coordinate varies per pixel.
- `slangc_output.txt`: the exact output of `run.sh` with the pinned Slang 2026.19
  (`sh run.sh build/_deps/slang-2026.19/bin/slangc`, macOS arm64, 2026-10-17).

What it shows:

1. False findings. Slang reports `argument might not be dynamic uniform` for the `texture` (and in
   `fsF` the `sampler`) argument of fsA, fsB, fsC, fsD and fsF. In fsB the arguments are
   `gPush.tex` and `gPush.smp` directly. Only fsE passes: its `dynamic_uniform` functions
   (`bindless_texture`, `bindless_sampler`) take the index as their only argument. A non-uniform
   argument anywhere in a call (the UV) is attributed to a `dynamic_uniform` parameter. The call
   handling in `source/slang/slang-ir-uniformity.cpp` at tag v2026.19 records
   `key.nonUniformParams.add(i)`, the work-list index `i`, where the argument index `argi` is meant,
   so the parameter a non-uniform argument taints inside a callee is not the one it was passed to.
2. Warnings only. Every compile exits 0: E41201 is a warning, there is no error for the low
   profile to raise.

Helper functions are the norm in the engine shaders (`sample_or`, `sample_level`, the lighting
helpers), so the facility would flag clean shaders. JAGE runs its own
pass over the optimised SPIR-V instead (`engine/shaders/src/uniformity.cpp`).
