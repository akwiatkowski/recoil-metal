#include "core/scene/UnitPlacement.hpp"
#include "core/model/BuilderAim.hpp"
#include "core/model/Model.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numbers>
#include <random>

namespace {

/// Cap on resampling attempts per requested instance. A map that is almost
/// entirely underwater would otherwise spin here.
constexpr int kMaxAttemptsPerInstance = 32;

} // namespace

namespace rm {

GroundMotion resolveGroundMotion(const Model& model, float treadCyclesPerElmo) {
    const auto wheelBone = [](const ModelBone& bone) {
        return bone.name.contains("Wheel") || bone.name.contains("wheel");
    };
    if (model.empty() || (treadCyclesPerElmo == 0.0f
                          && !std::ranges::any_of(model.bones, wheelBone))) {
        return {};
    }

    // Some meshes bind several wheels to one axle bone, others put every
    // wheel on the hull. Find the rigid islands, welding UV and normal seams
    // for connectivity only. Never weld across an animated joint.
    const auto& vertices = model.vertices;
    std::map<std::pair<std::uint32_t, std::array<float, 3>>, std::size_t> seams;
    std::vector<std::size_t> parent(vertices.size());
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& v = vertices[i];
        parent[i] = seams.try_emplace(std::pair{v.boneIndex, v.position}, i).first->second;
    }
    const auto root = [&](std::size_t i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    };
    GroundMotion motion;
    motion.vertices.resize(vertices.size());
    motion.treadCyclesPerElmo = treadCyclesPerElmo;
    for (std::size_t i = 0; i < model.indices.size(); i += 3) {
        const auto a = model.indices[i], b = model.indices[i + 1], c = model.indices[i + 2];
        parent[root(b)] = root(a);
        parent[root(c)] = root(a);
        // Scrolling SCM atlases reserve the top tenth (before the V flip).
        // A triangle crossing the boundary is bodywork, not a belt.
        if (treadCyclesPerElmo != 0.0f
            && std::min({vertices[a].uv[1], vertices[b].uv[1], vertices[c].uv[1]}) >= 0.9f) {
            motion.vertices[a].tread = motion.vertices[b].tread = motion.vertices[c].tread = 1.0f;
        }
    }

    struct Part {
        float minY = std::numeric_limits<float>::max(), maxY = -minY;
        float minZ = minY, maxZ = -minY;
        bool rolling = false;
        bool round = true;
        bool hasMidEdge = false;
    };
    std::vector<Part> parts(vertices.size());
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& v = vertices[i];
        parent[i] = root(i);
        auto& part = parts[parent[i]];
        part.minY = std::min(part.minY, v.position[1]);
        part.maxY = std::max(part.maxY, v.position[1]);
        part.minZ = std::min(part.minZ, v.position[2]);
        part.maxZ = std::max(part.maxZ, v.position[2]);
        part.rolling |= motion.vertices[i].tread != 0.0f || wheelBone(model.bones[v.boneIndex]);
    }

    // A round tyre spins as a whole, including its sidewalls. An elongated
    // bogie (also often named "Wheels") must scroll its belt instead.
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        auto& part = parts[parent[i]];
        if (!part.rolling || !part.round) continue;
        const auto& v = vertices[i].position;
        const float y = v[1] - (part.minY + part.maxY) * 0.5f;
        const float z = v[2] - (part.minZ + part.maxZ) * 0.5f;
        const float radius = std::max(part.maxY - part.minY, part.maxZ - part.minZ) * 0.5f;
        const float r2 = y * y + z * z;
        const float outer = radius * radius;
        part.round = outer > 0.0f && r2 <= 1.25f * outer
                     && (r2 >= 0.9f * outer || r2 <= 0.01f * outer);
        part.hasMidEdge |= std::abs(y) < radius * 0.7f && r2 >= 0.9f * outer;
    }

    motion.bottom = std::numeric_limits<float>::max();
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& part = parts[parent[i]];
        if (!part.rolling) continue;
        auto& gear = motion.vertices[i];
        const float height = part.maxY - part.minY;
        // A stowed weapon may also use high V coordinates, but lies wholly
        // below the chassis. It neither moves with the belt nor supports it.
        if (part.maxY < 0.0f) {
            gear.tread = 0.0f;
            continue;
        }
        if (part.round && part.hasMidEdge && height > 0.0f) {
            gear = {(part.minY + part.maxY) * 0.5f, (part.minZ + part.maxZ) * 0.5f,
                    2.0f / height, 0.0f};
        }
        if (gear.inverseRadius == 0.0f && gear.tread == 0.0f) continue;
        const auto point = model.modelSpacePosition(vertices[i]);
        motion.bottom = std::min(motion.bottom, point[1]);
        motion.halfWidth = std::max(motion.halfWidth, std::abs(point[0]));
        motion.halfLength = std::max(motion.halfLength, std::abs(point[2]));
    }
    if (motion.bottom == std::numeric_limits<float>::max()) return {};
    return motion;
}

void placeGroundVehicle(UnitInstance& instance, const GroundMotion& motion,
                        float distanceElmos, const HeightField* field) noexcept {
    if (instance.scale <= 0.0f) return;
    instance.wheelTravel = distanceElmos / instance.scale;
    const float cycles = distanceElmos * motion.treadCyclesPerElmo;
    instance.treadOffset = cycles - std::floor(cycles);
    if (!field) return;

    // Keep the sim's aim frame. Fit just the height to the four support
    // patches inset from the extremes of the running gear. Opposite slope
    // contributions cancel on a plane, even while the hull turns.
    const float x = instance.position[0], z = instance.position[2];
    const float width = motion.halfWidth * instance.scale * 0.75f;
    const float length = motion.halfLength * instance.scale * 0.75f;
    const float c = std::cos(instance.rotationY), s = std::sin(instance.rotationY);
    const auto support = [&](float side, float end) {
        return field->heightAtWorld(x + side * c + end * s, z - side * s + end * c);
    };
    const float ground = (support(-width, length) + support(width, length)
                        + support(-width, -length) + support(width, -length)) * 0.25f;
    // Do not pull a carried unit or an amphibian floating over deep water down.
    const float travel = width * 0.2f;
    if (std::abs(ground - instance.position[1]) <= travel) {
        instance.position[1] = ground - motion.bottom * instance.scale;
    }
}

std::optional<float> UnitInstance::barrelAlignmentErrorDegrees(
    const BuilderAimRig& rig, std::size_t barrelBone,
    const std::array<float, 3>& barrelBase, const std::array<float, 3>& barrelTip,
    const std::array<float, 3>& worldDirection) const noexcept {
    if (barrelBone >= rig.boneFlags.size() || !std::isfinite(scale) || scale <= 0.0f) {
        return std::nullopt;
    }
    const BuilderAimAngles angles{.yaw = turretYaw, .pitch = turretPitch,
                                  .yaw2 = turretYaw2, .pitch2 = turretPitch2};
    const auto base = applyBuilderAim(barrelBase, rig.boneFlags[barrelBone], rig, angles);
    const auto tip = applyBuilderAim(barrelTip, rig.boneFlags[barrelBone], rig, angles);
    // Translation and positive uniform scale cannot change an angle. Omit them
    // to avoid losing a short barrel's precision far from the world origin.
    const InstancePlacement orientation{
        .rotationX = rotationX, .rotationY = rotationY, .rotationZ = rotationZ};
    const auto axis = boneWorldPosition(
        {.translation = {tip[0] - base[0], tip[1] - base[1], tip[2] - base[2]}},
        orientation);
    std::array<double, 3> b{}, v{};
    for (std::size_t i = 0; i < 3; ++i) {
        if (!std::isfinite(axis[i]) || !std::isfinite(worldDirection[i])) {
            return std::nullopt;
        }
        b[i] = axis[i];
        v[i] = worldDirection[i];
    }
    const double barrelLength = std::hypot(b[0], b[1], b[2]);
    const double speed = std::hypot(v[0], v[1], v[2]);
    if (barrelLength == 0.0 || speed == 0.0) return std::nullopt;
    for (std::size_t i = 0; i < 3; ++i) {
        b[i] /= barrelLength;
        v[i] /= speed;
    }
    const double crossLength = std::hypot(b[1]*v[2] - b[2]*v[1],
                                         b[2]*v[0] - b[0]*v[2],
                                         b[0]*v[1] - b[1]*v[0]);
    const double dot = b[0]*v[0] + b[1]*v[1] + b[2]*v[2];
    return static_cast<float>(std::atan2(crossLength, dot) * 180.0 / std::numbers::pi);
}

std::vector<UnitInstance> scatterOnLand(const HeightField& field, std::size_t count,
                                        std::uint32_t seed, float scale, float minHeight) {
    std::vector<UnitInstance> instances;
    if (field.squaresX <= 0 || field.squaresZ <= 0 || count == 0) {
        return instances;
    }

    instances.reserve(count);

    // mt19937 seeded explicitly: reproducible across runs and machines, which
    // matters because these instances feed both screenshots and benchmarks.
    std::mt19937 rng{seed};
    std::uniform_real_distribution<float> alongX{0.0f, field.widthElmos()};
    std::uniform_real_distribution<float> alongZ{0.0f, field.depthElmos()};
    std::uniform_real_distribution<float> yaw{0.0f, 2.0f * std::numbers::pi_v<float>};
    // Scattered units are spread across every team rather than all wearing one
    // colour: the point of the scatter is to show what a populated map looks
    // like, and a real one is not single-army. Drawn from the same generator so
    // the whole scene stays reproducible from the seed alone.
    std::uniform_int_distribution<std::size_t> team{0, kTeamColours.size() - 1};
    // Drawn from the same generator, so a scattered crowd is desynchronised
    // reproducibly rather than by wall time.
    std::uniform_real_distribution<float> phase{0.0f, 1.0f};

    for (std::size_t placed = 0; placed < count; ++placed) {
        for (int attempt = 0; attempt < kMaxAttemptsPerInstance; ++attempt) {
            const float x = alongX(rng);
            const float z = alongZ(rng);
            const float y = field.heightAtWorld(x, z);

            if (y < minHeight) {
                continue;  // underwater; try elsewhere
            }

            instances.push_back(UnitInstance{
                .position = {{x, y, z}},
                .rotationY = yaw(rng),
                .scale = scale,
                .teamColour = teamColour(team(rng)),
                .animationPhase = phase(rng),
            });
            break;
        }
    }

    return instances;
}

std::vector<UnitInstance> atStartPositions(const HeightField& field,
                                           std::span<const mapinfo::StartPosition> positions,
                                           float scale) {
    std::vector<UnitInstance> instances;
    instances.reserve(positions.size());

    // The nth start position belongs to the nth team, which is exactly how both
    // engines read the list, so the index is the team index.
    std::size_t team = 0;
    for (const mapinfo::StartPosition& start : positions) {
        instances.push_back(UnitInstance{
            .position = {{start.x, field.heightAtWorld(start.x, start.z), start.z}},
            // Unrotated: a spawn marker facing a consistent direction reads more
            // clearly than a random one, and there is no facing data to honour.
            .rotationY = 0.0f,
            .scale = scale,
            .teamColour = teamColour(team),
            // Spread evenly around the cycle rather than left at zero. Facing
            // wants consistency; animation is the opposite — a row of bots
            // stepping in perfect time reads as one unit drawn several times.
            // Even spacing rather than random keeps this reproducible without
            // needing a generator here.
            .animationPhase = positions.empty()
                                  ? 0.0f
                                  : static_cast<float>(team)
                                        / static_cast<float>(positions.size()),
        });
        ++team;
    }

    return instances;
}

} // namespace rm
