#include "core/model/Pose.hpp"
#include "core/model/BuilderAim.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace {

using rm::BoneTransform;

/// Conjugate — the inverse of a unit quaternion.
[[nodiscard]] std::array<float, 4> conjugate(const std::array<float, 4>& q) noexcept {
    return {{q[0], -q[1], -q[2], -q[3]}};
}

[[nodiscard]] std::array<float, 4> normalise(std::array<float, 4> q) noexcept {
    const float length =
        std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (length <= 0.0f) {
        return {{1.0f, 0.0f, 0.0f, 0.0f}};
    }
    for (float& component : q) {
        component /= length;
    }
    return q;
}

/// Normalised lerp between two rotations, taking the short way round.
///
/// A quaternion and its negation are the same rotation, so without the
/// hemisphere check an interpolation can travel the long way and spin a bone
/// most of a turn between two adjacent keys.
[[nodiscard]] std::array<float, 4> blend(const std::array<float, 4>& a,
                                         const std::array<float, 4>& b, float t) noexcept {
    const float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    const float sign = dot < 0.0f ? -1.0f : 1.0f;

    return normalise({{a[0] + (sign * b[0] - a[0]) * t, a[1] + (sign * b[1] - a[1]) * t,
                       a[2] + (sign * b[2] - a[2]) * t, a[3] + (sign * b[3] - a[3]) * t}});
}

[[nodiscard]] std::array<float, 3> blend(const std::array<float, 3>& a,
                                         const std::array<float, 3>& b, float t) noexcept {
    return {{a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t}};
}

/// Composes two rigid transforms: `outer` applied after `inner`.
[[nodiscard]] BoneTransform compose(const BoneTransform& outer,
                                    const BoneTransform& inner) noexcept {
    const std::array<float, 3> rotated =
        rm::rotateByQuaternion(outer.rotation, inner.translation);

    BoneTransform out;
    out.rotation = rm::multiplyQuaternions(outer.rotation, inner.rotation);
    out.translation = {{outer.translation[0] + rotated[0], outer.translation[1] + rotated[1],
                        outer.translation[2] + rotated[2]}};
    return out;
}

/// The inverse of a rigid transform.
[[nodiscard]] BoneTransform invert(const BoneTransform& transform) noexcept {
    BoneTransform out;
    out.rotation = conjugate(transform.rotation);
    const std::array<float, 3> back = rm::rotateByQuaternion(out.rotation, transform.translation);
    out.translation = {{-back[0], -back[1], -back[2]}};
    return out;
}

struct Sample {
    const rm::sca::Frame& from;
    const rm::sca::Frame& to;
    float fraction;
};

Sample sampleAt(const rm::sca::Animation& clip, float time) {
    const auto& frames = clip.frames;
    auto next = std::ranges::lower_bound(frames, time, {}, &rm::sca::Frame::time);
    if (next == frames.begin()) return {*next, *next, 0.0f};
    if (next == frames.end()) return {frames.back(), frames.back(), 0.0f};
    const auto& previous = *(next - 1);
    return {previous, *next, (time - previous.time) / (next->time - previous.time)};
}

BoneTransform localPose(const rm::ModelBone& bone, int index, const Sample& sample) {
    if (index < 0) return {bone.rotation, bone.offset};
    const auto& from = sample.from.bones[static_cast<std::size_t>(index)];
    const auto& to = sample.to.bones[static_cast<std::size_t>(index)];
    return {blend(from.rotation, to.rotation, sample.fraction),
            blend(from.position, to.position, sample.fraction)};
}

void samplePose(std::span<BoneTransform> pose, const rm::Model& model,
                std::span<const int> boneMap, const Sample& sample) {
    // Parents precede children. Keep global transforms until the whole
    // hierarchy has been evaluated, then undo the SCM bind pose in place.
    for (std::size_t i = 0; i < pose.size(); ++i) {
        const auto& bone = model.bones[i];
        const auto local = localPose(bone, boneMap[i], sample);
        pose[i] = bone.parent < 0 ? local : compose(pose[static_cast<std::size_t>(bone.parent)], local);
    }
    if (model.family == rm::Family::Recoil) return;  // vertices are bone-local
    for (std::size_t i = 0; i < pose.size(); ++i) {
        const auto& bone = model.bones[i];
        pose[i] = compose(pose[i], invert({bone.globalRotation, bone.globalOffset}));
    }
}

// SCA includes a terminal key at duration. A loop samples [0, duration)
// and interpolates back to zero over the final interval, without a dwell.
std::size_t sampleCount(const rm::sca::Animation& clip, bool oneShot) {
    if (clip.duration <= 0.0f) return 1;
    return oneShot || clip.frames.size() < 3 ? clip.frames.size() : clip.frames.size() - 1;
}

Sample clipSample(const rm::sca::Animation& clip, std::size_t index,
                  std::size_t count, bool oneShot) {
    if (index == 0) return sampleAt(clip, 0.0f);
    if (oneShot && index == count - 1) return {clip.frames.back(), clip.frames.back(), 0.0f};
    const auto intervals = oneShot ? count - 1 : count;
    return sampleAt(clip, clip.duration * static_cast<float>(index) / static_cast<float>(intervals));
}

} // namespace

namespace rm {

BoneTransform rotateJoint(const BoneTransform& parent, const std::array<float, 3>& pivot,
                          const std::array<float, 3>& unitAxis, float angle) noexcept {
    if (angle == 0.0f) return parent;
    const float s = std::sin(angle * 0.5f);
    BoneTransform joint{.rotation = {std::cos(angle * 0.5f), s * unitAxis[0],
                                     s * unitAxis[1], s * unitAxis[2]}};
    const auto rotated = rotateByQuaternion(joint.rotation, pivot);
    for (std::size_t i = 0; i < 3; ++i) joint.translation[i] = pivot[i] - rotated[i];
    return compose(parent, joint);
}

std::vector<BoneTransform> restPose(const Model& model) {
    std::vector<BoneTransform> pose;
    pose.reserve(model.bones.size());

    for (const ModelBone& bone : model.bones) {
        BoneTransform transform;
        if (model.family == Family::Recoil) {
            transform.translation = bone.globalOffset;
        }
        // SupremeCommander leaves it identity: its vertices are already posed.
        pose.push_back(transform);
    }

    return pose;
}

std::vector<int> mapBonesToAnimation(const Model& model, const sca::Animation& animation) {
    std::unordered_map<std::string, int> byName;
    byName.reserve(animation.boneNames.size());
    for (std::size_t i = 0; i < animation.boneNames.size(); ++i) {
        byName.emplace(animation.boneNames[i], static_cast<int>(i));
    }

    std::vector<int> map;
    map.reserve(model.bones.size());
    for (const ModelBone& bone : model.bones) {
        const auto found = byName.find(bone.name);
        map.push_back(found == byName.end() ? -1 : found->second);
    }

    return map;
}

std::vector<BoneTransform> poseAt(const Model& model, const sca::Animation& animation,
                                  std::span<const int> boneMap, float seconds) {
    if (animation.empty() || boneMap.size() != model.bones.size()) {
        return restPose(model);
    }

    // --- Which two keyframes surround this instant -------------------------
    float time = seconds;
    if (animation.duration > 0.0f) {
        time = std::fmod(seconds, animation.duration);
        if (time < 0.0f) {
            time += animation.duration;
        }
    }

    std::vector<BoneTransform> pose(model.bones.size());
    samplePose(pose, model, boneMap, sampleAt(animation, time));
    return pose;
}

std::vector<BoneTransform> bakePoses(const Model& model, const sca::Animation& animation,
                                      bool oneShot) {
    if (animation.empty()) return restPose(model);
    const auto boneMap = mapBonesToAnimation(model, animation);
    if (std::ranges::none_of(boneMap, [](int i) { return i >= 0; })) return restPose(model);

    const auto count = sampleCount(animation, oneShot);
    const auto stride = model.bones.size();
    std::vector<BoneTransform> poses(count * stride);
    for (std::size_t i = 0; i < count; ++i) {
        samplePose(std::span{poses}.subspan(i * stride, stride), model, boneMap,
                   clipSample(animation, i, count, oneShot));
    }
    return poses;
}

WalkOffsets walkOffsets(const Model& model, const sca::Animation& animation,
                        std::span<const std::uint32_t> turretFlags) {
    if (animation.empty() || turretFlags.size() != model.bones.size()) return {};
    // The first flagged bone is the ring (parents precede children). Never
    // replace a whole skeleton's animation if the root itself owns yaw.
    const auto ring = std::ranges::find_if(turretFlags, [](std::uint32_t flags) {
        return (flags & kTurretYawBone) != 0;
    });
    if (ring == turretFlags.end()) return {};
    const auto index = static_cast<std::size_t>(ring - turretFlags.begin());
    if (model.bones[index].parent < 0) return {};

    const auto boneMap = mapBonesToAnimation(model, animation);
    std::vector<std::size_t> chain;
    for (int i = static_cast<int>(index); i >= 0; i = model.bones[static_cast<std::size_t>(i)].parent)
        chain.push_back(static_cast<std::size_t>(i));

    WalkOffsets offsets(sampleCount(animation, false));
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        const auto sample = clipSample(animation, i, offsets.size(), false);
        BoneTransform mount;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
            mount = compose(mount, localPose(model.bones[*it], boneMap[*it], sample));
        for (std::size_t axis = 0; axis < 3; ++axis)
            offsets[i][axis] = mount.translation[axis] - model.bones[index].globalOffset[axis];
    }
    return offsets;
}

std::array<float, 3> walkOffsetAt(const WalkOffsets& offsets, float phase) noexcept {
    if (offsets.empty()) return {};
    const float frame = (phase - std::floor(phase)) * static_cast<float>(offsets.size());
    const auto first = std::min(static_cast<std::size_t>(frame), offsets.size() - 1);
    const auto next = first + 1 == offsets.size() ? 0 : first + 1;
    return blend(offsets[first], offsets[next], frame - static_cast<float>(first));
}

std::array<float, 3> boneWorldPosition(const BoneTransform& bone,
                                       const InstancePlacement& instance) noexcept {
    const std::array<float, 3>& local = bone.translation;

    // The same three rotations in the same order as `unitOrient` in `shaders/Units.hpp`,
    // written out rather than as a matrix so that a reader can hold the two side by side.
    const float cosR = std::cos(instance.rotationZ);
    const float sinR = std::sin(instance.rotationZ);
    const std::array<float, 3> rolled{{cosR * local[0] - sinR * local[1],
                                       sinR * local[0] + cosR * local[1], local[2]}};

    const float cosP = std::cos(instance.rotationX);
    const float sinP = std::sin(instance.rotationX);
    const std::array<float, 3> pitched{{rolled[0], cosP * rolled[1] - sinP * rolled[2],
                                        sinP * rolled[1] + cosP * rolled[2]}};

    const float s = std::sin(instance.rotationY);
    const float c = std::cos(instance.rotationY);
    const std::array<float, 3> oriented{{c * pitched[0] + s * pitched[2], pitched[1],
                                         -s * pitched[0] + c * pitched[2]}};

    return {{oriented[0] * instance.scale + instance.position[0],
             oriented[1] * instance.scale + instance.position[1],
             oriented[2] * instance.scale + instance.position[2]}};
}

} // namespace rm
