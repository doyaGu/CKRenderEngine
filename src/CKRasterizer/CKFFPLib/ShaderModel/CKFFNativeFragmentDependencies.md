# Native fixed-function fragment JIT state dependencies

The runtime key consists of the canonical `CKFFNativeFragmentKey` **and sampler
layout**. `CKFFNativeFragmentDrawKey` extracts the fragment program and switches
from resolved draw inputs; `CKFFCanonicalizeNativeFragmentKey` removes inputs
the selected program cannot observe. A raw draw key may change while its
canonical key remains equal. Vertex program selection and SDL pipeline state
are separate dependencies.

One state can affect several domains. Uniform blocks also contain copies of
specialized state for precompiled shaders. A changed uniform block alone does
not imply that JIT code reads the changed component, or that a shader or PSO
must be rebuilt.

## Fragment specialization key and runtime inputs

| State change | Canonical fragment key | Runtime value or other dependency |
| --- | --- | --- |
| Active color/alpha operation, arguments, CURRENT/TEMP destination | Relevant operation and argument fields | Each stage saturates before its output is used by the next stage |
| Stage constant or texture factor value | Unchanged | Uniform value; only live operands affect pixels |
| Alpha-test enable/function | Relevant enabled comparison | Disabled tests and ALWAYS discard no fragments; their irrelevant function is removed |
| Alpha reference | Unchanged | Uniform reference; alpha is rounded to UNORM8 before comparison |
| Fog enable/pixel mode | Relevant fragment fog fields | Fog bounds, density and color remain uniforms; vertex fog/range fog belong to the vertex path |
| Flat shading or global specular add | Fragment switches | Vertex color generation is still the vertex shader's responsibility |
| Texture binding presence | Switch if the stage's texture is read | Texture contents/handle are resources, not key values |
| Texture kind, sampler ordinal, sampler layout | Relevant resource interface | Layout is an additional runtime cache key field; not all kinds/ordinals are meaningful in every layout |
| Texture matrix value or coordinate source | Sampled cubes distinguish camera-space reflection from other sources | The vertex shader still applies the texture matrix |
| PROJECTED or affine sampling | Switch when the stage samples | Projection division/interpolation behavior changes |
| Bump matrix/luminance scale/offset | Unchanged | Uniform values |
| Bump signed/UNORM encoding | Switch when bump offsets feed a sampled stage | Unused bump encoding is removed |
| LOD bias: zero to nonzero | Switch when the sampling path uses explicit bias | The numeric bias remains a uniform; +0 and -0 share a key |
| LOD bias: one nonzero value to another | Unchanged | Uniform and sampler descriptor update; crossing sign without crossing zero needs no new shader |
| Native filter, wrap/clamp, anisotropy limit | Unchanged while the sampling path is unchanged | Sampler state; shader-emulated sampling also consumes metadata |
| Cube extent, mip count, filters, minimum mip and anisotropy limit | Unchanged | Resource dimensions and sampler metadata control tap placement, face selection and mip blending at runtime |
| Border color | Unchanged | Shader sampler metadata; not part of SDL's native sampler cache key |
| Border, mirror-once, explicit-gradient, minimum-mip/manual-anisotropy mode | Conditional sampling switches | Canonicalization depends on texture kind and sampling/comparison path; numeric filter/mip/anisotropy values remain runtime data |
| Depth texture comparison | Conditional comparison function/resource count | Hardware comparison uses sampler state; manual comparison specializes the shader's comparison |
| Framebuffer blend, depth test/write, stencil operations/masks, culling | Unchanged for an otherwise unchanged fragment program | Graphics pipeline state; independent from texture-stage STAGEBLEND |
| Target formats, sample count, vertex layout, depth clipping | Separate from fragment key | Graphics pipeline key |
| Stencil reference and scissor rectangle | Unchanged | Dynamic command state, not SDL pipeline key fields |
| Disabled-stage state, unused arguments, disabled alpha/fog parameters | Removed from canonical key | May update an unused shared constant lane; must not change rendered output |

The sampling rules above are conditional, not a promise that every sampler
change requires or avoids specialization. For example, cube sampling removes
mirror-once flags; manual volume anisotropy retains different flags from the
native 2D path. Hardware depth comparison can move a comparison function out of
the shader key into the sampler. The canonicalizer is the executable authority
for these distinctions.

Cube sampling reads the bound resource's base extent and mip count, plus the
sampler's filter metadata at runtime. With one mip and equal isotropic filters,
it keeps the selected face's major direction component and clamps the other
components to the outermost texel centers. This prevents seamless sampling
from mixing neighboring faces without changing the selected mip or filter.
For mixed filters and mip chains the original direction supplies LOD and
projected derivatives. With nearest texel and nearest mip filtering,
the hardware sampler selects the level and texel in a single lookup.
Rounding a separately queried LOD can select a different mip on Metal.
The lookup runs uniformly across the derivative quad. The explicit
path still handles exact face ties, linear magnification, nonzero bias
and minimum mip overrides. With linear magnification the hardware shortcut
also requires at least half a base texel of clearance to every edge.
The computed LOD can be positive while the implicit sampler still magnifies,
particularly when WGSL estimates LOD from the projected derivatives.

The DX8 anisotropic minification and linear magnification combination
can use hardware filtering inside a face when the minimum mip and bias
are zero.

With a mip chain and the material's limit of two samples, the shader
reconstructs the direction at the center of the 2×2 pixel quad from first
derivatives. Both gradients use the center projection when the center
lies inside the current face. A tie or a degenerate center keeps the
pixel's projection. The sample midpoint always stays at the pixel's UV.

For power-of-two mip chains, the Metal single-cube programs also use
the center projection when the quad crosses a face boundary. The first
endpoint of the major axis determines the orientation of the offset.
An X/Y transition between that endpoint and the center exchanges U and V.
The other face pairs keep their axis order. The two diagonals start at
the top left and top right respectively. Other programs and non-power-of-two
cubes keep the pixel projection across a face change.

The longest projected gradient among the two axes and normalized diagonals
determines the tap direction. On the Metal path described above, the
diagonal scale is approximated by 11/16. A four-texel diagonal in an
Apple M5 Pro seam probe moved each tap about 0.97 texel at 2× anisotropy.
Other paths use 1/√2. For a major diameter L and perpendicular
diameter S in texels, the ratio is R = clamp(L / max(S, 1), 1, 2).
Each tap moves (R − 1) / 4 of the major gradient from the midpoint.
At 1.5× this puts each center 3/16 texel away for a one-texel minor axis.
The explicit pair reaches at most a quarter of the major gradient. The
native sampler can place taps farther out, including on Vulkan. SDL_GPU
therefore reserves half the larger of the pixel and quad diameters plus
the coarser mip's bilinear radius before using seamless hardware filtering.
This guard only selects the sampling path. It leaves the explicit tap
positions and the sampler's LOD unchanged. For a power-of-two mip
chain in the Metal single-cube programs, this check uses the reach along
each face axis. It includes the reoriented tap offset and retains the
pixel gradient as a lower bound. Near the edge, a tap that
crosses a face boundary selects its own face before bilinear and mip filtering.
Gradients spanning half a face or more stay on the center face. A much
smaller gradient can also point outside a reflective silhouette. For
camera-space reflections the explicit pair checks the tangent estimate
at the same lane of the eight neighboring derivative quads. The four far
corners of those pixel footprints are `d ± 2.5 dx ± 2.5 dy`. Unit vertex
reflections interpolate inside the unit ball. If an estimate leaves that
ball or the footprint extends beyond the render pass bounds (stored in
the cube sampler's unused border color row), the shader conservatively keeps both
taps on the center face, with the original offsets and mip selection.
This is a footprint heuristic. A non-unit texture transform can change
the decision. Arbitrary supplied cube directions have no such length bound.
Bit 7 of each sampling byte selects the guard only for a live cube reflection.
Other anisotropy limits, a nonzero bias or a minimum mip
override retain the original face-local filter. HLSL and JIT apply face
orientation before taking the texel floor to preserve nearest-filter ties.

D3D12 fragment-only JIT uses a precompiled DXBC companion vertex shader.
It must reproduce the DXIL vertex shader's reflection with a multiply-add,
as the full 3D JIT does. Rounding the product separately can change which
point texel is selected or shift a derivative quad across a mip boundary.

OpenGL uses native filtering for eligible power-of-two mip chains with
edge clamping and seamless cube filtering disabled. The explicit fallback
computes the two sample locations when hardware filtering is unavailable.
On Apple GPUs both an untaken discard and the set of live interpolants
can affect the implicit derivatives of quads spanning two triangles.
Metal and Apple OpenGL use a separate single-cube fragment program when
both alpha testing and edge antialiasing are off. Smooth perspective draws
without fog, specular addition or active specular combiner arguments can
use a compact variant with just diffuse and the stage-zero coordinate.
Both variants share the vertex interface and the 16-slot sampler layout.
Each has its own program cache entry.

Sampler metadata's existing W word stores mip filter in bits 0-3, maximum
anisotropy in bits 4-11, and, for cube resources only, minimum mip in bits
12-16 and the mip count minus one in bits 17-21. Bit 22 selects explicit
Cube taps on WARP for anisotropy limits greater than two, so an eligible
base mip remains available when the native sampler selects a coarser one.
The other resource types retain their previous encoding. Uniform layout and
shader keys are unchanged; these values remain runtime dependencies. This
defines the implemented sampling rule, not bit-exact compatibility with every
legacy driver's anisotropic kernel or cube boundary selection.

## Executable checks

`tests/test_ff_native_fragment_jit.cpp::TestStateDependencies` specifies 22
constant changes independently of the extractor and checks raw and canonical
key results for all three layouts. It covers affine/line/texture thresholds,
LOD signed zeros, zero/nonzero/sign/magnitude transitions, dynamic values,
inactive stage switches, and incomplete constant rows. Existing randomized
canonical-key tests cover ignored arguments and texture/comparison layouts;
the CPU shader reference remains independent of this dependency table.

`tests/TestFFJitReplay.inl` stores expected effects **relative to frame A** beside
each sequence: key (1), uniform/metadata (2), sampler (4), pipeline (8), pixels
(16). Actual effects come from resolved draw values and GPU readback. Revisions,
native handles and allocations are excluded so independent contexts compare
by value. Shared dynamic constant blocks and sampler metadata are observed;
uniform equality is asserted only for cases that specify it.

| Replay | B's required effects |
| --- | --- |
| `alpha-threshold` | Reference change: uniform + pixels; comparison-function change additionally changes key |
| `stage-saturation`, `texture-factor`, `pixel-fog`, `bump-luminance` | Uniform + pixels; same key, sampler and pipeline |
| `filter-border` | Metadata + pixels; same key, native sampler inputs and pipeline |
| `projected-coordinates` | Key + uniform + pixels |
| `native-filter` | Sampler + pixels; same key and pipeline |
| `output-blend`, `depth-function` | Pipeline + pixels; same fragment key |
| `disabled-alpha`, `inactive-stage` | Same key, sampler, pipeline and pixels; unused uniform changes are permitted |
| `nonzero-lod-bias` | Uniform + sampler + pixels; same key and pipeline |
| `zero-lod-bias` | Key + uniform + sampler + pixels |
| `positiont-border`, `positiont-coordinate-index`, `positiont-pixel-fog` | Uniform/metadata + pixels; same key, sampler and pipeline |
| `positiont-projection`, `positiont-affine` | Key + uniform + pixels |
| `3d-vertex-fog`, `3d-texgen-normal`, `3d-texgen-position`, `3d-texgen-reflection`, `3d-texgen-sphere` | Uniform + pixels; same key, sampler and pipeline |

Every sequence restores A exactly. Consecutive equal keys must queue no new
fragment compilation; when pipeline state is equal too, they must queue no
pipeline creation or synchronous pipeline request. Cold and warm runs compare
full images against a separate JIT-disabled context. These cases use ordinary
color textures, a fixed BGRA8 target, single sampling and one vertex stream;
their sampler/pipeline observations do not claim coverage of all depth-texture,
MSAA or vertex-layout combinations. They establish same-engine parity, not an
independent DX8 conformance result.

Ordinary POSITIONT vertex companions use the same canonical fragment key:
active texture stages and affine interpolation determine their specialization.
RHW, viewport, depth bias, expansion, fog, coordinate indices and projection flags
are vertex inputs/uniforms. Projection can still change the paired fragment key
as described above. The fallback format is fixed per context and selects the
position arithmetic; it is not another per-draw cache dimension. User clip-distance
variants have their own generated companions. Comparison-resource keys additionally
compile ordinary/clipped depth-pad POSITIONT companions. They apply the private
padding bit's draw-local texture matrix to XY before projection and trimming,
preserving the original Z/W. Ordinary POSITIONT bindings continue to ignore the
texture matrix. The existing precompiled binding identifies the padded variant;
no padding dimensions or border-depth values are added to the fragment key.
Only comparison keys need the two extra companions (eight instead of six).
Manifest revision 7 already records depth-pad variants and reconstructs their
new generated vertex bindings during prewarm; it stores no compiled bytecode.

Ordinary lit and unlit 3D companions use the same fragment-key specialization for texture
presence and affine interpolation. Matrix values, texgen, normal normalization,
texture transforms, fog, bias and expansion remain vertex uniforms. Eligibility
(light count -1 for unlit, an integer 0..8 for lit, and ordinary or canonical deformation state) is checked per
draw and is a separate program-binding dimension, not part of the fragment key.
Light count, types, colors, positions, attenuation, material sources and values,
normalization, local-viewer and specular-output flags remain uniforms. Zero lights
with lighting enabled still evaluates material emissive and global ambient.
Tween mode and factor stay uniform: position-only, normal-only and combined
streams reuse the ordinary lit/unlit bindings. Finite factors permit extrapolation;
malformed tween masks/factors retain the precompiled path. Matrix blending also
shares these bindings: four palette matrices, 0–3 explicit weights plus the
remaining weight, and sequential or integer-indexed addressing. Palette contents,
count and indexing state stay uniform; vertex layouts still distinguish pipelines.
Missing palettes or noncanonical matrix state retain the precompiled path.
User-clipped draws select the clipped companion of their vertex class. Plane
values and packed plane count remain uniforms, and sparse masks reuse that binding.
Manifest revision 7 preserves unlit, lit and precompiled bindings for the existing
ordinary or clipped 3D variant. The
ordinary/lit/tween/matrix/ordinary regression requires actual generated lit/unlit selections and warm
reuse without new shader or pipeline work. A stored lit flag cannot coexist with
unlit, POSITIONT, depth padding or a precompiled record.

## Cache policy implications

Admission, frequency tracking and replacement should use the canonical key plus
layout. Counting raw draw keys would treat irrelevant-state churn as new
programs. Uniform-only and sampler-only changes must retain shader/PSO reuse.
Pipeline reuse has a separate key and lifetime, and any replacement policy must
keep resources owned by queued draws alive. The current tests provide these
invariants before changing admission or eviction policy.
