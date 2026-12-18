#pragma once

// Selection outlines - the pass that traces a silhouette around what is selected.
//
// PART OF ONE MSL TRANSLATION UNIT. `Renderer` concatenates these in a fixed order and hands the
// result to `newLibrary` - Metal compiles the shaders from source at runtime (ADR-002), so there
// is one library and the pieces are strings. **The order is not cosmetic**: a helper defined in
// `Common` is called by every file after it, and MSL has no forward declarations here.
//
// SPLIT OUT OF `Renderer.mm` for PLAN2.md §7 P7.3, which asks for the file to become
// `MapRenderer`, `UnitRenderer`, `FxRenderer` and `UiRenderer` - Recoil's own split
// (`CBaseGroundDrawer`, `CUnitDrawer`, `CProjectileDrawer`, `CMiniMap`). The shaders are the
// half of that split with no risk attached: they are string data, and concatenating them in the
// same order produces the same library byte for byte. 1,291 of `Renderer.mm`'s 4,267 lines were
// this one literal.

namespace rm::shaders {

inline constexpr const char* kOutline = R"MSL(
// --- Selection outlines ------------------------------------------------------
// A shell around a selected unit, drawn from the same geometry pushed out along its
// own normals. What the rings cannot do: at a low camera angle a crowd's rings hide
// behind the units standing on them, which is the one thing removing the white tint
// genuinely lost (ADR-021).
//
// An inverted hull rather than a stencil or an id buffer, because both of those
// would change the shape of the frame — a stencil means a depth-stencil format on
// every pipeline and the depth texture, an id buffer means another attachment — and
// this needs neither. Front faces are culled so what shows is the shell's far side,
// which survives only where it sticks out past the unit.
//
// The width is applied in CLIP space, not world space: offsetting by a fixed number
// of elmos gives an outline that is bold on a near unit and invisible on a far one,
// where a selection cue wants to be the same weight wherever it is.

vertex float4 outlineVertex(uint vid [[vertex_id]],
                            uint iid [[instance_id]],
                            const device UnitVertexIn* vertices [[buffer(0)]],
                            constant Uniforms& u [[buffer(1)]],
                            const device UnitInstanceIn* instances [[buffer(2)]],
                            const device BoneTransformIn* bones [[buffer(3)]],
                            constant PoseUniforms& p [[buffer(4)]],
                            const device uint* selected [[buffer(5)]]) {
    const uint source = selected[iid];
    const UnitInstanceIn inst = instances[source];
    float scroll;
    const UnitVertexIn v = groundVertex(vertices[vid], vid, inst, bones, p, scroll);

    float3 local;
    const BoneTransformIn bone = unitBone(bones, instances, source, v, inst, p, local);
    const float4 boneRotation = float4(bone.rotation);
    const float3 world = unitOrient(local, inst) * inst.scale + float3(inst.position);
    const float3 worldNormal =
        unitOrient(applyBuilderAimNormal(rotateBy(boneRotation, float3(v.normal)), bone, inst, p),
                   inst);

    float4 clip = u.viewProjection * float4(world, 1.0);

    // The normal in clip space, as a direction: w = 0 drops the translation, which is
    // what makes this a direction rather than a point a few elmos away.
    const float3 clipNormal = (u.viewProjection * float4(worldNormal, 0.0)).xyz;
    const float2 screenNormal =
        length(clipNormal.xy) > 1e-6 ? normalize(clipNormal.xy) : float2(0.0);

    // Multiplying by w undoes the perspective divide that is about to happen, so the
    // offset lands as the same number of pixels at any depth. Two over the viewport
    // height converts pixels to normalised device coordinates.
    const float widthNdc = 2.0 * kOutlinePixels / max(u.viewportSize.y, 1.0);
    clip.xy += screenNormal * widthNdc * clip.w;
    return clip;
}

fragment float4 outlineFragment(constant Uniforms& u [[buffer(1)]]) {
    // The same green the rings use, so the two cues read as one thing said twice
    // rather than as two states.
    return float4(kOutlineColour, 1.0);
}

// A PROP's shadow, which needs a fragment shader where the others do not.
//
// The passes above write depth and nothing else, and Metal is happy to rasterise
// with no fragment function at all. A prop cannot: its shape is cut out of its quads
// by the albedo's alpha, so a depth-only pass records the untrimmed quad and a tree
// casts the shadow of the card its leaves are painted on — a scatter of hard
// rectangles, visibly worse than no tree shadow.
//
// The cost of a `discard` is losing early-depth rejection, and it is confined to
// this pipeline: the terrain and the units keep theirs, because that behaviour is a
// property of the pipeline rather than of the pass.
struct PropShadowOut {
    float4 position [[position]];
    float2 uv;
};

vertex PropShadowOut propShadowVertex(uint vid [[vertex_id]],
                                      uint iid [[instance_id]],
                                      const device UnitVertexIn* vertices [[buffer(0)]],
                                      constant Uniforms& u [[buffer(1)]],
                                      const device UnitInstanceIn* instances [[buffer(2)]],
                                      const device BoneTransformIn* bones [[buffer(3)]],
                                      constant PoseUniforms& p [[buffer(4)]]) {
    const UnitVertexIn v = vertices[vid];
    const UnitInstanceIn inst = instances[iid];

    const BoneTransformIn bone = bones[v.boneIndex];  // props never animate
    const float3 local =
        rotateBy(float4(bone.rotation), float3(v.position)) + float3(bone.translation);
    const float3 world = unitOrient(local, inst) * inst.scale + float3(inst.position);

    PropShadowOut out;
    out.position = u.lightViewProjection * float4(world, 1.0);
    // The same V flip the visible pass applies, and it has to match: a shadow cut
    // from the mirror image of a leaf is a different leaf.
    out.uv = float2(v.uv.x, 1.0 - v.uv.y);
    return out;
}

// Returns nothing — the depth attachment is still the whole output. All this exists
// to do is refuse the fragments the leaf is not made of.
fragment void propShadowFragment(PropShadowOut in [[stage_in]],
                                 texture2d<float> diffuse [[texture(0)]],
                                 sampler texSampler [[sampler(0)]]) {
    if (diffuse.sample(texSampler, in.uv).a < 0.5) {
        discard_fragment();
    }
}

// Ported from Recoil's own model shader (ModelFragProgGL4.glsl:92-131), which is
// the authority on what the two textures mean:
//
//   tex1  rgb = albedo, a = TEAM COLOUR MASK  (1 = fully team-coloured)
//   tex2  r = self-illumination, g = reflectivity/specular strength,
//         a = a one-bit alpha mask, b unused by the forward path
//
// Without tex2 a model is flat-lit and never shines — which is why every BAR
// unit looked like painted cardboard until this landed.
// The build ghost: a model drawn as the interface's own light rather than as metal.
//
// No textures and no shading model, deliberately — the ghost answers "what would stand
// here", and identity lives in the SILHOUETTE, not in paint. A flat tint would render the
// model as one shapeless slab, so the surface normal contributes just enough modulation
// that a roof reads over a wall; the fraction is small because the moment the interior
// competes with the outline, the ghost starts reading as a built thing.
//
// The tint is the whole vocabulary: the placeable cyan or the blocked red, the same two
// colours the ground ring has always spoken.
fragment float4 unitGhostFragment(UnitOut in [[stage_in]],
                                  constant float4& tint [[buffer(1)]]) {
    const float shape = 0.55 + 0.45 * saturate(in.normal.y * 0.5 + 0.5);
    return float4(tint.rgb * shape, tint.a);
}

// A BUILDING UNDER CONSTRUCTION, materialising the way its faction's engineers work.
//
// WHY THIS EXISTS AT ALL. Nothing stood at a build site until the work finished: a
// `Construction` (`core/sim/Economy.hpp`) is a row in the economy and nothing else, so
// placing a silhouette produced a mass drain, a console line, and an empty patch of ground
// for the next twenty seconds. The player's own report was "when clicking silhouette on
// ground I don't see command was building it", and they were right — there was nothing to see.
//
// THE FOUR EFFECTS are Supreme Commander's own, transcribed rather than invented. The game
// implements them in Lua per faction (`DefaultBuildBehaviors`), and what they have in common
// is a REVEAL FRACTION driven by build progress; what differs is the shape of the reveal and
// the colour of the energy doing it. That is exactly the split here: one uniform block, one
// pipeline, four branches.
//
//   UEF       a horizontal plane sweeps up the model, steel-blue, with a bright scan line at
//             the cut and a wireframe scaffold implied by the seam brightening on edges.
//   Cybran    no plane at all: a hashed dissolve reveals the model in scattered flecks, so it
//             assembles as a swarm rather than a casting. Red on near-black.
//   Aeon      the model rises out of a glowing pad and the UNBUILT part is still drawn, as
//             translucent green light rather than nothing — the shape is promised before it
//             is delivered.
//   Seraphim  a radial sweep in gold: the reveal runs around the model rather than up it,
//             which is what its contracting rings read as.
struct BuildUniforms {
    float4 tint;       // the faction's energy colour
    float progress;    // 0..1, from the construction's own remaining build time
    float baseY;       // world Y of the site: where the reveal starts
    float height;      // how tall the model is, in elmos
    float seconds;     // an animation clock, for the parts that shimmer
    float centreX;     // the site in world elmos — Seraphim's sweep turns about it
    float centreZ;
    uint style;        // 0 UEF, 1 Aeon, 2 Cybran, 3 Seraphim
    uint pad0;
};

/// A cheap stable hash of a world position, for Cybran's dissolve. Deterministic in space so
/// the pattern sticks to the MODEL rather than crawling as the camera moves — a dissolve that
/// swims is a screen-space effect wearing a world-space costume.
static float buildHash(float3 p) {
    return fract(sin(dot(floor(p * 1.7), float3(12.9898, 78.233, 37.719))) * 43758.5453);
}

fragment float4 unitBuildFragment(UnitOut in [[stage_in]],
                                  constant Uniforms& u [[buffer(1)]],
                                  constant BuildUniforms& b [[buffer(5)]],
                                  depth2d<float> shadowMap [[texture(13)]],
                                  sampler shadowSampler [[sampler(2)]]) {
    // How far up this fragment sits within the model's own height, 0 at the ground and 1 at
    // the roof. Guarded because a model with no stated height would divide by zero and take
    // the whole building with it.
    const float span = max(b.height, 0.001);
    const float up = saturate((in.world.y - b.baseY) / span);

    // THE MAP'S OWN LIGHT, same as the finished building will wear — a construction is a
    // real object standing on real ground, so it sits in the map's sun and casts into the
    // map's shade like everything around it. This used to be a fake hemisphere term from
    // the normal's Y (the ghost's shading), which is why a site glowed evenly at dusk and
    // sat flat grey at noon: it was lit by nothing in the scene. The energy layers below
    // — the working edge, the pulse, Aeon's promise — ride on top of the lit metal, since
    // they ARE light and answer to no sun.
    const float3 N = normalize(in.normal);
    const float rawNdotL = saturate(dot(N, u.sunDirection));
    const float sunlight = sunlightAt(in.world, rawNdotL, u, shadowMap, shadowSampler);
    float3 light = u.sunColour * (rawNdotL * sunlight) + u.sunAmbience;
    light = u.lightingMultiplier * light + u.shadowFill * (1.0 - light);

    float revealed = 0.0;   // 1 where the structure exists, 0 where it does not yet
    float edge = 0.0;       // 1 at the working face, where the energy is going in

    if (b.style == 2u) {
        // CYBRAN: a hashed threshold. Every fragment gets its own cut-off, so the model comes
        // in as flecks that thicken rather than as a rising slab. The hash is biased by height
        // so it still fills bottom-up on average — a swarm builds a foundation first too.
        const float threshold = buildHash(in.world) * 0.75 + up * 0.25;
        revealed = threshold < b.progress ? 1.0 : 0.0;
        // A NARROW hot band, and narrower than the others on purpose: a uniform hash puts a
        // great many fragments just under the threshold at once, so a band the width of UEF's
        // turns the whole site white instead of picking out its working edge.
        edge = 1.0 - saturate((b.progress - threshold) * 60.0);
    } else if (b.style == 3u) {
        // SERAPHIM: the sweep runs AROUND the site rather than up it — a rotating wedge
        // closing on itself, which is what its contracting rings read as.
        //
        // ABOUT THE SITE'S OWN AXIS, from world position. Taking the angle from the surface
        // NORMAL instead was the first attempt and it is a different effect entirely: every
        // flat face shares one normal, so a building arrived as whole facets popping in rather
        // than as anything sweeping.
        const float angle = atan2(in.world.z - b.centreZ, in.world.x - b.centreX)
                          / (2.0 * 3.14159265) + 0.5;
        const float threshold = angle * 0.7 + up * 0.3;
        revealed = threshold < b.progress ? 1.0 : 0.0;
        edge = 1.0 - saturate((b.progress - threshold) * 25.0);
    } else {
        // UEF AND AEON: a plane sweeping up the model. The difference is what happens ABOVE
        // it, handled below — UEF discards, Aeon glows.
        revealed = up < b.progress ? 1.0 : 0.0;
        edge = 1.0 - saturate((b.progress - up) * 30.0);
    }

    if (revealed < 0.5) {
        // AEON PROMISES THE SHAPE, the other three do not. Drawing the unbuilt part as
        // translucent light is the one place the four genuinely differ in what is on screen
        // rather than in how it arrives.
        if (b.style == 1u) {
            const float shimmer = 0.35 + 0.15 * sin(b.seconds * 3.0 + in.world.y * 0.25);
            return float4(b.tint.rgb * shimmer, 0.22);
        }
        discard_fragment();
    }

    // The working face, blown out toward white — this is the energy going in, and it is the
    // one part of the effect that reads from across the map.
    const float3 metal = float3(0.42, 0.44, 0.47) * light;
    const float3 built = mix(metal, b.tint.rgb, 0.35);
    const float3 hot = mix(built, float3(1.0), saturate(edge) * 0.85);

    // A faint pulse over the whole thing while it is unfinished, so a site that is PAUSED for
    // want of mass still reads as a site rather than as a finished building of the wrong
    // colour. It stops at completion because `progress` reaches one and the term vanishes.
    const float pulse = 1.0 + 0.06 * sin(b.seconds * 6.0) * (1.0 - b.progress);
    return float4(hot * pulse, 1.0);
}

static float3 derivativeMappedNormal(float3 geometricNormal, float3 world, float2 uv,
                                     float2 packed) {
    const float z = sqrt(saturate(1.0 - dot(packed, packed)));
    const float3 tangentNormal = float3(packed, z);
    float3 shadingNormal = normalize(geometricNormal);

    const float3 dpdx = dfdx(world);
    const float3 dpdy = dfdy(world);
    const float2 dudx = dfdx(uv);
    const float2 dudy = dfdy(uv);
    const float determinant = dudx.x * dudy.y - dudy.x * dudx.y;
    if (abs(determinant) > 1e-12) {
        const float3 tangent = normalize((dpdx * dudy.y - dpdy * dudx.y) / determinant);
        const float3 T = normalize(tangent - shadingNormal * dot(shadingNormal, tangent));
        const float3 B = cross(shadingNormal, T);
        shadingNormal = normalize(T * tangentNormal.x + B * tangentNormal.y
                                  + shadingNormal * tangentNormal.z);
    }
    return shadingNormal;
}

// Wrap after interpolation, not per vertex: the belt runs across the entire
// atlas width. Keep the unwrapped gradients at the seam for mip selection.
static float4 unitTexel(texture2d<float> tex, sampler texSampler, float2 uv, float scroll) {
    if (scroll == 0.0) return tex.sample(texSampler, uv);
    return tex.sample(texSampler, float2(fract(uv.x + scroll), uv.y),
                      gradient2d(dfdx(uv), dfdy(uv)));
}

fragment float4 unitFragment(UnitOut in [[stage_in]],
                             constant Uniforms& u [[buffer(1)]],
                             texture2d<float> diffuse [[texture(0)]],
                             texture2d<float> shading [[texture(1)]],
                             texture2d<float> normals [[texture(2)]],
                             texturecube<float> environment [[texture(3)]],
                             texture2d<float> unitLut [[texture(4)]],
                             depth2d<float> shadowMap [[texture(13)]],
                             sampler texSampler [[sampler(0)]],
                             sampler shadowSampler [[sampler(2)]]) {
    if (in.world.y < u.clipBelowY) {
        discard_fragment();
    }

    // Without a diffuse the model shades flat grey with no team colour, since
    // the mask lives in that texture's alpha and there is nothing to read.
    float4 tex1 = float4(0.62, 0.62, 0.60, 0.0);
    if (u.hasTexture > 0.5) {
        tex1 = unitTexel(diffuse, texSampler, in.uv, in.treadOffset);
    }

    // Neutral shading texture: no self-illumination, no reflectivity, and no
    // team colour. The alpha matters more than it looks — under Supreme
    // Commander's layout it IS the team mask (ADR-012), so a model whose
    // `_SpecTeam` is missing would be painted ENTIRELY in its team's colour if
    // this defaulted to 1, losing its albedo completely. Recoil reads its mask
    // from tex1 and is unaffected either way.
    float4 tex2 = float4(0.0, 0.0, 0.0, 0.0);
    if (u.hasTexture2 > 0.5) {
        tex2 = unitTexel(shading, texSampler, in.uv, in.treadOffset);
    }

    // A PROP's normal map, when it has one. The shading slot carries it rather than
    // a unit's channel set — a prop blueprint never names one of those — so
    // hasTexture2 means "there is a normal map here" on this path and "there is a
    // shading texture here" on the unit path, which is why alphaIsOpacity gates it.
    //
    // TWO CHANNELS, and this is the measured part. All 221 prop normal maps in the
    // shipped content are BC3 with red, green and blue equal: one axis replicated
    // across the colour channels, a second in alpha, and the third reconstructed
    // from them. BC3's alpha block is a better encoder than its RGB565 colour block,
    // so an axis kept there survives compression. Read as a stratum map — z in blue
    // (ADR-020) — a prop would be lit from a direction nobody chose.
    //
    // The BASIS comes from screen-space derivatives rather than per-vertex tangent
    // and binormal vectors. Unit normals reuse the same frame below; only their second
    // UV pair is retained, keeping ModelVertex at 44 bytes rather than 68.
    float3 shadingNormal = normalize(in.normal);
    if (u.alphaIsOpacity > 0.5 && u.hasTexture2 > 0.5) {
        const float2 packed = float2(tex2.a, tex2.g) * 2.0 - 1.0;
        shadingNormal = derivativeMappedNormal(in.normal, in.world, in.uv, packed);
    } else if (u.supremeCommanderShading > 0.5 && u.hasUnitNormals > 0.5) {
        // Retail mesh.fx:594 says `.gaa`: X is GREEN, Y is ALPHA, then Z is
        // reconstructed. The former float2(a,g) reading reversed those authored axes.
        const float4 normalSample = unitTexel(normals, texSampler, in.uv2, in.treadOffset);
        const float2 packed = normalSample.ga * 2.0 - 1.0;
        shadingNormal = derivativeMappedNormal(in.normal, in.world, in.uv2, packed);
    }

    // A PROP's alpha is opacity, not a mask. Trees and bushes are quads with the
    // shape of a leaf cut out of them, so the cutout has to happen before
    // anything else reads that channel — and it is a `discard` rather than a
    // blend because these are scenery drawn in arbitrary order, and alpha
    // blending without sorting puts a near frond behind a far one. A cutout is
    // order-independent, which is what makes 4000 trees a single instanced draw.
    //
    // Threshold rather than 0: the fringe of a DXT-compressed alpha channel is
    // noisy, and keeping everything above zero leaves a halo of interpolated
    // background around every leaf.
    if (u.alphaIsOpacity > 0.5 && tex1.a < 0.5) {
        discard_fragment();
    }

    // Where the team-colour mask lives, and what the shading texture's channels
    // mean, differ between the two content families — see Family in Model.hpp.
    // Each branch below is a port of that family's OWN shader, so neither is
    // inferred from what the data looks like. A prop is a third case: its alpha
    // was just spent on the cutout, so it has no mask at all and keeps its own
    // colours.
    const bool supCom = u.supremeCommanderShading > 0.5;
    const float teamMask =
        u.alphaIsOpacity > 0.5 ? 0.0 : (supCom ? tex2.a : tex1.a);

    const float3 albedo = mix(tex1.rgb, in.teamColour.rgb, teamMask);
    // Flash light illuminates the paint. Adding it to the finished pixel bleaches
    // every panel alike, especially where several shield sparks coincide.
    const float3 blast = blastLightAt(in.world, u);

    const float3 N = shadingNormal;
    const float3 L = u.sunDirection;
    const float3 V = normalize(u.cameraPosition - in.world);

    const float rawNdotL = saturate(dot(N, L));
    const float sun = sunlightAt(in.world, rawNdotL, u, shadowMap, shadowSampler);
    const float NdotL = rawNdotL * sun;

    // THE MAP'S OWN LIGHT — the same two lines the terrain shader ends with,
    // because they are the same two lines in the game: `mesh.fx`'s ComputeLight
    // (mesh.fx:565-578) is `terrain.fx:2279-2280` with the variables renamed.
    // The engine feeds one lighting block to ground and models alike, and its
    // own comment says why: "This way all dark areas match (very cool.)" — a
    // shadowed hull and the shadowed ground it stands on converge on the same
    // fill colour, and a map's LightingMultiplier scales both or neither.
    //
    // Until now this shader held Recoil's mapinfo.lua defaults (0.4 ambient,
    // 0.7 diffuse) while the terrain read the `.scmap` block, which is exactly
    // why units sat dark on any map whose authored light was not the default.
    // On an SMF map nothing changes: Environment's defaults land within 1% of
    // the constants they replace, in sun and in shade both.
    float3 light = u.sunColour * NdotL + u.sunAmbience;
    light = u.lightingMultiplier * light + u.shadowFill * (1.0 - light);

    if (supCom) {
        // Supreme Commander, from `effects/mesh.fx`'s NormalMappedPS
        // (mesh.fx:2184-2201). `_SpecTeam` carries four independent things:
        //
        //   .r  multiplies the environment reflection
        //   .g  scales an ADDITIVE Phong highlight
        //   .b  emissive, scaled by glowMultiplier
        //   .a  the team-colour mask (already applied above)
        //
        // Emissive and reflection join the light sum and are therefore tinted
        // by the albedo; only the highlight is added on top. Getting that
        // grouping wrong makes glowing panels wash out to white instead of
        // burning in their own colour.
        //
        // Classic Phong, not Blinn: the engine reflects the sun about the
        // normal and dots against the view. Note it writes
        // `dot(reflect(sunDirection, N), -viewDirection)`, which is the same
        // value as reflecting the incident direction and dotting the direction
        // to the camera — the two negations cancel.
        //
        // The faction selector: the team colour's alpha is NOT transparency —
        // both engines multiply it into the alpha mask (TeamColours.hpp), so
        // it stays 1 on every authored instance. Retail picks the faction
        // shader per blueprint (`ShaderName`); here one fragment reads
        // per-instance channels the host fills from the blueprint faction and
        // wreck state. 0 = base, 1 = Aeon, 2 = Seraphim, 3 = wreckage.
        // Stamped host-side as `1 + v/255` (UnitRenderer.mm): the tint rgb is
        // byte-identical to 1.0, and subtracting 255 recovers 0..3 here.
        const float variant = in.teamColour.a * 255.0 - 255.0;
        const float phongAmountBase = saturate(dot(reflect(-L, N), V));
        if (variant > 0.5 && variant < 1.5) {
            // AEON, from `effects/mesh.fx`'s AeonPS (mesh.fx:2567-2598).
            // TWO differences from NormalMappedPS and nothing else: the
            // highlight is `AeonPhongCoeff * pow(amount, 3)` (mesh.fx:2584) —
            // a tighter lobe in a bluer colour — and the whole light sum is
            // scaled by 0.6 (mesh.fx:2589), which dims Aeon hulls against the
            // same sun. Reflection stays `spec.r * env` WITHOUT the base
            // shader's ×2 (mesh.fx:2585): the dimmer light and the un-doubled
            // reflection are what make Aeon read duskier.
            const float3 aeonAdditive =
                kAeonPhongCoeff * pow(phongAmountBase, 3.0) * tex2.g;
            const float3 aeonMultiplicative =
                environment.sample(texSampler, reflect(-V, N)).rgb * tex2.r;
            const float emissive = kSupComGlowMultiplier * tex2.b;
            float3 aeonLight = u.sunColour * NdotL + u.sunAmbience;
            aeonLight =
                kAeonLightScale * u.lightingMultiplier * aeonLight
                + u.shadowFill * (1.0 - aeonLight);
            return float4(albedo * (emissive + aeonLight + aeonMultiplicative + blast)
                              + aeonAdditive, tex2.b + 0.01);
        }
        if (variant > 1.5 && variant < 2.5) {
            // SERAPHIM, from `effects/mesh.fx`'s UnitFalloffPS (mesh.fx:2649-2684).
            // QUIRK Q2 REPRODUCED: retail forces `shadow = 0` (mesh.fx:2674,
            // the ComputeShadow call commented out), so Seraphim hulls sit in
            // FULL shadow — `light = sunAmbient + (1-sunAmbient)*shadowFill` —
            // whatever the shadow map says. Flagged, not fixed: matching
            // retail's look means matching its darkness here.
            // The view ramp is retail's own texture when bound: `fallOff =
            // tex2D(falloffSampler, float2(NdotV, material.x))` (mesh.fx:2662-2663)
            // where `NdotV = pow(1-dot(view, N), 0.6)` and the row is the
            // per-blueprint `LookupName` (`Falloff_seraphim_lookup.dds`,
            // XSL0101_unit.bp Display.Mesh.LODs). Unbound (`hasUnitLut == 0`)
            // the procedural stand-in below answers: `fallOff.rgb` becomes a
            // grazing sheen `pow(1-NdotV, 2)` tinted by the diffuse alpha, and
            // `fallOff.a` gates the environment the same way the LUT's alpha
            // does (mesh.fx:2671). The V coordinate retail feeds is the
            // per-vertex `colorLookup` (UnitFalloffVS); the .scm carries no such
            // channel, so v = 0.5 reads the ramp's middle row. The highlight keeps
            // retail's own warm coeff and pow9 (mesh.fx:2668).
            const float seraFacing = saturate(dot(normalize(V), N));
            const float seraNdotV = pow(1.0 - seraFacing, 0.6);
            const float3 seraProcedural =
                pow(1.0 - seraFacing, 2.0) * tex1.a;
            const float4 seraFalloff = u.hasUnitLut > 0.5
                ? unitLut.sample(texSampler, float2(seraNdotV, 0.5))
                : float4(seraProcedural, saturate(seraNdotV));
            const float3 seraSheen = seraFalloff.rgb;
            const float seraGate = seraFalloff.a;
            const float seraAmount = saturate(dot(reflect(L, N), V));
            const float3 seraAdditive =
                float3(0.5, 0.6, 0.7) * pow(seraAmount, 9.0) * tex2.g;
            const float3 seraEnv =
                environment.sample(texSampler, reflect(-V, N)).rgb * tex2.r
                * seraGate;
            const float seraShadow = 0.0;
            float3 seraLight =
                u.sunColour * saturate(dot(N, L)) * seraShadow + u.sunAmbience;
            seraLight = seraLight + (1.0 - seraLight) * u.shadowFill;
            const float3 seraColour = tex1.rgb * (seraLight + blast) + seraEnv + seraAdditive
                + seraSheen;
            return float4(seraColour, tex2.b + 0.01);
        }
        if (variant > 2.5 && variant < 3.5) {
            // WRECKAGE, from `effects/mesh.fx`'s WreckagePS (mesh.fx:2334-2357).
            // SHADOWLESS BY DESIGN: `ComputeLight(dot, 1)` (mesh.fx:2349) —
            // retail's own comment says the crunch "makes for bad artifacts"
            // under shadows (mesh.fx:2348), so a wreck is lit as if unshadowed
            // even mid-map. The specular UV is jittered by the wreck's age
            // (`frac(0.01 * depth.y)`, mesh.fx:2344-2345) and read at 5.15x
            // (mesh.fx:2346); below `spec.g < 0.22` the colour is crushed by
            // `(albedo + spec.r + spec.a) * spec.b * 2.5` (mesh.fx:2351-2352),
            // above by `spec.b * 2` (mesh.fx:2354). Alpha is flat
            // `glowMinimum` (mesh.fx:2356) — wrecks never bloom.
            // The VERTEX crunch (mesh.fx:1176-1182: `sin(14.5…)/cos(10.8…)/
            // sin(20.5…)` over a 0.15-scaled normal) stays CPU-side work the
            // batch's bones would have to carry; the fragment crunch above is
            // what reads on screen, so it lands first.
            const float wreckJitter = fract(0.01 * in.teamColour.g * 255.0);
            const float2 wreckUv = float2(in.uv.x + wreckJitter, in.uv.y - wreckJitter);
            const float4 wreckSpec = shading.sample(texSampler, wreckUv * 5.15);
            float3 wreckLight = u.sunColour * rawNdotL + u.sunAmbience;
            wreckLight = u.lightingMultiplier * wreckLight
                + (1.0 - wreckLight) * u.shadowFill;
            float3 wreckColour = tex1.rgb * wreckLight;
            if (wreckSpec.g < 0.22) {
                wreckColour *= (tex1.a + wreckSpec.r + wreckSpec.a) * wreckSpec.b * 2.5;
            } else {
                wreckColour *= wreckSpec.b * 2.0;
            }
            return float4(wreckColour, 0.01);
        }
        if (variant > 3.5 && variant < 4.5) {
            // METAL, from `effects/mesh.fx`'s NormalMappedMetalPS (mesh.fx:2534-2562).
            // Same skeleton as the base shader with one substitution: the ADDITIVE
            // Phong lobe is the aniso LUT, not a pow — `anisoLookup =
            // float2(dot(reflect(sun, N), -view), dotLightNormal)` (mesh.fx:2546),
            // `anisoAmount = tex2D(anisotropicSampler, anisoLookup)` (mesh.fx:2547),
            // `phongAdditive = anisoAmount * spec.g + (0.5 * spec.r * env, 0)`
            // (mesh.fx:2551). Unbound the lobe falls back to the base pow2 term,
            // so a Metal without its LUT still highlights. Note the reflection is
            // NOT doubled here (mesh.fx:2551 `0.5 *` vs base `2 *`), and the light
            // is the SHARED ComputeLight the base path already computed above.
            const float metalRefl = saturate(dot(reflect(-L, N), V));
            const float4 metalAniso = u.hasUnitLut > 0.5
                ? unitLut.sample(texSampler, float2(metalRefl, rawNdotL))
                : float4(kSupComPhongCoeff * pow(metalRefl, 2.0), 1.0);
            const float3 metalAdditive = metalAniso.rgb * tex2.g
                + 0.5 * tex2.r
                      * environment.sample(texSampler, reflect(-V, N)).rgb;
            const float metalEmissive = kSupComGlowMultiplier * tex2.b;
            return float4(albedo * (metalEmissive + light + blast) + metalAdditive,
                          tex2.b + 0.01);
        }
        if (variant > 4.5 && variant < 5.5) {
            // INSECT, from `effects/mesh.fx`'s NormalMappedInsectPS (mesh.fx:3041-3071).
            // Metal's twin with two deltas: the additive is ALSO masked by
            // `(1 - spec.a)` (mesh.fx:3059), and the diffuse light is DOUBLED
            // (`2 * sunDiffuse * ...`, mesh.fx:3062). Same LUT coordinates as Metal
            // (mesh.fx:3053-3054), same fallback when unbound.
            const float insectRefl = saturate(dot(reflect(-L, N), V));
            const float4 insectAniso = u.hasUnitLut > 0.5
                ? unitLut.sample(texSampler, float2(insectRefl, rawNdotL))
                : float4(kSupComPhongCoeff * pow(insectRefl, 2.0), 1.0);
            const float3 insectAdditive = (insectAniso.rgb * tex2.g
                + 0.5 * tex2.r
                      * environment.sample(texSampler, reflect(-V, N)).rgb)
                * (1.0 - tex2.a);
            const float insectEmissive = kSupComGlowMultiplier * tex2.b;
            float3 insectLight = u.sunColour * saturate(dot(N, L)) * sun * 2.0
                + u.sunAmbience;
            insectLight = u.lightingMultiplier * insectLight
                + (1.0 - insectLight) * u.shadowFill;
            return float4(albedo * (insectEmissive + insectLight + blast)
                              + insectAdditive, tex2.b + 0.01);
        }
        const float phongAmount = phongAmountBase;
        const float3 phongAdditive = kSupComPhongCoeff * pow(phongAmount, 2.0) * tex2.g;
        const float3 phongMultiplicative =
            2.0 * environment.sample(texSampler, reflect(-V, N)).rgb * tex2.r;
        const float emissive = kSupComGlowMultiplier * tex2.b;
        // Fresnel rim — our addition, not retail's: at grazing incidence the hull
        // picks up the environment, which is what separates an edge from whatever
        // is behind it. The specular channel masks it so matte panels stay matte.
        const float3 rim = kSupComPhongCoeff * tex2.g
                           * pow(1.0 - saturate(dot(N, V)), 3.0) * 0.6;

        return float4(albedo * (emissive + light + phongMultiplicative + blast)
                          + phongAdditive + rim, 1.0);
    }

    // Recoil: tex1.a is the mask; tex2.r is self-illumination and tex2.g is
    // reflectivity (ModelFragProgGL4.glsl:101,129-131).
    const float selfIllum = tex2.r;
    const float shininess = tex2.g;

    const float3 H = normalize(L + V);
    const float HdotN = saturate(dot(N, H));

    // Blinn-Phong at 2.5x the Phong exponent, plus a wide low lobe — the exact
    // expression the engine uses, comment and all.
    float3 specular = kUnitSpecular * min(pow(HdotN, 2.5 * kSpecularExponent)
                                              + 0.3 * pow(HdotN, 2.0 * 3.0),
                                          1.0);
    specular *= shininess * 4.0;
    // Fresnel rim on the same mask: the reflectivity channel decides how much
    // sky an edge catches, so matte surfaces do not glow.
    specular += kUnitSpecular * shininess * pow(1.0 - saturate(dot(N, V)), 3.0) * 0.5;
    light = mix(light, kRecoilEnvironment, shininess);  // Recoil's flat sky
    light += float3(selfIllum);                   // self-illum
    return float4(albedo * (light + blast) + specular, 1.0);
}

// Spherical energy shields. A camera-facing quad bounds the tangent cone;
// ray/sphere intersection supplies the true surface depth, even at the rim.
// Geometry: PBRT v4 §6.2.2 (spheres). All distances are world elmos.
struct ShieldIn {
    packed_float3 centre;
    float radius;
    float strength;
    packed_float4 waves[2];
    float deployment;
};
struct ShieldOut {
    float4 position [[position]];
    float3 ray;
    float3 centre [[flat]];
    float radius [[flat]];
    float strength [[flat]];
    float4 recent [[flat]];
    float4 earlier [[flat]];
    float deployment [[flat]];
};

vertex ShieldOut shieldVertex(uint vid [[vertex_id]], uint iid [[instance_id]],
                              constant ShieldIn* shields [[buffer(0)]],
                              constant Uniforms& u [[buffer(1)]]) {
    const ShieldIn shield = shields[iid];
    ShieldOut out;
    out.centre = float3(shield.centre) - u.cameraPosition;
    out.radius = shield.radius;
    out.strength = saturate(shield.strength);
    out.recent = float4(shield.waves[0]);
    out.earlier = float4(shield.waves[1]);
    out.deployment = shield.deployment;
    const float2 corner = float2(vid & 1u, vid >> 1u) * 2.0 - 1.0;
    const float d2 = dot(out.centre, out.centre);
    const float r2 = shield.radius * shield.radius;
    if (d2 <= r2) {
        // Inside a shield there is no tangent; intersect the far surface.
        out.position = float4(corner, 0, 1);
        const float4 world = u.inverseViewProjection * float4(corner, 0.5, 1);
        out.ray = world.xyz / world.w - u.cameraPosition;
    } else {
        const float3 forward = normalize(out.centre);
        // Keep the basis well conditioned for a directly overhead camera.
        const float3 up = abs(forward.y) < 0.99 ? float3(0,1,0) : float3(1,0,0);
        const float3 right = normalize(cross(forward, up));
        const float extent = shield.radius * sqrt(d2 / (d2 - r2));
        out.ray = out.centre + extent * (corner.x * right + corner.y * cross(right, forward));
        out.position = u.viewProjection * float4(u.cameraPosition + out.ray, 1);
        out.position.z = 0; // the fragment writes the actual depth
    }
    return out;
}

// Chord distance on a unit sphere, avoiding acos. A ring spreads over
// roughly a quarter turn, thinning and fading before it reaches the back.
static float shieldWave(float3 normal, float4 hit) {
    if (hit.w >= 1) return 0;
    const float d = distance(normal, hit.xyz);
    const float ring = 1.0 - smoothstep(0.01, 0.085, abs(d - 1.4 * hit.w));
    return ring * (1.0 - hit.w);
}

struct ShieldPixel {
    float4 colour [[color(0)]];
    float depth [[depth(any)]];
};
fragment ShieldPixel shieldFragment(ShieldOut in [[stage_in]], constant Uniforms& u [[buffer(1)]]) {
    const float3 ray = normalize(in.ray);
    const float along = dot(in.centre, ray);
    const float3 closest = ray * along - in.centre;
    const float height2 = in.radius * in.radius - dot(closest, closest);
    // One screen pixel of coverage at the limb, independent of zoom.
    const float coverage = saturate(height2 / max(fwidth(height2), 1e-6) + 0.5);
    if (coverage <= 0) discard_fragment();
    const float halfChord = sqrt(max(height2, 0.0));
    const float t = along > halfChord ? along - halfChord : along + halfChord;
    if (t <= 0) discard_fragment();
    const float4 clip = u.viewProjection * float4(u.cameraPosition + ray * t, 1);
    // Schlick (1994), Fresnel approximation. The half chord divided by
    // radius is |N.V| on a sphere. Leave the centre nearly transparent.
    const float grazing = 1.0 - saturate(halfChord / in.radius);
    const float rim = powr(grazing, 5.0);
    // Art direction: cyan glass with a narrow, ice-white luminous rim.
    const float3 colour = mix(float3(0.10, 0.48, 0.88), float3(0.72, 1.4, 1.8), rim);
    // A weak but still protective field keeps a visible outline at one
    // third opacity. Full strength preserves the original rim contrast.
    const float opacity = mix(1.0 / 3.0, 1.0, in.strength);
    const float3 normal = (ray * t - in.centre) / in.radius;
    const float wave = max(shieldWave(normal, in.recent), shieldWave(normal, in.earlier));
    // A contracting field flashes warm. An unpowered field reforming
    // around its generator has a faint rim but no protective glass fill.
    const bool collapsing = in.deployment < 0;
    const float3 shell = collapsing ? float3(1.7, 0.48, 0.14) : colour;
    const float fill = in.deployment >= 1 ? 0.055 : 0.0;
    const float halo = collapsing ? 0.18 : 0.0;
    const float alpha = (fill + 0.63 * rim) * opacity + 0.65 * wave + halo;
    const float4 tint = float4(shell + wave * float3(0.8, 1.0, 1.2),
                               saturate(alpha) * coverage * abs(in.deployment));
    return ShieldPixel{tint, clip.z / clip.w};
}
)MSL";

} // namespace rm::shaders
