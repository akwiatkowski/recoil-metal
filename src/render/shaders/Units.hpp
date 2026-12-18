#pragma once

// Unit and prop shading: team colour, and each content family's own mask convention.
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

inline constexpr const char* kUnits = R"MSL(
// --- Units ------------------------------------------------------------------
// packed_float2 for the UVs, NOT float2: float2's alignment would insert padding
// against the C++ ModelVertex's tightly packed 44 bytes and shear the stream.
struct UnitVertexIn {
    packed_float3 position;
    packed_float3 normal;
    packed_float2 uv;
    packed_float2 uv2;
    uint boneIndex;
};

struct UnitInstanceIn {
    packed_float3 position;
    float rotationY;
    float scale;
    packed_float4 teamColour;
    float animationPhase;   // cycles, added to the batch clock
    float rotationX;        // pitch, radians about +X
    float rotationZ;        // roll, radians about +Z
    float builderYaw;       // authored BuilderArmManipulator yaw, per instance
    float builderPitch;     // authored BuilderArmManipulator pitch, per instance
    float turretYaw;        // sim's MoveState::turretYaw in radians, per instance
    float turretPitch;      // sim's MoveState::turretPitch in radians, per instance
    float turretYaw2;       // dual manipulator's own yaw — MoveState::turretYaw2
    float turretPitch2;     // dual manipulator's own pitch — MoveState::turretPitch2
    float recoil;           // 0 at rest to 1 fully kicked, times recoilDistance
    float recoilTelescope;  // the telescope channel's own scalar, times telescopeDistance
    float wheelTravel;
    float treadOffset;
};

// Everything the vertex shader needs to find one instance's pose inside the
// batch's baked keyframe buffer. Per batch and under 4 KB, so it rides in the
// command buffer via setVertexBytes rather than needing a buffer of its own.
//
// TWO RIGS, because a unit can carry both an arm and a ring: the builder's
// pivots aim bits 0-2 of a bone's flags against inst.builderYaw/Pitch, and the
// turret's own block aims bits 3-5 against inst.turretYaw/Pitch. The dual
// manipulator's trunnion is the last pair — a second pivot rotated by the SAME
// pitch scalar, its axis already sign-fixed at resolve.
struct PoseUniforms {
    uint poseCount;   // 1 when the batch does not animate
    uint boneCount;   // stride, in bones, between consecutive poses
    float duration;   // seconds; 0 when the batch does not animate
    float time;       // the batch clock, in seconds
    uint builderAim;
    float recoilDistance;   // SIGNED rack slide travel, elmos; 0 when the type has no rack
    float telescopeDistance;// SIGNED telescope slide travel, elmos; 0 without a telescope bone
    uint unpackOneshot;     // play once and hold the last frame, for deploy anims
    uint turretAim;
    uint instanceCapacity;
    uint secondaryCount;
    uint walkingTurret;
    float4 yawPivot;    // xyz pivot; w unused
    float4 yawAxis;     // xyz unit axis; w unused
    float4 pitchPivot;  // xyz pivot; w unused
    float4 pitchAxis;   // xyz unit axis; w unused
    float4 turretYawPivot;
    float4 turretYawAxis;
    float4 turretPitchPivot;
    float4 turretPitchAxis;
    float4 turretPitch2Pivot;   // the dual arm's trunnion; unused without one
    float4 turretPitch2Axis;
};

// One bone's contribution: a rotation and a translation, no scale. Matches the
// C++ BoneTransform exactly (32 bytes) — a quaternion rather than a matrix, so
// there is no row/column convention to get backwards between the two languages.
struct BoneTransformIn {
    packed_float4 rotation;     // w, x, y, z
    packed_float3 translation;
    uint builderFlags;
};

static float3 rotateBuilderAxis(float3 vector, float3 axis, float angle) {
    const float c = cos(angle);
    const float s = sin(angle);
    return vector * c + cross(axis, vector) * s + axis * dot(axis, vector) * (1.0 - c);
}

// The aim hierarchy, ONE shared shape for two rigs: pitch subtrees first, then
// each arm's own yaw, then the yaw ring that carries them — applied in the
// reverse of the hierarchy, so every pivot reads model space. The dual arm's
// subtree is disjoint from the primary's, so their order cannot matter.
// Builder flags are bits 0-2, turret bits 3-6 — a bone can hold both families
// and each reads its own instance angles.
static float3 applyBuilderAim(float3 point, BoneTransformIn bone, UnitInstanceIn inst,
                              PoseUniforms p) {
    const uint f = bone.builderFlags;
    if (p.turretAim != 0) {
        if ((f & 32u) != 0u) {
            point = p.turretPitch2Pivot.xyz
                + rotateBuilderAxis(point - p.turretPitch2Pivot.xyz, p.turretPitch2Axis.xyz,
                                    inst.turretPitch2);
        }
        // Bit 64: the dual arm's OWN yaw, about the shared vertical axis at its
        // own trunnion — retail's per-manipulator aim, which is how two splayed
        // barrels both reach the target where one shared angle cannot.
        if ((f & 64u) != 0u) {
            point = p.turretPitch2Pivot.xyz
                + rotateBuilderAxis(point - p.turretPitch2Pivot.xyz, p.turretYawAxis.xyz,
                                    inst.turretYaw2);
        }
        if ((f & 16u) != 0u) {
            point = p.turretPitchPivot.xyz
                + rotateBuilderAxis(point - p.turretPitchPivot.xyz, p.turretPitchAxis.xyz,
                                    inst.turretPitch);
        }
        if ((f & 8u) != 0u) {
            point = p.turretYawPivot.xyz
                + rotateBuilderAxis(point - p.turretYawPivot.xyz, p.turretYawAxis.xyz,
                                    inst.turretYaw);
        }
    }
    if (p.builderAim != 0) {
        if ((f & 2u) != 0u) {
            const float3 pivot = p.pitchPivot.xyz;
            point = pivot + rotateBuilderAxis(point - pivot, p.pitchAxis.xyz, inst.builderPitch);
        }
        if ((f & 1u) != 0u) {
            const float3 pivot = p.yawPivot.xyz;
            point = pivot + rotateBuilderAxis(point - pivot, p.yawAxis.xyz, inst.builderYaw);
        }
    }
    // The recoil slide, AFTER the aim rotations: the barrel travels along
    // where it is pointing, not where it rested. inst.recoil is 0..1 of the
    // batch's SIGNED travel — adding it along the barrel reproduces retail's
    // `SetGoal(0,0,RackRecoilDistance)`: negative kicks backwards (the corpus's
    // convention), positive forwards (UEL0203's +0.1). The direction rebuilds
    // the aimed +Z from the same angles — the TURRET's when this bone rides
    // the ring, the arm's when it does not.
    if ((f & (4u | 128u)) != 0u) {
        const bool turreted = p.turretAim != 0 && (f & (8u | 16u | 32u | 64u)) != 0u;
        // A rack bone on the SECOND arm rides that arm's own angles — the dual
        // manipulator's trunnion carries bit 32's pitch and bit 64's yaw.
        const bool secondArm = (f & 32u) != 0u;
        const float3 pitchAxis = turreted
            ? (secondArm ? p.turretPitch2Axis.xyz : p.turretPitchAxis.xyz)
            : p.pitchAxis.xyz;
        const float3 yawAxis = turreted ? p.turretYawAxis.xyz : p.yawAxis.xyz;
        const float pitch = turreted
            ? (secondArm ? inst.turretPitch2 : inst.turretPitch)
            : inst.builderPitch;
        const float yaw = turreted
            ? (secondArm ? inst.turretYaw + inst.turretYaw2 : inst.turretYaw)
            : inst.builderYaw;
        const float3 barrel =
            rotateBuilderAxis(rotateBuilderAxis(float3(0.0, 0.0, 1.0), pitchAxis, pitch),
                              yawAxis, yaw);
        // Two channels, two goals — retail's stacked CSlideManipulators. A
        // telescope inside the rack's subtree carries both bits and slides by
        // the sum, which is exactly what the two manipulators produce.
        float travel = 0.0;
        if ((f & 4u) != 0u) {
            travel += inst.recoil * p.recoilDistance;
        }
        if ((f & 128u) != 0u) {
            travel += inst.recoilTelescope * p.telescopeDistance;
        }
        // Legacy slide uniforms are in elmos, but unitOrient still has to
        // scale this mesh. The joint palette already stores mesh-space travel.
        if (inst.scale > 0) point += barrel * (travel / inst.scale);
    }
    return point;
}

static float3 applyBuilderAimNormal(float3 normal, BoneTransformIn bone, UnitInstanceIn inst,
                                    PoseUniforms p) {
    const uint f = bone.builderFlags;
    if (p.turretAim != 0) {
        if ((f & 32u) != 0u) {
            normal = rotateBuilderAxis(normal, p.turretPitch2Axis.xyz, inst.turretPitch2);
        }
        if ((f & 64u) != 0u) {
            normal = rotateBuilderAxis(normal, p.turretYawAxis.xyz, inst.turretYaw2);
        }
        if ((f & 16u) != 0u) {
            normal = rotateBuilderAxis(normal, p.turretPitchAxis.xyz, inst.turretPitch);
        }
        if ((f & 8u) != 0u) {
            normal = rotateBuilderAxis(normal, p.turretYawAxis.xyz, inst.turretYaw);
        }
    }
    if (p.builderAim != 0) {
        if ((f & 2u) != 0u) {
            normal = rotateBuilderAxis(normal, p.pitchAxis.xyz, inst.builderPitch);
        }
        if ((f & 1u) != 0u) {
            normal = rotateBuilderAxis(normal, p.yawAxis.xyz, inst.builderYaw);
        }
    }
    return normal;
}

/// Rotates a vector by a quaternion, the same sandwich the C++ side uses.
static float3 rotateBy(float4 q, float3 v) {
    const float3 u = q.yzw;
    const float3 t = cross(u, v) + q.x * v;
    return v + 2.0 * cross(u, t);
}

static BoneTransformIn sampleBone(const device BoneTransformIn* bones, uint index,
                                  PoseUniforms p, float phase) {
    if (p.poseCount <= 1 || p.duration <= 0.0) return bones[index];
    // Walk through the seam; a deploy or reload instead holds its final key.
    const float frame = p.unpackOneshot != 0
        ? saturate(phase) * float(p.poseCount - 1u)
        : fract(p.time / p.duration + phase) * float(p.poseCount);
    const uint first = min(uint(frame), p.poseCount - 1u);
    const float t = frame - float(first);
    BoneTransformIn bone = bones[first * p.boneCount + index];
    if (t == 0.0) return bone;
    const uint next = first + 1u < p.poseCount ? first + 1u : 0u;
    const BoneTransformIn other = bones[next * p.boneCount + index];
    const float4 a = float4(bone.rotation);
    const float4 b = float4(other.rotation);
    // Same short-arc nlerp as Pose.cpp: q and -q denote the same rotation.
    bone.rotation = packed_float4(normalize(mix(a, dot(a, b) < 0.0 ? -b : b, t)));
    bone.translation = packed_float3(mix(float3(bone.translation), float3(other.translation), t));
    return bone;
}

// Each ring slot stores its dense instances followed by the secondary joints.
static BoneTransformIn unitBone(const device BoneTransformIn* bones,
                                const device UnitInstanceIn* instances, uint iid,
                                UnitVertexIn v, UnitInstanceIn inst, PoseUniforms p,
                                thread float3& local) {
    BoneTransformIn bone = sampleBone(bones, v.boneIndex, p, inst.animationPhase);
    // Aim and recoil about the bind-space pivots, THEN move the whole
    // assembly. Rotating this offset would orbit the gun around a fixed hip.
    float3 walkOffset = float3(0.0);
    if (p.walkingTurret != 0u && (bone.builderFlags & 8u) != 0u) {
        walkOffset = float3(bone.translation);
        bone.translation = packed_float3(0.0);
    }
    const uint joint = bone.builderFlags >> 8u;
    if (joint != 0u && p.secondaryCount != 0u) {
        const device BoneTransformIn* palette =
            reinterpret_cast<const device BoneTransformIn*>(instances + p.instanceCapacity);
        const BoneTransformIn aim = palette[iid * p.secondaryCount + joint - 1u];
        const float4 a = float4(aim.rotation);
        const float4 b = float4(bone.rotation);
        bone.translation = packed_float3(rotateBy(a, float3(bone.translation))
                                          + float3(aim.translation));
        bone.rotation = packed_float4(a.x * b.x - dot(a.yzw, b.yzw),
            a.x * b.yzw + b.x * a.yzw + cross(a.yzw, b.yzw));
    }
    local = walkOffset + applyBuilderAim(
        rotateBy(float4(bone.rotation), float3(v.position)) + float3(bone.translation),
        bone, inst, p);
    return bone;
}

// Per-vertex because the tyre, hub and hull can all name the same bone.
// Apply before animation, including in the shadow and outline passes.
static UnitVertexIn groundVertex(UnitVertexIn v, uint vid, UnitInstanceIn inst,
                                  const device BoneTransformIn* bones, PoseUniforms p,
                                  thread float& scroll) {
    scroll = 0.0;
    if (inst.wheelTravel == 0.0) return v;
    const device packed_float4* gear =
        reinterpret_cast<const device packed_float4*>(bones + p.poseCount * p.boneCount);
    const float4 axle = float4(gear[vid]);
    if (axle.z > 0.0) {
        const float angle = inst.wheelTravel * axle.z;
        const float c = cos(angle), s = sin(angle);
        const float2x2 spin = float2x2(float2(c, s), float2(-s, c));
        const float3 pos = float3(v.position), normal = float3(v.normal);
        v.position = packed_float3(pos.x, axle.xy + spin * (pos.yz - axle.xy));
        v.normal = packed_float3(normal.x, spin * normal.yz);
    } else {
        scroll = axle.w * inst.treadOffset;
    }
    return v;
}

struct UnitOut {
    float4 position [[position]];
    float treadOffset [[flat]];
    float3 normal;
    float2 uv;
    float2 uv2;
    float3 world;             // for the view vector the specular term needs
    float4 teamColour [[flat]];  // per instance, so never interpolated
};

// Recoil's own defaults for model specular, from mapinfo.lua's `lighting` table
// (rts/Map/MapInfo.cpp:215-221). The ambient and diffuse constants that used to
// sit beside these are gone: the diffuse light now comes from the same
// map-authored terms the terrain reads (`u.sunColour` and friends), which is
// how both engines light their models — see unitFragment.
constant float3 kUnitSpecular = float3(0.7);  // unitSpecularColor, defaults to diffuse
constant float kSpecularExponent = 100.0;     // specularExponent (MapInfo.cpp:221)
// Recoil's tex2 reflectivity still uses its old flat-sky fallback; SupCom
// samples the map's authored DDS cube instead (unitFragment).
constant float3 kRecoilEnvironment = float3(0.09, 0.12, 0.18);

// Supreme Commander's own model constants, read from the game's HLSL rather
// than guessed — `effects/mesh.fx` in `gamedata/effects.scd`, which ADR-009
// established should be consulted before inferring anything about rendering.
//
// The phong coefficient is a *colour*, not a scalar (mesh.fx:97), so the
// engine's highlights are faintly blue. Glow multiplies the emissive channel
// (mesh.fx:56) before it joins the light sum.
constant float3 kSupComPhongCoeff = float3(0.6, 0.80, 0.90);  // NormalMappedPhongCoeff
constant float kSupComGlowMultiplier = 2.0;                   // glowMultiplier

// Aeon's own model constants. Retail keeps two phong coefficient colours side
// by side: `NormalMappedPhongCoeff` (mesh.fx:97) for the base shader and
// `AeonPhongCoeff` (mesh.fx:96) for the Aeon branch — the Aeon highlight is
// bluer and stronger. `kAeonLightScale` (mesh.fx:2589) dims the whole Aeon
// light sum to 0.6, a faction tint no other branch applies.
constant float3 kAeonPhongCoeff = float3(0.8, 0.85, 1.10);  // AeonPhongCoeff
constant float kAeonLightScale = 0.6;                       // AeonPS dimmer

/// Rolls, pitches and yaws a model-space direction into world space. Applied to
/// positions and normals alike, which is why it takes a direction and the
/// caller adds the instance's position.
static float3 unitOrient(float3 local, UnitInstanceIn inst) {
    const float cosR = cos(inst.rotationZ);
    const float sinR = sin(inst.rotationZ);
    const float3 rolled = float3(cosR * local.x - sinR * local.y,
                                 sinR * local.x + cosR * local.y,
                                 local.z);

    const float cosP = cos(inst.rotationX);
    const float sinP = sin(inst.rotationX);
    const float3 pitched = float3(rolled.x,
                                  cosP * rolled.y - sinP * rolled.z,
                                  sinP * rolled.y + cosP * rolled.z);

    const float s = sin(inst.rotationY);
    const float c = cos(inst.rotationY);
    return float3(c * pitched.x + s * pitched.z, pitched.y,
                  -s * pitched.x + c * pitched.z);
}

vertex UnitOut unitVertex(uint vid [[vertex_id]],
                          uint iid [[instance_id]],
                          const device UnitVertexIn* vertices [[buffer(0)]],
                          constant Uniforms& u [[buffer(1)]],
                          const device UnitInstanceIn* instances [[buffer(2)]],
                          const device BoneTransformIn* bones [[buffer(3)]],
                          constant PoseUniforms& p [[buffer(4)]]) {
    const UnitInstanceIn inst = instances[iid];
    float scroll;
    const UnitVertexIn v = groundVertex(vertices[vid], vid, inst, bones, p, scroll);

    float3 local;
    const BoneTransformIn bone = unitBone(bones, instances, iid, v, inst, p, local);
    const float4 boneRotation = float4(bone.rotation);

    // Roll (Z), then pitch (X), then yaw (Y). The C++ side computes pitch/roll
    // in the unit's local frame (after undoing yaw) so that the model's up axis
    // aligns with the terrain normal under its feet, whatever direction the
    // unit is facing.
    const float3 world = unitOrient(local, inst) * inst.scale + float3(inst.position);

    // The normal takes the bone's rotation but not its translation.
    const float3 spunNormal = unitOrient(
        applyBuilderAimNormal(rotateBy(boneRotation, float3(v.normal)), bone, inst, p), inst);

    UnitOut out;
    out.treadOffset = scroll;
    out.position = u.viewProjection * float4(world, 1.0);
    out.normal = spunNormal;
    out.world = world;
    out.teamColour = float4(inst.teamColour);
    // S3O texture coordinates are authored against OpenGL, whose texture origin
    // is bottom-left; Metal's is top-left and the DDS is uploaded unflipped, so
    // V is inverted here. Flipping the compressed blocks instead would mean
    // reordering bits inside every one of them.
    out.uv = float2(v.uv.x, 1.0 - v.uv.y);
    out.uv2 = float2(v.uv2.x, 1.0 - v.uv2.y);
    return out;
}

)MSL";

} // namespace rm::shaders
