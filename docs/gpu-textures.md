# Textures and samplers in gpu fns

Status: 2D float textures and samplers are built: `texture2d`, `texture2d<unfilterable>`, `sampler`,
`sampler<nonfiltering>`; `sample`, `sampleLevel`, `sampleBias`, `sampleGrad`, `load`, and `width(level)`,
`height(level)` and `levels()` in place of `size` until gpu fns have `vec2u`. `load` takes `x, y` as u32s for the same
reason. Render to texture is built as `g.pass({target | targets, depth, clear | keep})` rather than `g.frame(rgb, {...})`
(wika has no optional parameters), and a `depth32float` texture is read as a `texture2d<unfilterable>`. Bindless is
built as a group's `table<texture2d, n>`, indexed by a u32 (`t[i].sample(s, uv)`): the device's resource table where
`gpu.open({bindless: true})` finds one (Dawn's, experimental, render pipelines), else a group of the n textures and a
switch; past its textures a table reads an opaque black 1 x 1 texture, on the CPU (a list of images) as on the GPU. The rest of
this document (integer, cube, array, 3D, depth and storage textures, comparison samplers, gather) is the design the gpu fn translator (`src/wgsl.cpp`), its CPU run (`src/gpu_eval.cpp`) and
`std/gpu` will follow.

The rule is the same as for every other gpu fn feature: a gpu fn that uses a texture runs on the CPU too, and computes
what the GPU computes. Where WebGPU fixes the result, the CPU matches it exactly. Where WebGPU leaves room (filtering
precision, level selection), this document says how close the two must be.

## Types

Textures and samplers are resources: they live in a group type, next to `uniform<T>` and `storage<T>`.

```
type Material = {
  albedo: texture2d,                 // texture_2d<f32>: sampled, filterable
  bumps: texture2d<unfilterable>,    // texture_2d<f32>, read with load() or a nearest sampler only
  ids: texture2d<u32>,               // texture_2d<u32>
  sky: textureCube,                  // texture_cube<f32>
  layers: texture2dArray,            // texture_2d_array<f32>
  volume: texture3d,                 // texture_3d<f32>
  shadow: depthTexture2d,            // texture_depth_2d
  out: storageTexture2d<"rgba8unorm">,          // texture_storage_2d<rgba8unorm, write>
  scratch: storageTexture2d<"r32float", "read_write">,
  smooth: sampler,                   // sampler
  pcf: comparisonSampler,            // sampler_comparison
}
```

- A group type holds resources only (as it does now). A texture or sampler is never a value: it can't be put in a var,
  returned, compared, or stored in a struct or buffer. It is passed along with its group.
- `texture2d<u32>` and `texture2d<i32>` need unsigned and signed vectors. These come with textures: `vec2u`, `vec3u`,
  `vec4u`, `vec2i`, `vec3i`, `vec4i`, with the same operators as `u32` and `i32` component by component. On the CPU
  they are `u32s` and `i32s` of 2 to 4 elements, as `vec2f` is an `f32s` of 2.
- Storage texture formats are those WebGPU allows for storage: `rgba8unorm`, `rgba8snorm`, `rgba8uint`, `rgba8sint`,
  `rgba16float`, `rgba16uint`, `rgba16sint`, `rgba32float`, `rgba32uint`, `rgba32sint`, `r32float`, `r32uint`,
  `r32sint`, `rg32float`, `rg32uint`, `rg32sint`, `bgra8unorm` (where the device has it). Access is `"write"` (the
  default), `"read"` or `"read_write"`.

## What a gpu fn does with them

| wika | WGSL | stages | returns |
| --- | --- | --- | --- |
| `t.sample(s, uv)` | `textureSample` | fragment | `vec4f` (`num` for a depth texture) |
| `t.sampleLevel(s, uv, level)` | `textureSampleLevel` | all | the same |
| `t.sampleBias(s, uv, bias)` | `textureSampleBias` | fragment | `vec4f` |
| `t.sampleGrad(s, uv, ddx, ddy)` | `textureSampleGrad` | all | `vec4f` |
| `t.compare(s, uv, ref)` | `textureSampleCompare` | fragment | `num` |
| `t.compareLevel(s, uv, ref)` | `textureSampleCompareLevel` | all | `num` |
| `t.gather(s, uv, component)` | `textureGather` | all | `vec4f` |
| `t.load(xy, level)` | `textureLoad` | all | `vec4f`, `vec4u` or `vec4i` by the texture's kind |
| `t.store(xy, value)` | `textureStore` | fragment, compute | nothing |
| `t.size(level)` | `textureDimensions` | all | `vec2u` (`vec3u` for 3D) |
| `t.levels()`, `t.layers()` | `textureNumLevels`, `textureNumLayers` | all | `u32` |

- `uv` is a `vec2f` (a `vec3f` direction for a cube, a `vec3f` for 3D). An array texture takes its layer after `uv`:
  `t.sample(s, uv, layer)`. `xy` is a `vec2u` (or `vec2i`).
- What a stage can't call is a compile error at the call: `sample() needs derivatives, which only a fragment fn has:
  use sampleLevel(s, uv, 0)`. A gpu fn called from both a fragment and a vertex fn gets the stricter rule, as stage
  rules do now.
- WGSL requires `sample`, `sampleBias`, `compare` and derivatives to run in uniform control flow. The translator
  checks this with WGSL's own uniformity rules, so the error points at the wika call and the branch that makes it
  non-uniform. Until that check exists, the WGSL compiler's error is mapped back to the wika line (as other WGSL
  compile errors are now).
- `dpdx`, `dpdy` and `fwidth` (`math.dpdx(v)` and so on, and `gpuQuad` to run a fragment fn on a quad on the CPU)
  exist already. They are fragment-only and follow the same uniformity rule.

## On the CPU

A texture's value on the CPU is an image, and a sampler's is a description of how it samples:

```
var albedo = gpu.image({width: 4, height: 4, format: "rgba8unorm", data: u8s(64)})      // levels: [u8s, ...] for mips
var smooth = {filter: "linear", mipmap: "nearest", address: "repeat"}                   // the sampler, as data
var lit = shade(v, {albedo: albedo, smooth: smooth, ...})                              // a gpu fn, on the CPU
```

- `gpu.image` is plain data (width, height, depth or layers, format, and each mip level's bytes). It needs no GPU.
  `g.texture(image)` uploads one, `tex.read()` downloads one, so a test can run a gpu fn on the CPU and on the GPU from
  the same image and compare.
- A sampler is a map with WebGPU's sampler fields: `filter` (`"nearest"` or `"linear"`, or `mag` and `min` apart),
  `mipmap`, `address` (or `addressU`, `addressV`, `addressW`: `"clamp"`, `"repeat"`, `"mirror"`), `lodMin`, `lodMax`,
  `compare` (`"less"`, `"less-equal"`, ...) and `anisotropy`. `g.sampler(map)` makes the GPU one from the same map.
- Texel decoding is exact and follows the format: unorm8 is `n / 255` rounded to f32, snorm8 is `max(n / 127, -1)`,
  sRGB formats decode as WebGPU's sRGB-to-linear curve (a table of the 256 exact values), float16 widens exactly.
  `store` encodes the same way (round to nearest even).

### How close the CPU and the GPU are

- **`load`, `size`, `levels`, `store`:** exact.
- **Nearest sampling:** exact, except where `uv` falls within 2^-8 of a texel's edge. WebGPU lets the GPU snap
  coordinates to 8 bits of sub-texel precision, so a coordinate right on an edge can pick either texel.
- **Linear sampling and `gather`:** within 2^-8 of the texel range per channel (2/255 for 8-bit formats, the GPU's
  interpolation weights having 8 bits).
- **Mip selection (`sample`, `sampleBias`):** the CPU computes the level from the derivatives of its quad of 4
  pixels, as the GPU does, as `log2` of the longer of the steps across and down (in texels). Where the footprint is
  even (a plane in perspective, its texture laid on it), the GPU's level is within 1/16 of the CPU's, so a test of a
  mipmapped texture compares within the tolerance between the two levels. Where it is skewed (the step across and the
  step down far from square), GPUs measure the footprint their own ways, and may choose a level up to half a level
  away. A gpu fn called on the CPU one pixel at a
  time has no quad: `sample` there uses level 0 and says so in its docs.
- **Compare sampling:** exact with a nearest sampler; within 2^-8 with a linear one (the GPU's PCF weights).
- **Anisotropic filtering:** not checked. The CPU samples as the same sampler would without anisotropy.

Parity tests on images report how many pixels differ and by how much, not a pass or fail on one epsilon alone.

## In std/gpu

- `g.texture(image | {width, height, format, levels, usage})` with `write(data, level)` and `read()`.
- `g.sampler(map)` as above.
- `g.group({albedo: tex, smooth: sampler, ...})`: textures and samplers bind as buffers do now. The layout entry
  (sample type, view dimension, multisampled, storage access and format) comes from the group type, so a group still
  serves every pipeline that takes it.
- Render to texture: `g.frame(rgb, {target: tex})`, or `targets: [a, b]` for a fragment fn that returns a struct of
  colors (its fields in order), and `depth: tex` for a depth texture. A texture can be a target in one pass and
  sampled in the next.

## Later

- Multisampled textures (`texture2dMs`) and `loadSample` come with multisampled targets.
