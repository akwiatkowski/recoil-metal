// The 45-second UEF opening has a commander and its completed land factory.
if (session.window.workflow == Workflow::Orders) {
    using Kind = rm::sim::CommandKind;
    if (inputStage == 700) {
        inputFactory = inputFindSpawn("UEB0101", {});
        inputAcu = inputFindSpawn("UEL0001", {});
        if (!inputSelect(inputFactory)) return;
        window.sendKey('1', kVK_ANSI_1, {.control = true});
        nextInputStage(701);
        return;
    }
    if (inputStage == 701) {
        if (!inputSelect(inputAcu)) return;
        window.sendKey('2', kVK_ANSI_2, {.control = true});
        for (int i = 0; i < 2; ++i) {
            window.sendKey('!', kVK_ANSI_1, {.shift = true, .control = true});
        }
        const std::array pair{inputFactory, inputAcu};
        inputCheck(std::ranges::equal(controlGroups[1], pair), "group add lost or duplicated a member");
        window.sendKey('1', kVK_ANSI_1);
        inputCheck(selected.size() == 1 && selected.front() == inputAcu,
                   "mixed group did not prefer the commander");
        window.sendKey('1', kVK_ANSI_1, {.control = true, .option = true});
        window.sendKey('1', kVK_ANSI_1);
        inputCheck(selected.size() == 1 && selected.front() == inputFactory,
                   "group subtraction did not leave the factory");
        window.sendKey('@', kVK_ANSI_2, {.shift = true});
        window.sendKey('@', kVK_ANSI_2, {.shift = true});
        inputCheck(std::ranges::equal(selected, pair), "additive recall replaced or duplicated selection");
        window.sendKey('2', kVK_ANSI_2);
        inputCheck(selected.size() == 1 && selected.front() == inputAcu && units.commandInput.size() == 0,
                   "group edits changed the stored commander or issued a sim command");
        acuMoveStarted = units.store.transforms()[inputAcu.index];
        nextInputStage(702);
        return;
    }

    const auto& queue = units.store.orders()[inputAcu.index];
    const auto waypoint = [&](int dx, int dz, bool shift) {
        inputWorldClick(acuMoveStarted.x + rm::sim::Fx::fromInt(dx),
                        acuMoveStarted.z + rm::sim::Fx::fromInt(dz), rm::MouseButton::Right, shift);
    };
    if (inputStage == 702) {
        waypoint(-84, -20, false);
        expectInputCommand(Kind::Move, inputAcu);
        nextInputStage(703);
    } else if (inputStage == 703) {
        inputCheck(queue.size() == 1, "commander did not start moving");
        inputProductionId = queue.active()->payload().id;
        waypoint(80, -48, true);
        expectInputCommand(Kind::Move, inputAcu, true);
        nextInputStage(704);
    } else if (inputStage == 704) {
        inputCheck(queue.size() == 2, "queued waypoint replaced the first move");
        window.sendKey('1', kVK_ANSI_1);
        window.sendKey('q', kVK_ANSI_Q);
        nextInputStage(705);
    } else if (inputStage == 705) {
        inputCheck(selected.size() == 1 && selected.front() == inputFactory && overlays.orders
                   && orderLabels.size() == 2, "pinned overlay missed the unselected commander's route");
        inputCheck(writePng(session.window.inputAcceptancePath + ".army.png", window.capture()),
                   "army queue capture failed");
        window.sendKey('q', kVK_ANSI_Q);
        nextInputStage(706);
    } else if (inputStage == 706) {
        inputCheck(!overlays.orders && orderLabels.empty() && queue.size() == 2,
                   "unpinning left labels visible or changed the route");
        window.sendKey('2', kVK_ANSI_2);
        window.sendKey('q', kVK_ANSI_Q);
        waypoint(80, -48, true);
        nextInputStage(707);
    } else if (inputStage == 707) {
        inputCheck(queue.size() == 1 && queue.active()->payload().id == inputProductionId
                   && orderLabels.size() == 1, "waypoint cancellation removed the wrong order or label");
        waypoint(56, -68, true);
        expectInputCommand(Kind::Move, inputAcu, true);
        nextInputStage(708);
    } else {
        inputCheck(queue.size() == 2 && queue.active()->payload().id == inputProductionId
                   && orderLabels.size() == 2, "replacement waypoint did not retain the active order");
        finishWorkflow("orders");
    }
    return;
}
