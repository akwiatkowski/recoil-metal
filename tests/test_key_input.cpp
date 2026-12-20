#include <catch2/catch_test_macros.hpp>

#include "platform/KeyInput.hpp"

#include "core/sim/Command.hpp"
#include "core/ui/CommandMode.hpp"

#include <map>
#include <string>

TEST_CASE("a character becomes one semantic event without losing event state") {
    const rm::KeyModifiers modifiers{.shift = true, .command = false, .control = true};
    const std::optional<rm::KeyEvent> event =
        rm::keyEventForCharacter('a', rm::KeyPhase::Press, true, modifiers);

    REQUIRE(event.has_value());
    CHECK(event->key == rm::Key::A);
    CHECK(event->phase == rm::KeyPhase::Press);
    CHECK(event->repeat);
    CHECK(event->modifiers.shift);
    CHECK_FALSE(event->modifiers.command);
    CHECK(event->modifiers.control);

    const std::optional<rm::KeyEvent> release =
        rm::keyEventForCharacter('a', rm::KeyPhase::Release, false, {});
    REQUIRE(release.has_value());
    CHECK(release->phase == rm::KeyPhase::Release);
    CHECK_FALSE(release->repeat);
}

TEST_CASE("the semantic vocabulary contains exactly the keys the game binds") {
    constexpr std::array<std::pair<char, rm::Key>, 29> kBindings{{
        {'\x1b', rm::Key::Escape},
        {'a', rm::Key::A},           {'d', rm::Key::D},           {'e', rm::Key::E},
        {'c', rm::Key::C},           {'i', rm::Key::I},           {'k', rm::Key::K},
        {'f', rm::Key::F},           {'g', rm::Key::G},           {'l', rm::Key::L},
        {'n', rm::Key::N},
        {'o', rm::Key::O},           {'q', rm::Key::Q},
        {'p', rm::Key::P},           {'r', rm::Key::R},           {'s', rm::Key::S},
        {'w', rm::Key::W},           {'x', rm::Key::X},           {' ', rm::Key::Space},
        {'0', rm::Key::Digit0},
        {'1', rm::Key::Digit1},      {'2', rm::Key::Digit2},      {'3', rm::Key::Digit3},
        {'4', rm::Key::Digit4},      {'5', rm::Key::Digit5},      {'6', rm::Key::Digit6},
        {'7', rm::Key::Digit7},      {'8', rm::Key::Digit8},      {'9', rm::Key::Digit9},
    }};
    for (const auto& [character, key] : kBindings) {
        CHECK(rm::keyForCharacter(character) == key);
    }
    CHECK_FALSE(rm::keyForCharacter('?').has_value());
}

TEST_CASE("control-group digits keep their numeric identity") {
    CHECK(rm::digitForKey(rm::Key::Digit0) == 0);
    CHECK(rm::digitForKey(rm::Key::Digit4) == 4);
    CHECK(rm::digitForKey(rm::Key::Digit9) == 9);
    CHECK_FALSE(rm::digitForKey(rm::Key::A).has_value());
}

TEST_CASE("control-modified keys are key contexts, not camera pan") {
    // Retail's overlay hotkeys ride Ctrl (`defaultKeyMap.lua`: Ctrl-W
    // `tog_military`, Ctrl-E `tog_defense`, Ctrl-R `tog_econ`); holding Ctrl+W
    // must toggle the overlay without pushing the camera forward. The pan poll
    // reads held keys rather than events, so the modifier gate is a pure
    // predicate over the poll-time modifiers.
    CHECK(rm::panAllowed({}));
    CHECK(rm::panAllowed({.shift = true}));
    CHECK_FALSE(rm::panAllowed({.control = true}));
    CHECK_FALSE(rm::panAllowed({.shift = true, .control = true}));
}
TEST_CASE("user key overrides remap a default binding") {
    // `C-338`: retail reads user overrides from Prefs `UserKeyMap` (key to
    // action) and `UserKeyActions` (action to console string); an override
    // replaces the default binding while unmentioned keys keep theirs.
    std::map<rm::Key, std::string> bindings{{rm::Key::E, "economy"}, {rm::Key::R, "reflections"}};
    const std::map<rm::Key, std::string> overrides{{rm::Key::E, "custom_action"}};
    rm::applyUserKeyMap(bindings, overrides);
    CHECK(bindings[rm::Key::E] == "custom_action");
    CHECK(bindings[rm::Key::R] == "reflections");
}


TEST_CASE("an issued armed command disarms unless shift queues it") {
    // `C-339`: retail's `commandmode.lua` keeps the armed command while Shift
    // is held (`issuedOneCommand` + `IsKeyDown('Shift')`) and drops it
    // otherwise; `EndCommandMode` cancels unconditionally. Our dispatch is
    // typed, so the state machine is `commandModeIssued` over the optional.
    std::optional<rm::sim::CommandKind> armed = rm::sim::CommandKind::AttackMove;

    rm::ui::commandModeIssued(armed, false);
    CHECK_FALSE(armed.has_value());

    armed = rm::sim::CommandKind::Patrol;
    rm::ui::commandModeIssued(armed, true);
    CHECK(armed == rm::sim::CommandKind::Patrol);
    // Shift-held issues chain: the command stays armed for the next click.
    rm::ui::commandModeIssued(armed, true);
    CHECK(armed == rm::sim::CommandKind::Patrol);
    rm::ui::commandModeIssued(armed, false);
    CHECK_FALSE(armed.has_value());
}
