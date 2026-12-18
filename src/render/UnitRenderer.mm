// Units and props: their buffers, their culling, their instances, their selection.
//
// The instanced-draw side. `setUnits` and `setProps` own the per-batch buffers and textures;
// `setInstances` is what a frame writes into the ring.
//
// ONE CLASS, SEVERAL TRANSLATION UNITS (PLAN2.md §7 P7.3). This file defines `Renderer`'s
// unit and prop members; it is not a separate object. That distinction is the honest state of the
// split: §7 asks for `MapRenderer`, `UnitRenderer`, `FxRenderer` and `UiRenderer` as Recoil has
// them (`CBaseGroundDrawer`, `CUnitDrawer`, `CProjectileDrawer`, `CMiniMap`), and four objects
// would mean deciding who owns the device, the command queue, the camera, the depth textures
// and the shadow map — every one of which all four need. Splitting the code first and the
// ownership second is the order that keeps every step verifiable: this one is provably
// behaviour-preserving, because it moves definitions between files and changes nothing else.
//
// The metal-cpp `*_PRIVATE_IMPLEMENTATION` defines stay in `Renderer.mm`, which must remain the
// one translation unit that instantiates them (AGENT.md gotchas).

#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <QuartzCore/QuartzCore.hpp>

#include "render/RendererInternal.hpp"

#include "core/Error.hpp"
#include "core/camera/Frustum.hpp"

#include <simd/simd.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>

namespace rm {

// The uniform layouts, the buffer indices and the small helpers live in
// `RendererInternal.hpp` — see the note there on why they are not in `Renderer.hpp`.
using namespace render_detail;  // NOLINT(google-build-using-namespace)
namespace {
// Which `unitFragment` branch a batch draws: 0 base `NormalMappedPS`, 1 Aeon
// `AeonPS`, 2 Seraphim `UnitFalloffPS`, 3 `WreckagePS`, 4 Metal
// `NormalMappedMetalPS`, 5 Insect `NormalMappedInsectPS` (effects/mesh.fx
// techniques). Retail picks per blueprint (`ShaderName` in the mesh blueprint's
// LOD entries); the batch carries it as `shaderVariant` (UnitBatch.hpp), filled
// from `ShaderName` with the FA id's second letter as fallback — UEL/UAL/URL/
// XSL land units are UEF/Aeon/Cybran/Seraphim, and UEF/Cybran correctly stay 0.
// Guarded to SupCom models: a Recoil name happens to hit these letters by
// coincidence. Stamped into the instances' team-colour alpha (see `unitFragment`'s
// variant selector): 1.0f is every authored team's alpha (TeamColours.hpp), so
// `1 + v/255` keeps the rgb tint byte-identical while smuggling 0..5 past upload.
[[nodiscard]] unsigned unitShaderVariantFor(const UnitBatch& batch) noexcept {
    if (batch.model == nullptr || batch.model->family != Family::SupremeCommander) {
        return 0;
    }
    return batch.shaderVariant > 5 ? 0 : batch.shaderVariant;
}

// Variant per SOURCE batch index, filled by `setUnits` beside
// `batchForSourceIndex_` and read by `setInstances`. File-static rather than
// on `GpuUnitBatch` because that struct lives in `Renderer.hpp`, outside this
// slice — and because its lifetime already mirrors `batchForSourceIndex_`:
// every `setUnits` reassigns both together.
std::vector<unsigned> unitVariantForSource;
}  // namespace

void Renderer::collectRetiredBuffers(bool everything) noexcept {
    // A buffer retired on frame N was last bindable by that frame, and `beginFrame`'s
    // semaphore guarantees frame N has completed once kMaxFramesInFlight further frames have
    // opened. `everything` is the teardown case, where there is no next frame to wait for and
    // the caller has already drained the queue.
    std::erase_if(retiredBuffers_, [&](const std::pair<MTL::Buffer*, std::uint64_t>& retired) {
        if (!everything && frameCounter_ < retired.second + kMaxFramesInFlight) {
            return false;
        }
        if (retired.first != nullptr) {
            retired.first->release();
        }
        return true;
    });
}

void Renderer::releaseUnitBuffers() noexcept {
    // Only what the GPU is provably done with. A re-upload can land while frames are still in
    // flight, and a retired buffer's whole purpose is to outlive that.
    collectRetiredBuffers();

    for (GpuUnitBatch& batch : unitBatches_) {
        if (batch.instanceBuffer != nullptr) batch.instanceBuffer->release();
        if (batch.boneBuffer != nullptr)     batch.boneBuffer->release();
        if (batch.indexBuffer != nullptr)    batch.indexBuffer->release();
        if (batch.vertexBuffer != nullptr)   batch.vertexBuffer->release();
    }
    unitBatches_.clear();

    for (MTL::Texture* texture : unitTextures_) {
        if (texture != nullptr) {
            texture->release();
        }
    }
    unitTextures_.clear();
    batchForSourceIndex_.clear();
}

void Renderer::releasePropBuffers() noexcept {
    for (GpuPropGroup& group : propGroups_) {
        for (GpuPropLevel& level : group.levels) {
            if (level.boneBuffer != nullptr)   level.boneBuffer->release();
            if (level.indexBuffer != nullptr)  level.indexBuffer->release();
            if (level.vertexBuffer != nullptr) level.vertexBuffer->release();
        }
        if (group.instanceBuffer != nullptr) group.instanceBuffer->release();
    }
    propGroups_.clear();

    for (MTL::Texture* texture : propTextures_) {
        if (texture != nullptr) {
            texture->release();
        }
    }
    propTextures_.clear();
}

void Renderer::setProps(std::span<const dds::Texture> textures, std::span<const char> srgb,
                        std::span<const PropBatch> batches) {
    releasePropBuffers();

    if (batches.empty()) {
        return;
    }

    propTextures_.reserve(textures.size());
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const dds::Texture& texture = textures[i];
        // A null slot rather than renumbering, exactly as the units do: the
        // indices in the batches were decided by the caller.
        const bool colour = i < srgb.size() && srgb[i] != 0;
        propTextures_.push_back(texture.data.empty() ? nullptr
                                                     : uploadTexture(texture, "prop", colour));
    }

    // No reordering by texture. Units are sorted so each texture pair binds once
    // a frame, which is worth doing when a scene holds a handful of models; a map
    // holds up to 80 distinct props and every one has its own albedo, so there is
    // nothing to group — the sort would be a no-op over a list where no two
    // entries share a key. The caller's order stands.
    propGroups_.reserve(batches.size());
    for (const PropBatch& batch : batches) {
        if (batch.instances.empty() || batch.levels.empty()) {
            continue;
        }

        GpuPropGroup group;
        group.instances.assign(batch.instances.begin(), batch.instances.end());

        // kMaxFramesInFlight copies of ONE buffer, shared by the levels. It does get
        // rewritten every frame — not because props move, but because which level
        // each is drawn at changes as the camera does, and a single copy written
        // while the GPU may still be reading last frame's would tear a transform.
        group.instanceCapacity = batch.instances.size();
        const std::size_t instanceBytes = group.instanceCapacity * sizeof(UnitInstance);
        group.instanceBuffer = device_->newBuffer(instanceBytes * kMaxFramesInFlight,
                                                  MTL::ResourceStorageModeShared);

        for (const PropLevel& source : batch.levels) {
            if (source.model == nullptr || source.model->empty() || source.model->bones.empty()) {
                continue;
            }
            const Model& model = *source.model;

            // The rest pose, and only ever the rest pose. A prop has no animation —
            // a blueprint's script class may say "Tree" and the game may topple it
            // when shot, but nothing here shoots anything. restPose is still needed
            // rather than skippable: it is where the two families' vertex conventions
            // are reconciled, and the vertex shader always indexes a bone.
            const std::vector<BoneTransform> poses = restPose(model);

            GpuPropLevel level;
            // A prop's albedo goes in the diffuse slot; the shading slot stays empty,
            // so the fragment shader takes its neutral fallback and the prop is lit
            // by sun and ambient alone.
            level.albedo = source.albedo;
            level.normals = source.normals;
            level.cutoffElmos = source.cutoffElmos;
            level.supremeCommanderShading = model.family == Family::SupremeCommander;
            level.boneStrideBytes = model.bones.size() * sizeof(BoneTransform);
            level.indexCount = model.indices.size();
            level.vertexBuffer =
                device_->newBuffer(model.vertices.data(),
                                   model.vertices.size() * sizeof(ModelVertex),
                                   MTL::ResourceStorageModeShared);
            level.indexBuffer =
                device_->newBuffer(model.indices.data(),
                                   model.indices.size() * sizeof(std::uint32_t),
                                   MTL::ResourceStorageModeShared);
            level.boneBuffer = device_->newBuffer(poses.data(),
                                                  poses.size() * sizeof(BoneTransform),
                                                  MTL::ResourceStorageModeShared);

            if (level.vertexBuffer == nullptr || level.indexBuffer == nullptr
                || level.boneBuffer == nullptr) {
                group.levels.push_back(level);  // so releasePropBuffers frees it
                propGroups_.push_back(std::move(group));
                releasePropBuffers();
                throw RendererError{"failed to allocate prop buffers for " + model.name};
            }

            group.levels.push_back(level);
        }

        if (group.levels.empty() || group.instanceBuffer == nullptr) {
            propGroups_.push_back(std::move(group));  // so what was allocated is freed
            releasePropBuffers();
            throw RendererError{"failed to allocate the prop instance buffer"};
        }

        // Seeded in every slot at the FINEST level, so a frame that never calls
        // cullProps — a headless capture — still draws the scenery rather than
        // nothing.
        auto* slots = static_cast<std::byte*>(group.instanceBuffer->contents());
        for (std::size_t slot = 0; slot < kMaxFramesInFlight; ++slot) {
            std::memcpy(slots + slot * instanceBytes, batch.instances.data(), instanceBytes);
        }
        group.levels.front().firstInstance = 0;
        group.levels.front().instanceCount = batch.instances.size();

        propGroups_.push_back(std::move(group));
    }
}

void Renderer::cullProps() noexcept {
    if (propGroups_.empty() || !propsVisible_) {
        return;
    }

    const simd_float3 eyeVector = camera_.eye();
    const std::array<float, 3> eye{{eyeVector.x, eyeVector.y, eyeVector.z}};

    for (GpuPropGroup& group : propGroups_) {
        propCutoffs_.clear();
        for (const GpuPropLevel& level : group.levels) {
            propCutoffs_.push_back(level.cutoffElmos);
        }
        propCounts_.assign(group.levels.size(), 0);
        visibleProps_.resize(group.instances.size());

        cullPropsByLevel(group.instances, eye, propCutoffs_, visibleProps_, propCounts_);

        // The runs come back contiguous and finest first, so each level's offset is
        // the sum of the counts before it — which is the whole reason one buffer
        // serves every level.
        std::size_t at = 0;
        for (std::size_t i = 0; i < group.levels.size(); ++i) {
            group.levels[i].firstInstance = at;
            group.levels[i].instanceCount = propCounts_[i];
            at += propCounts_[i];
        }

        if (at == 0 || group.instanceBuffer == nullptr) {
            continue;  // nothing survives, and a zero-instance draw is skipped
        }

        auto* slots = static_cast<std::byte*>(group.instanceBuffer->contents());
        std::memcpy(slots + instanceSlot_ * group.instanceCapacity * sizeof(UnitInstance),
                    visibleProps_.data(), at * sizeof(UnitInstance));
    }
}

void Renderer::setUnits(std::span<const dds::Texture> textures, std::span<const char> srgb,
                        std::span<const UnitBatch> batches) {
    releaseUnitBuffers();

    if (batches.empty()) {
        return;
    }

    // Every caller index starts unmapped, so a batch skipped below stays that
    // way and setInstances on it is a no-op rather than a stray write.
    batchForSourceIndex_.assign(batches.size(), kNoBatch);
    unitVariantForSource.assign(batches.size(), 0);

    // Textures first: a failed upload here should leave nothing half-built, and
    // the batches below reference these by index.
    unitTextures_.reserve(textures.size());
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const dds::Texture& texture = textures[i];
        // A texture that failed to load is kept as a null slot rather than
        // renumbering everything after it — the indices in the batches were
        // decided by the caller and must keep meaning what they meant.
        const bool colour = i < srgb.size() && srgb[i] != 0;
        unitTextures_.push_back(texture.data.empty() ? nullptr
                                                     : uploadTexture(texture, "unit", colour));
    }

    // Upload in the order the draws will run, so encodeScene is a plain walk.
    std::vector<TexturePair> pairs;
    pairs.reserve(batches.size());
    for (const UnitBatch& batch : batches) {
        pairs.push_back(batch.textures);
    }
    const std::vector<std::size_t> order = orderByTexturePair(pairs);

    unitBatches_.reserve(batches.size());
    for (const std::size_t index : order) {
        const UnitBatch& batch = batches[index];
        // An EMPTY batch uploads: a batch with no instances is "registered but not yet
        // built", which is exactly what the build ghost draws — a model with no unit behind
        // it. It used to be skipped here, which meant the ghost's batch never reached the
        // GPU and the silhouette silently drew nothing. The draw loop skips zero-instance
        // batches instead, which costs a comparison rather than a model.
        if (batch.model == nullptr || batch.model->empty() || batch.model->bones.empty()) {
            continue;
        }
        const Model& model = *batch.model;

        // Every pose the batch will ever need, baked now and concatenated into
        // one buffer: the rest pose alone, or one pose per keyframe when an
        // animation is attached. Playing it back is then a buffer offset — no
        // per-frame CPU work, and nothing writes to a buffer the GPU may still
        // be reading from a frame in flight.
        //
        // restPose is where the two families' vertex conventions are reconciled
        // (core/model/Pose.hpp): a translation for Recoil's bone-local vertices,
        // the identity for Supreme Commander's model-space ones.
        std::vector<BoneTransform> poses = restPose(model);
        std::size_t poseCount = 1;
        float duration = 0.0f;

        // A deploy animation stands in for a missing loop: statics do not walk,
        // so there is nothing to displace, and the one-shot flag (below) keeps
        // the fold from looping once it has played. The rack reload stands in
        // for both — a reloading rack (Laanse, Mongoose) names no walk clip,
        // so without this the stored clip bakes no pose and gather stamps air.
        const sca::Animation* animation = batch.animation != nullptr   ? batch.animation
            : batch.unpackAnimation != nullptr ? batch.unpackAnimation
                                              : batch.reloadAnimation;
        const bool unpackOneshot = animation != nullptr
            && ((animation == batch.unpackAnimation && batch.unpackOneshot)
                || (animation == batch.reloadAnimation && batch.unpackAnimation == nullptr));
        if (animation != nullptr && !animation->empty()) {
            const std::vector<int> boneMap = mapBonesToAnimation(model, *animation);
            const bool drivesAnything =
                std::any_of(boneMap.begin(), boneMap.end(), [](int i) { return i >= 0; });

            if (drivesAnything) {
                poses.clear();
                poses.reserve(model.bones.size() * animation->frames.size());
                for (const sca::Frame& frame : animation->frames) {
                    const std::vector<BoneTransform> pose =
                        poseAt(model, *animation, boneMap, frame.time);
                    poses.insert(poses.end(), pose.begin(), pose.end());
                }
                poseCount = animation->frames.size();
                duration = animation->duration;
            }
        }

        if (batch.builderAim.boneFlags.size() == model.bones.size()) {
            for (std::size_t pose = 0; pose < poseCount; ++pose) {
                for (std::size_t bone = 0; bone < model.bones.size(); ++bone) {
                    poses[pose * model.bones.size() + bone].builderFlags =
                        batch.builderAim.boneFlags[bone];
                }
            }
        }
        // The turret ring and barrel next: without these bits the shader never
        // rotates the bones and a traversing turret draws frozen at rest while
        // its slew state — and its muzzle flashes — move on without it.
        for (std::size_t pose = 0; pose < poseCount; ++pose) {
            for (std::size_t bone = 0;
                 bone < batch.turretAim.boneFlags.size() && bone < model.bones.size();
                 ++bone) {
                poses[pose * model.bones.size() + bone].builderFlags |=
                    batch.turretAim.boneFlags[bone];
            }
        }
        // The low byte belongs to the primary, arm and recoil. Higher bits
        // index the instance's secondary joint palette (zero = no joint).
        const auto& joints = batch.secondaryTurrets.boneJoints;
        for (std::size_t pose = 0; pose < poseCount; ++pose) {
            for (std::size_t bone = 0; bone < joints.size(); ++bone) {
                poses[pose * model.bones.size() + bone].builderFlags |= joints[bone] << 8U;
            }
        }
        // The recoil bit ORs in beside the aim bits: a barrel both aims and slides.
        // Sized like the aim flags (empty when the type has no rack); a short flag
        // vector against a longer bone list leaves the tail unflagged, never crashing.
        for (std::size_t pose = 0; pose < poseCount; ++pose) {
            for (std::size_t bone = 0;
                 bone < batch.recoilFlags.size() && bone < model.bones.size(); ++bone) {
                poses[pose * model.bones.size() + bone].builderFlags |=
                    batch.recoilFlags[bone];
            }
        }

        GpuUnitBatch uploaded;
        uploaded.textures = batch.textures;
        uploaded.normals = batch.normals;
        uploaded.shaderVariant = unitShaderVariantFor(batch);
        uploaded.lookup = batch.lookup;
        uploaded.anisoLookup = batch.anisoLookup;
        uploaded.insectLookup = batch.insectLookup;
        uploaded.supremeCommanderShading = model.family == Family::SupremeCommander;
        uploaded.animationDrivenByInstance = batch.animationDrivenByInstance;
        uploaded.unpackOneshot = unpackOneshot;
        uploaded.poseCount = poseCount;
        uploaded.boneStrideBytes = model.bones.size() * sizeof(BoneTransform);
        uploaded.duration = duration;
        uploaded.builderAim = batch.builderAim;
        uploaded.turretAim = batch.turretAim;
        uploaded.recoilFlags = batch.recoilFlags;
        uploaded.recoilDistance = batch.recoilDistanceElmos;
        uploaded.telescopeDistance = batch.telescopeDistanceElmos;
        uploaded.vertexBuffer =
            device_->newBuffer(model.vertices.data(), model.vertices.size() * sizeof(ModelVertex),
                               MTL::ResourceStorageModeShared);
        uploaded.indexBuffer =
            device_->newBuffer(model.indices.data(), model.indices.size() * sizeof(std::uint32_t),
                               MTL::ResourceStorageModeShared);
        uploaded.boneBuffer = device_->newBuffer(poses.data(), poses.size() * sizeof(BoneTransform),
                                                 MTL::ResourceStorageModeShared);
        // kMaxFramesInFlight copies of the instances, not one: a scene whose
        // units move rewrites this every frame, and a single copy would be
        // written while the GPU is still reading it. Seeded with the same data
        // in every slot so a batch that is never updated draws correctly from
        // whichever slot the frame lands on.
        // At least one instance's room even when none exist yet: a zero-byte Metal buffer is
        // a null buffer, and this batch may be the ghost's — or grow its first real unit
        // next frame through setInstances, whose writes are capped by this capacity.
        uploaded.instanceCapacity = std::max<std::size_t>(1, batch.instances.size());
        uploaded.secondaryCount = batch.secondaryTurrets.joints.size();
        const std::size_t instanceBytes = uploaded.slotBytes(uploaded.instanceCapacity);
        uploaded.instanceBuffer = device_->newBuffer(instanceBytes * kMaxFramesInFlight,
                                                     MTL::ResourceStorageModeShared);
        if (uploaded.instanceBuffer != nullptr && !batch.instances.empty()) {
            auto* slots = static_cast<std::byte*>(uploaded.instanceBuffer->contents());
            const std::size_t filled = batch.instances.size() * sizeof(UnitInstance);
            for (std::size_t slot = 0; slot < kMaxFramesInFlight; ++slot) {
                auto* first = slots + slot * instanceBytes;
                std::memcpy(first, batch.instances.data(), filled);
                if (uploaded.secondaryCount != 0) {
                    std::memcpy(first + uploaded.instanceCapacity * sizeof(UnitInstance),
                                batch.secondaryPoses.data(),
                                batch.secondaryPoses.size() * sizeof(BoneTransform));
                }
            }
        }
        uploaded.indexCount = model.indices.size();
        uploaded.instanceCount = batch.instances.size();

        if (uploaded.vertexBuffer == nullptr || uploaded.indexBuffer == nullptr
            || uploaded.boneBuffer == nullptr || uploaded.instanceBuffer == nullptr) {
            // Push what was allocated so releaseUnitBuffers frees it — throwing
            // with buffers stranded in locals would leak them.
            unitBatches_.push_back(uploaded);
            releaseUnitBuffers();
            throw RendererError{"failed to allocate unit buffers for " + model.name};
        }

        batchForSourceIndex_[index] = unitBatches_.size();
        unitBatches_.push_back(uploaded);
        // The fragment branch this batch draws — see the helper above for the
        // stamp encoding (`1 + v/255`, variants 0..5 now that Metal and Insect
        // ride the same channel Aeon/Seraphim always have).
        // Wreck jitter rides the green channel the same way (`fract` of it in
        // the shader reads back the age) — zero here, real ages arrive via
        // `setInstances` once wreck draws exist.
        unitVariantForSource[index] = uploaded.shaderVariant;
        if (uploaded.instanceBuffer != nullptr && !batch.instances.empty()) {
            const float stamped = 1.0f + static_cast<float>(unitVariantForSource[index]) / 255.0f;
            auto* slots = static_cast<std::byte*>(uploaded.instanceBuffer->contents());
            for (std::size_t slot = 0; slot < kMaxFramesInFlight; ++slot) {
                auto* first = reinterpret_cast<UnitInstance*>(slots + slot * instanceBytes);
                for (std::size_t i = 0; i < batch.instances.size(); ++i) {
                    first[i].teamColour[3] = stamped;
                }
            }
        }
    }
}

void Renderer::setInstances(std::size_t batchIndex, std::span<const UnitInstance> instances,
                            std::span<const BoneTransform> secondaryPoses) noexcept {
    if (batchIndex >= batchForSourceIndex_.size()) {
        return;
    }

    const std::size_t target = batchForSourceIndex_[batchIndex];
    if (target == kNoBatch || target >= unitBatches_.size()) {
        return;  // the batch was skipped at upload; nothing to move
    }

    GpuUnitBatch& batch = unitBatches_[target];
    if (batch.instanceBuffer == nullptr || batch.instanceCapacity == 0) {
        return;
    }

    // OUTGROWN: reallocate rather than clip. Doubling means a batch that fills steadily
    // reallocates a handful of times over a match instead of on every unit; the exact size is
    // taken when the request is already past the double, so one huge push does not allocate
    // twice.
    if (instances.size() > batch.instanceCapacity) {
        const std::size_t wanted = std::max(instances.size(), batch.instanceCapacity * 2);
        const std::size_t wantedSlotBytes = batch.slotBytes(wanted);
        MTL::Buffer* grown = device_->newBuffer(wantedSlotBytes * kMaxFramesInFlight,
                                                MTL::ResourceStorageModeShared);
        if (grown != nullptr) {
            // Carry every slot over. A batch that is not pushed on some frame draws whatever
            // its slot holds, so a fresh buffer full of nothing would blink those batches out
            // for one ring's worth of frames.
            const std::size_t oldSlotBytes = batch.slotBytes(batch.instanceCapacity);
            const std::size_t oldInstances = batch.instanceCapacity * sizeof(UnitInstance);
            const auto* from = static_cast<const std::byte*>(batch.instanceBuffer->contents());
            auto* to = static_cast<std::byte*>(grown->contents());
            for (std::size_t slot = 0; slot < kMaxFramesInFlight; ++slot) {
                auto* dst = to + slot * wantedSlotBytes;
                const auto* src = from + slot * oldSlotBytes;
                std::memcpy(dst, src, oldInstances);
                if (batch.secondaryCount != 0) {
                    std::memcpy(dst + wanted * sizeof(UnitInstance), src + oldInstances,
                                oldSlotBytes - oldInstances);
                }
            }
            retiredBuffers_.emplace_back(batch.instanceBuffer, frameCounter_);
            batch.instanceBuffer = grown;
            batch.instanceCapacity = wanted;
        }
        // A failed allocation falls through and clips, which is the old behaviour and the
        // only thing left to do when the device is out of memory.
    }

    const std::size_t count = std::min(instances.size(), batch.instanceCapacity);
    const std::size_t slotBytes = batch.slotBytes(batch.instanceCapacity);

    auto* slots = static_cast<std::byte*>(batch.instanceBuffer->contents());
    auto* slot = slots + instanceSlot_ * slotBytes;
    if (count != 0) {
        std::memcpy(slot, instances.data(), count * sizeof(UnitInstance));
        if (batch.secondaryCount != 0) {
            std::memcpy(slot + batch.instanceCapacity * sizeof(UnitInstance),
                        secondaryPoses.data(), count * batch.secondaryCount * sizeof(BoneTransform));
        }
    }
    // Re-stamp the batch's branch: the caller's alpha is always 1 (see above),
    // so the variant would otherwise wash out on the first per-frame write.
    if (batchIndex < unitVariantForSource.size() && unitVariantForSource[batchIndex] != 0) {
        const float stamped =
            1.0f + static_cast<float>(unitVariantForSource[batchIndex]) / 255.0f;
        auto* first = reinterpret_cast<UnitInstance*>(slot);
        for (std::size_t i = 0; i < count; ++i) {
            first[i].teamColour[3] = stamped;
        }
    }

    // Drawing fewer than were uploaded is fine — the tail of the slot simply
    // goes unread — so a caller may shrink a batch without reallocating.
    batch.instanceCount = count;
}

std::size_t Renderer::drawnUnitInstances() const noexcept {
    std::size_t drawn = 0;
    for (const GpuUnitBatch& batch : unitBatches_) {
        drawn += batch.instanceCount;
    }
    return drawn;
}

void Renderer::setGhost(std::size_t batch, const UnitInstance& instance,
                        std::array<float, 4> tint) {
    // The SOURCE index, as every caller-facing batch index here is. Mapped through
    // `batchForSourceIndex_` at encode time rather than now, because an upload between
    // frames renumbers the GPU batches and a mapped-and-stored index would be stale —
    // exactly the case the ghost hits, since arming a new blueprint is what grows the
    // batch list in the first place.
    const GhostDraw ghost{.batch = batch, .instance = instance, .tint = tint};
    setGhosts(std::span{&ghost, 1});
}

void Renderer::setGhosts(std::span<const GhostDraw> ghosts) {
    ghosts_.assign(ghosts.begin(), ghosts.end());
}

void Renderer::clearGhost() noexcept { ghosts_.clear(); }

void Renderer::setConstructions(std::span<const ConstructionDraw> sites) noexcept {
    // Assigned rather than appended: this replaces the previous frame outright, so a site that
    // completed stops being drawn on the very next frame without anyone remembering to say so.
    // Truncated at the cap rather than growing the ring — see `kMaxConstructions`.
    constructions_.assign(sites.begin(),
                          sites.size() > kMaxConstructions ? sites.begin() + kMaxConstructions
                                                            : sites.end());
}

void Renderer::setConstructionTime(float seconds) noexcept { constructionSeconds_ = seconds; }

void Renderer::setSelection(std::span<const SelectionEntry> selected) noexcept {
    outlineRuns_.clear();
    if (outlineBuffer_ == nullptr || selected.empty() || unitBatches_.empty()) {
        return;
    }

    auto* base = static_cast<std::uint32_t*>(outlineBuffer_->contents())
                 + instanceSlot_ * kMaxOutlinedUnits;
    std::size_t written = 0;

    // Grouped into runs by batch, because an outline is drawn from the unit's own
    // mesh and the mesh is per batch. A selection arrives in click order, so the same
    // batch can appear more than once — each stretch becomes its own run rather than
    // being sorted, which keeps the outlines in the order the rings are built in.
    for (const SelectionEntry& entry : selected) {
        if (entry.batch >= batchForSourceIndex_.size()) {
            continue;
        }
        const std::size_t batch = batchForSourceIndex_[entry.batch];
        if (batch == kNoBatch || written >= kMaxOutlinedUnits) {
            continue;  // a batch that was skipped at upload, or past the cap
        }

        const GpuUnitBatch& uploaded = unitBatches_[batch];
        if (entry.instance >= uploaded.instanceCount) {
            continue;
        }

        // Index the same instance and palette row as the visible draw.
        base[written] = static_cast<std::uint32_t>(entry.instance);

        if (!outlineRuns_.empty() && outlineRuns_.back().batch == batch
            && outlineRuns_.back().firstInstance + outlineRuns_.back().instanceCount == written) {
            ++outlineRuns_.back().instanceCount;
        } else {
            outlineRuns_.push_back(OutlineRun{batch, written, 1});
        }
        ++written;
    }
}

} // namespace rm
