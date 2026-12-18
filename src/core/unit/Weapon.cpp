#include "core/unit/Weapon.hpp"

#include "core/unit/BuildTree.hpp"
#include "core/unit/FaDuration.hpp"

#include "core/map/Scmap.hpp"
#include "core/sim/Movement.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <numbers>

namespace rm::unitdef {
namespace {

[[nodiscard]] float numberOr(const lua::Value& table, std::string_view key,
                             float fallback) noexcept {
    const std::optional<double> value = table.numberAt(key);
    return value ? static_cast<float>(*value) : fallback;
}

[[nodiscard]] bool containsWord(std::string_view text, std::string_view word) noexcept {
    std::size_t at = text.find(word);
    while (at != std::string_view::npos) {
        const auto isWord = [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
        };
        const bool startsWord = at == 0 || !isWord(text[at - 1]);
        const std::size_t after = at + word.size();
        const bool endsWord = after == text.size() || !isWord(text[after]);
        if (startsWord && endsWord) {
            return true;
        }
        at = text.find(word, at + 1);
    }
    return false;
}

[[nodiscard]] std::uint8_t targetBits(std::string_view caps) noexcept {
    std::uint8_t bits = 0;
    if (containsWord(caps, "Air")) {
        bits |= static_cast<std::uint8_t>(TargetLayerMask::Air);
    }
    if (containsWord(caps, "Land") || containsWord(caps, "Water")
        || containsWord(caps, "Seabed")) {
        bits |= static_cast<std::uint8_t>(TargetLayerMask::Surface);
    }
    return bits;
}

} // namespace

std::optional<BallisticArc> ballisticArcFromName(std::string_view name) noexcept {
    if (name == "RULEUBA_None") {
        return BallisticArc::None;
    }
    if (name == "RULEUBA_LowArc") {
        return BallisticArc::Low;
    }
    if (name == "RULEUBA_HighArc") {
        return BallisticArc::High;
    }
    return std::nullopt;
}

WeaponRole weaponRoleFromCategory(std::string_view category) noexcept {
    // Matched on the whole string, because the categories overlap as prefixes:
    // "Direct Fire", "Direct Fire Naval" and "Direct Fire Experimental" are three
    // different things and a `starts_with` chain would read all three as the first.
    if (category == "Death") {
        return WeaponRole::Death;
    }
    if (category == "Direct Fire" || category == "Direct Fire Naval"
        || category == "Direct Fire Experimental" || category == "Defense") {
        return WeaponRole::DirectFire;
    }
    if (category == "Anti Air") {
        return WeaponRole::AntiAir;
    }
    if (category == "Artillery") {
        return WeaponRole::Artillery;
    }
    return WeaponRole::Other;
}

int Weapon::reloadTicks(sim::TickRate rate) const noexcept {
    if (rateOfFire <= 0.0f) {
        return 1;
    }
    // Shots per second inverted into seconds between shots, then converted by the rate.
    // `TickRate::ticks` already floors at one tick, for exactly the reason this function used
    // to do so itself: a weapon whose interval rounds to zero fires every tick, which is a
    // different mechanic rather than a fast one.
    return static_cast<int>(rate.ticks(sim::seconds(1.0f / rateOfFire)));
}

BoneRef BoneRef::from(const lua::Value* value) {
    if (!value) return {};
    if (const auto name = value->asString()) return {.name = std::string{*name}};
    if (const auto index = value->asNumber(); index && *index >= 0
        && *index <= std::numeric_limits<int>::max() && std::floor(*index) == *index) {
        return {.index = static_cast<int>(*index)};
    }
    return {};
}

std::vector<Weapon> weaponsFrom(const lua::Value& weaponArray, bool airborneSource) {
    std::vector<Weapon> weapons;
    weapons.reserve(weaponArray.items.size());

    for (const lua::Value& entry : weaponArray.items) {
        // Dimensionless rather than an ogrid distance. Keep it fixed-point with the rest of
        // simulation state; `nearestProjectileTarget` clamps values at the ordinary range.
        Weapon weapon{.trackingRadius = sim::fxFromFloat(numberOr(entry, "TrackingRadius", 1.0f))};

        weapon.label = std::string{entry.stringAt("Label").value_or("")};
        // The firing sound's address in the XACT banks. `Sound { ... }` parses as a plain
        // table here; a weapon without one (or without a Fire entry) stays silent by name and
        // keeps the synthesised cue.
        if (const lua::Value* audio = entry.find("Audio")) {
            if (const lua::Value* fire = audio->find("Fire")) {
                const auto bank = fire->stringAt("Bank");
                const auto cue = fire->stringAt("Cue");
                if (bank && cue && !bank->empty() && !cue->empty()) {
                    weapon.fireSound = unitdef::Weapon::FireSound{
                        std::string{*bank}, std::string{*cue},
                        std::string{fire->stringAt("LodCutoff").value_or("")}};
                }
            }
        }
        weapon.role =
            weaponRoleFromCategory(entry.stringAt("WeaponCategory").value_or("(none)"));
        weapon.targetsProjectiles = entry.stringAt("TargetType").value_or("")
                                    == "RULEWTT_Projectile";
        if (const lua::Value* lead = entry.find("LeadTarget")) {
            weapon.leadTarget = lead->asBoolean().value_or(true);
        }
        if (const lua::Value* counted = entry.find("CountedProjectile")) {
            weapon.countedProjectile = counted->asBoolean().value_or(false);
        }
        if (const lua::Value* nuke = entry.find("NukeWeapon")) {
            weapon.nukeWeapon = nuke->asBoolean().value_or(false);
        }
        weapon.maxProjectileStorage = static_cast<int>(
            numberOr(entry, "MaxProjectileStorage", 0.0f));
        weapon.projectileId = std::string{entry.stringAt("ProjectileId").value_or("")};
        if (const std::optional<std::string_view> arc = entry.stringAt("BallisticArc")) {
            weapon.arc = ballisticArcFromName(*arc).value_or(BallisticArc::None);
        }

        // FA's source-layer table names the destination layers each weapon can hit. Aircraft
        // use the Air row; this sim collapses every other source into Surface, so surface units
        // union the remaining rows. Folding Air into those rows would broaden asymmetric caps.
        if (const lua::Value* caps = entry.find("FireTargetLayerCapsTable");
            caps != nullptr && caps->isTable()) {
            std::uint8_t bits = 0;
            weapon.targetsSubmerged = false;
            weapon.submarineSourceCaps.emplace();
            for (const lua::Field& field : caps->fields) {
                if ((field.key == "Air") != airborneSource) {
                    continue;
                }
                if (const std::optional<std::string_view> value = field.value.asString()) {
                    bits |= targetBits(*value);
                    weapon.targetsSubmerged |= containsWord(*value, "Sub");
                    if (field.key == "Water" || field.key == "Sub") {
                        (*weapon.submarineSourceCaps)[field.key == "Sub" ? 1 : 0] = {
                            static_cast<TargetLayerMask>(targetBits(*value)), containsWord(*value, "Sub")};
                    }
                }
            }
            weapon.targetLayers = static_cast<TargetLayerMask>(bits);
        }
        // The water gates (`C-321`/`C-322`). Firer-side flags compare the firer's
        // Y against its own `Physics.Elevation` datum; target-side flags apply to
        // Seabed-layer candidates only. All four default false — the corpus ships
        // 16 `AboveWaterFireOnly` and 166 `AboveWaterTargetsOnly`, zero of the
        // Below pair.
        if (const lua::Value* flag = entry.find("AboveWaterFireOnly")) {
            weapon.aboveWaterFireOnly = flag->asBoolean().value_or(false);
        }
        if (const lua::Value* flag = entry.find("BelowWaterFireOnly")) {
            weapon.belowWaterFireOnly = flag->asBoolean().value_or(false);
        }
        if (const lua::Value* flag = entry.find("AboveWaterTargetsOnly")) {
            weapon.aboveWaterTargetsOnly = flag->asBoolean().value_or(false);
        }
        if (const lua::Value* flag = entry.find("BelowWaterTargetsOnly")) {
            weapon.belowWaterTargetsOnly = flag->asBoolean().value_or(false);
        }
        std::uint8_t layers = static_cast<std::uint8_t>(weapon.targetLayers);
        if (const lua::Value* cannotGround = entry.find("CannotAttackGround");
            cannotGround != nullptr && cannotGround->asBoolean().value_or(false)) {
            layers &= ~static_cast<std::uint8_t>(TargetLayerMask::Surface);
        }
        if (const std::optional<std::string_view> disallow =
                entry.stringAt("TargetRestrictDisallow");
            disallow && containsWord(*disallow, "AIR")) {
            layers &= ~static_cast<std::uint8_t>(TargetLayerMask::Air);
        }
        weapon.targetLayers = static_cast<TargetLayerMask>(layers);

        if (const std::optional<std::string_view> allow =
                entry.stringAt("TargetRestrictOnlyAllow")) {
            weapon.targetRestrictOnlyAllow = parseCategoryTerm(*allow);
        }
        if (const std::optional<std::string_view> disallow =
                entry.stringAt("TargetRestrictOnlyDisallow")) {
            weapon.targetRestrictOnlyDisallow = parseCategoryTerm(*disallow);
        } else if (const std::optional<std::string_view> legacy =
                       entry.stringAt("TargetRestrictDisallow")) {
            // The engine field (`blueprint_layout.tsv:246`); `OnlyDisallow` occurs
            // nowhere in the corpus but stays the winner when both state one.
            weapon.targetRestrictOnlyDisallow = parseCategoryTerm(*legacy);
        }

        // `Buffs = {{ BuffType = 'STUN', ... }}` (`URL0301_unit.bp:600-610`):
        // the weapon authors a stun payload. Table entries only — a bare
        // string is not a buff list.
        if (const lua::Value* buffs = entry.find("Buffs"); buffs != nullptr) {
            for (const lua::Value& buff : buffs->items) {
                if (buff.stringAt("BuffType").value_or("") == "STUN") {
                    weapon.stunBuffed = true;
                    weapon.stunDuration = sim::seconds(static_cast<float>(
                        buff.numberAt("Duration").value_or(0.0)));
                    break;
                }
            }
        }
        weapon.damage = sim::magFromFloat(numberOr(entry, "Damage", 0.0f));
        weapon.damageType = std::string{entry.stringAt("DamageType").value_or("")};

        // Ogrids to elmos throughout, the same x8 everything else in this family takes.
        // A NEGATIVE radius appears once in the corpus and is read as a point hit: a
        // blast that pulls inward is not a thing, and clamping is honest where trusting
        // a negative radius is meaningless as a reach and would invert the containment test.
        weapon.damageRadius = sim::fxFromFloat(
            std::max(0.0f, numberOr(entry, "DamageRadius", 0.0f)) * scmap::kElmosPerOgrid);
        // `weapon.lua:GetDamageTable` defaults `DamageFriendly` to true when the
        // blueprint states nothing (`weapon.lua:290-293`); death blasts keep the
        // false default (`defaultweapons.lua:767` threads `or false`). `role` is
        // parsed above, so the death check reads the resolved category.
        // `reference/supcom-wiki/pages/weapons/Blueprint_Weapon.md:311-316`:
        // `DummyWeapon` means no C++ weapon object — purely script-driven, so
        // the death thread never fires it (every factory `DeathWeapon` states
        // it; the commanders' firing ones do not).
        if (const lua::Value* fireOnDeath = entry.find("FireOnDeath")) {
            weapon.fireOnDeath = fireOnDeath->asBoolean().value_or(false);
        }
        if (const lua::Value* dummy = entry.find("DummyWeapon")) {
            weapon.dummyWeapon = dummy->asBoolean().value_or(false);
        }
         if (const lua::Value* damageFriendly = entry.find("DamageFriendly")) {
             weapon.damageFriendly = damageFriendly->asBoolean().value_or(false);
         } else {
             weapon.damageFriendly = weapon.role != WeaponRole::Death;
         }

        weapon.maxRange = sim::fxFromFloat(numberOr(entry, "MaxRadius", 0.0f)
                                           * scmap::kElmosPerOgrid);
        weapon.minRange = sim::fxFromFloat(
            std::max(0.0f, numberOr(entry, "MinRadius", 0.0f)) * scmap::kElmosPerOgrid);

        // The firing arc, in degrees, and the height the weapon can reach across (`C-167`).
        // 180 is the schema's own default and means unrestricted — the engine skips the test
        // rather than comparing against a half-turn, so a weapon stating nothing is free to
        // fire in any direction.
        weapon.arcCentreDegrees = numberOr(entry, "HeadingArcCenter", 0.0f);
        weapon.arcRangeDegrees = numberOr(entry, "HeadingArcRange", 180.0f);
        weapon.arcCentreBrads = arcCentreBradsFromDegrees(weapon.arcCentreDegrees);
        weapon.arcRangeBrads = arcRangeBradsFromDegrees(weapon.arcRangeDegrees);
        weapon.maxHeightDifference = sim::fxFromFloat(
            std::max(0.0f, numberOr(entry, "MaxHeightDiff", 0.0f)) * scmap::kElmosPerOgrid);

        // `C-224`: the bomb-drop contract — release against the led point, not
        // the range/arc envelope. Threshold is ogrids like every radius.
        if (const lua::Value* bombDrop = entry.find("NeedToComputeBombDrop")) {
            weapon.needToComputeBombDrop = bombDrop->asBoolean().value_or(false);
        }
        weapon.bombDropThreshold = sim::fxFromFloat(
            std::max(0.0f, numberOr(entry, "BombDropThreshold", 0.0f))
            * scmap::kElmosPerOgrid);

        // What it prefers to shoot, most-wanted first. **Absent means acquire nothing**
        // (`C-156`) — the list is left empty and the sim reads that as silence, which is
        // retail's behaviour and not a parse failure.
        if (const lua::Value* priorities = entry.find("TargetPriorities")) {
            for (const lua::Value& row : priorities->items) {
                if (row.text.empty()) {
                    continue;
                }
                CategoryTerm term = parseCategoryTerm(row.text);
                if (!term.empty()) {
                    weapon.targetPriorities.push_back(std::move(term));
                }
            }
        }

        // The rings, in the same ogrids everything else is stated in.
        weapon.innerRingDamage = sim::magFromFloat(numberOr(entry, "NukeInnerRingDamage", 0.0f));
        weapon.innerRingRadius = sim::fxFromFloat(
            std::max(0.0f, numberOr(entry, "NukeInnerRingRadius", 0.0f))
            * scmap::kElmosPerOgrid);
        weapon.outerRingDamage = sim::magFromFloat(numberOr(entry, "NukeOuterRingDamage", 0.0f));
        weapon.outerRingRadius = sim::fxFromFloat(
            std::max(0.0f, numberOr(entry, "NukeOuterRingRadius", 0.0f))
            * scmap::kElmosPerOgrid);

        // `C-092`/`C-093`: `SlavedToBody` switches the candidate score to the
        // aim-direction dot product like a turret's; `TargetCheckInterval` is the
        // re-acquisition cadence after a failed scan.
        if (const lua::Value* slaved = entry.find("SlavedToBody")) {
            weapon.slavedToBody = slaved->asBoolean().value_or(false);
        }
        weapon.targetCheckIntervalSeconds =
            numberOr(entry, "TargetCheckInterval", 0.0f);

        weapon.rateOfFire = numberOr(entry, "RateOfFire", 0.0f);

        // The muzzle's bone: the turret's, or the first rack's first muzzle. A name for
        // the app to resolve against the skeleton — see Weapon::muzzleBone.
        weapon.muzzleBone = std::string{entry.stringAt("TurretBoneMuzzle").value_or("")};
        if (const auto* slaved = entry.find("RackSlavedToTurret")) {
            weapon.rackSlavedToTurret = slaved->asBoolean().value_or(false);
        }
        if (const auto* together = entry.find("RackFireTogether")) {
            weapon.rackFireTogether = together->asBoolean().value_or(false);
        }
        // Script-driven manipulator specs: turret bones and slew rates, the first
        // rack's recoil/telescope bones and distances, and animation paths. Names for
        // the app to resolve; distances as authored (mesh units — see the fields).
        weapon.turretYawBone = std::string{entry.stringAt("TurretBoneYaw").value_or("")};
        weapon.turretPitchBone = std::string{entry.stringAt("TurretBonePitch").value_or("")};
        weapon.turretYawSpeedRadPerSecond =
            std::max(0.0f, numberOr(entry, "TurretYawSpeed", 0.0f))
            * (std::numbers::pi_v<float> / 180.0f);
        weapon.turretPitchSpeedRadPerSecond =
            std::max(0.0f, numberOr(entry, "TurretPitchSpeed", 0.0f))
            * (std::numbers::pi_v<float> / 180.0f);
        // The traverse's own centre and half-range, NOT the heading arc — see the fields.
        weapon.turretYawDegrees = numberOr(entry, "TurretYaw", 0.0f);
        weapon.turretYawRangeDegrees =
            std::max(0.0f, numberOr(entry, "TurretYawRange", 0.0f));
        weapon.turretPitchDegrees = numberOr(entry, "TurretPitch", 0.0f);
        weapon.turretPitchRangeDegrees =
            std::max(0.0f, numberOr(entry, "TurretPitchRange", 0.0f));
        weapon.turretDualManipulators =
            entry.find("TurretDualManipulators") != nullptr
            && entry.find("TurretDualManipulators")->asBoolean().value_or(false);
        weapon.turretDualPitchBone =
            std::string{entry.stringAt("TurretBoneDualPitch").value_or("")};
        weapon.turretDualMuzzleBone =
            std::string{entry.stringAt("TurretBoneDualMuzzle").value_or("")};
        if (const lua::Value* racks = entry.find("RackBones");
            racks != nullptr && !racks->items.empty()) {
            weapon.racks.reserve(racks->items.size());
            for (const auto& row : racks->items) {
                auto& parsed = weapon.racks.emplace_back();
                parsed.bone = BoneRef::from(row.find("RackBone"));
                if (const auto* exits = row.find("MuzzleBones")) {
                    parsed.muzzles.reserve(exits->items.size());
                    for (const auto& exit : exits->items)
                        parsed.muzzles.push_back(BoneRef::from(&exit));
                }
            }
            const auto& first = weapon.racks.front();
            if (weapon.muzzleBone.empty() && !first.muzzles.empty())
                weapon.muzzleBone = first.muzzles.front().name;
            weapon.recoilBone = first.bone.name;
            const lua::Value& rack = racks->items.front();
            if (const lua::Value* hidden = rack.find("HideMuzzle");
                hidden != nullptr && hidden->boolean) {
                weapon.hideMuzzle = true;
            }
            weapon.telescopeBone = std::string{rack.stringAt("TelescopeBone").value_or("")};
            // Presence, not the value: `TelescopeRecoilDistance or RackRecoilDistance`
            // in Lua falls back only when the field is ABSENT — an authored zero
            // is truthy and would mean "the telescope does not slide".
            if (const lua::Value* distance = rack.find("TelescopeRecoilDistance");
                distance != nullptr) {
                weapon.telescopeDistanceMesh =
                    static_cast<float>(distance->asNumber().value_or(0.0));
            }
        }
        // Weapon-level like `RackBones`' sibling fields (`XSS0302`): the distance the
        // current rack's bone travels and how fast it returns.
        weapon.recoilDistanceMesh = numberOr(entry, "RackRecoilDistance", 0.0f);
        weapon.recoilReturnSpeedMeshPerSecond =
            std::max(0.0f, numberOr(entry, "RackRecoilReturnSpeed", 0.0f));
        // Raw seconds for the recoil-return formula — see the field. The fire
        // sequence's `WaitSeconds(MuzzleChargeDelay)` is a different consumer.
        weapon.muzzleChargeDelaySeconds =
            std::max(0.0f, numberOr(entry, "MuzzleChargeDelay", 0.0f));
        weapon.animationReload = std::string{entry.stringAt("AnimationReload").value_or("")};
        weapon.animationCharge = std::string{entry.stringAt("AnimationCharge").value_or("")};
        weapon.weaponUnpackAnimation =
            std::string{entry.stringAt("WeaponUnpackAnimation").value_or("")};
        weapon.weaponUnpackAnimationRate =
            numberOr(entry, "WeaponUnpackAnimationRate", 1.0f);
        if (const lua::Value* precedence = entry.find("WeaponUnpackAnimatorPrecedence");
            precedence != nullptr) {
            weapon.weaponUnpackAnimatorPrecedence =
                static_cast<int>(precedence->asNumber().value_or(0.0));
        }

        // Beams: `BeamLifetime` above zero is a pulsed beam, `ContinuousBeam` a held one.
        // Both deliver on fire rather than by flight.
        weapon.beamVisualLifetime = sim::fxFromFloat(numberOr(entry, "BeamLifetime", 0.0f));
        const lua::Value* continuous = entry.find("ContinuousBeam");
        weapon.beam = numberOr(entry, "BeamLifetime", 0.0f) > 0.0f
                      || (continuous != nullptr
                          && continuous->asBoolean().value_or(false));

        // The burst. `MuzzleSalvoSize` is a Lua LOOP COUNT (`:1036`), not a duration, so it is
        // taken as stated; `MuzzleSalvoDelay` is a `WaitSeconds` argument and is corrected.
        //
        // The `> 0` guard mirrors the game's own at `DefaultProjectileWeapon.lua:1130`. Without
        // it every one of the 304 weapons stating a delay of exactly zero would acquire a
        // 100 ms gap between muzzles that the game does not give them.
        weapon.burstSize = std::max(1, static_cast<int>(numberOr(entry, "MuzzleSalvoSize", 1.0f)));
        const float authoredDelay = numberOr(entry, "MuzzleSalvoDelay", 0.0f);
        if (authoredDelay > 0.0f) {
            weapon.burstDelay = faWaitSeconds(sim::seconds(authoredDelay));
        }
        // The rack-salvo FX waits (`FaDuration.hpp`: all three Lua-timed, so the
        // same `faWaitSeconds` correction as the muzzle salvo delay). Guards mirror
        // the muzzle's: a stated zero means no wait, not a one-tick wait — 377
        // weapons state `RackSalvoChargeTime = 0` and 375 state
        // `RackSalvoReloadTime = 0`, the game's idle racks.
        const float authoredCharge = numberOr(entry, "RackSalvoChargeTime", 0.0f);
        if (authoredCharge > 0.0f) {
            weapon.rackSalvoCharge = faWaitSeconds(sim::seconds(authoredCharge));
        }
        const float authoredSalvoReload = numberOr(entry, "RackSalvoReloadTime", 0.0f);
        if (authoredSalvoReload > 0.0f) {
            weapon.rackSalvoReload = faWaitSeconds(sim::seconds(authoredSalvoReload));
        }
        const float authoredTimeout = numberOr(entry, "RackReloadTimeout", 0.0f);
        if (authoredTimeout > 0.0f) {
            weapon.rackReloadTimeout = faWaitSeconds(sim::seconds(authoredTimeout));
        }

        weapon.muzzleVelocityElmosPerSecond =
            numberOr(entry, "MuzzleVelocity", 0.0f) * scmap::kElmosPerOgrid;
        weapon.projectileLifetimeSeconds = numberOr(entry, "ProjectileLifetime", 0.0f);

        // `Flare = {Category, Radius}` on the Aeon decoy defences (`C-088`). Radius is
        // ogrids like every sibling range; a missing category defaults to 'MISSILE',
        // which is what the Lua passes when the table omits it.
        if (const lua::Value* flare = entry.find("Flare")) {
            Weapon::Flare parsed;
            if (const std::optional<std::string_view> category =
                    flare->stringAt("Category")) {
                parsed.category = std::string{*category};
            }
            parsed.radiusElmos = sim::fxFromFloat(
                std::max(0.0f, numberOr(*flare, "Radius", 0.0f)) * scmap::kElmosPerOgrid);
            weapon.flare = std::move(parsed);
        }
        // `DepthCharge = {Radius}` on the smart-charge anti-torpedo weapons
        // (UES0201 `Radius = 9` ogrids). The charge diverts TORPEDO shots only —
        // the Lua hard-codes `categories.TORPEDO` — so no category is parsed.
        if (const lua::Value* depthCharge = entry.find("DepthCharge")) {
            weapon.depthChargeRadiusElmos = sim::fxFromFloat(
                std::max(0.0f, numberOr(*depthCharge, "Radius", 0.0f)) * scmap::kElmosPerOgrid);
        }


        weapon.firingToleranceBrads = firingToleranceBradsFromDegrees(
            numberOr(entry, "FiringTolerance", kDefaultFiringToleranceDegrees));

        if (const lua::Value* turreted = entry.find("Turreted")) {
            weapon.turreted = turreted->asBoolean().value_or(false);
        }
        // `C-493` (`blueprint_layout.tsv:219`, `weapon+0x48` + `0x4c`): gates the
        // reach-class score penalty in `nearestTarget` — set weapons compare
        // raw scores across reach classes.
        if (const lua::Value* autoAttack = entry.find("AutoInitiateAttackCommand")) {
            weapon.autoInitiateAttackCommand = autoAttack->asBoolean().value_or(false);
        }
        if (const lua::Value* manual = entry.find("ManualFire")) {
            weapon.manualFire = manual->asBoolean().value_or(false);
        }
        // What one manual shot costs — 5000 on every faction's OverCharge, absent on
        // ordinary guns. Energy, so no ogrid conversion.
        weapon.energyRequired = sim::magFromFloat(numberOr(entry, "EnergyRequired", 0.0f));
        // Any stated enhancement gates the weapon: which one it is does not matter
        // to an engine that builds none of them.
        weapon.enabledByEnhancement = entry.stringAt("EnabledByEnhancement").has_value();

        weapons.push_back(std::move(weapon));
    }

    return weapons;
}

} // namespace rm::unitdef
