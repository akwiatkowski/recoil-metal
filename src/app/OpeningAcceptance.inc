// M1-06/08: no injected factory. Wait for the normal starting extractor,
// then place a second one and a land factory using only responder events.
if (session.window.workflow == Workflow::Opening) {
    const auto& economy = units.economies.at(0);
    const auto focusSite = [&] {
        window.focusOn({openingSite[0], map->field.heightAtWorld(openingSite[0], openingSite[1]),
                        openingSite[1]}, 320);
    };
    switch (inputStage) {
    case 150: {
        inputAcu = inputFindSpawn("UEL0001", {});
        inputCheck(units.store.alive(inputAcu), "opening needs a UEF commander");
        inputCheck(!units.store.alive(inputFindSpawn("UEB0101", {})), "factory already present");
        if (!units.store.alive(inputFindSpawn("UEB1103", {})) || !inputSelect(inputAcu)) return;
        nextInputStage(151);
        break;
    }
    case 151: {
        if (!inputBuildClick("UEB1103")) return;
        // Click the occupied deposit, so even snapping cannot produce a free site.
        const auto mex = inputFindSpawn("UEB1103", {});
        const auto& at = units.store.transforms()[mex.index];
        openingBank = economy.stored;
        openingIncome = economy.incomePerTick.mass;
        previewLogStart = units.commands.size();
        inputCheck(!armedPlaceable({rm::sim::fxToFloat(at.x), rm::sim::fxToFloat(at.z)}),
                   "occupied deposit advertised as valid");
        inputWorldClick(at.x, at.z, rm::MouseButton::Left);
        inputCheck(!armedOption && units.commandInput.size() == 0, "invalid site submitted work");
        nextInputStage(152);
        break;
    }
    case 152: {
        inputCheck(units.commands.size() == previewLogStart && economy.stored.mass >= openingBank.mass
                   && economy.stored.energy >= openingBank.energy, "refused deposit spent resources");
        if (!inputBuildClick("UEB1103")) return;
        const auto* deposit = nearestFreeDeposit(units, map->markers,
            rm::sim::positionOf(units.store.transforms()[inputAcu.index]));
        inputCheck(deposit != nullptr, "no free mass marker");
        openingSite = {deposit->position[0], deposit->position[2]};
        focusSite();
        nextInputStage(153);
        break;
    }
    case 153:
    case 157: {
        inputCheck(armedPlaceable(openingSite), "chosen site is blocked");
        const auto pixel = rm::worldToScreen(window.camera(), simd_make_float3(openingSite[0],
            map->field.heightAtWorld(openingSite[0], openingSite[1]), openingSite[1]),
            static_cast<float>(window.width()), static_cast<float>(window.height()));
        inputCheck(pixel.has_value(), "site behind camera");
        previewEndPixel = *pixel;
        window.sendMouseDrag((*pixel)[0], (*pixel)[1]);
        nextInputStage(inputStage + 1);
        break;
    }
    case 154:
    case 158: {
        inputCheck(ghostScratch.size() == 1 && ghostScratch.front().tint == kBuildGhostColour,
                   "expected a valid placement preview");
        const auto& pos = ghostScratch.front().instance.position;
        inputCheck(pos[0] == openingSite[0] && pos[2] == openingSite[1], "preview off site");
        beforeWorkflow = inputLiveUnits();
        expectInputCommand(rm::sim::CommandKind::Build, inputAcu);
        window.sendMouseDrag(previewEndPixel[0], previewEndPixel[1], true);
        nextInputStage(inputStage + 1);
        break;
    }
    case 155:
    case 159: {
        const auto& order = units.commands.all().back();
        inputCheck(order.targetX == rm::sim::fxFromFloat(openingSite[0])
                   && order.targetZ == rm::sim::fxFromFloat(openingSite[1]), "order missed preview");
        const bool founded = std::ranges::any_of(units.building, [&](const auto& work) {
            return work.builder == inputAcu && !work.finished() && work.position[0] == order.targetX
                && work.position[2] == order.targetZ && work.blueprintIndex == order.buildType;
        });
        if (!founded) return;
        std::printf("opening: foundation command %u at %.0f,%.0f\n",
                    static_cast<unsigned>(order.id), openingSite[0], openingSite[1]);
        nextInputStage(inputStage + 1);
        acceptanceFastForward = true;
        break;
    }
    case 156: {
        const auto mex = inputFindSpawn("UEB1103", beforeWorkflow);
        if (!units.store.alive(mex) || economy.incomePerTick.mass <= openingIncome) return;
        if (!inputBuildClick("UEB0101")) return;
        const auto type = resolveBuildable(units, content, armedPath());
        inputCheck(type.has_value(), "land factory unavailable");
        const auto& at = units.store.transforms()[inputAcu.index];
        // Sample a ring outside the ACU footprint, within a short walk.
        for (float dx : {64.f, -64.f, 96.f, -96.f}) {
            for (float dz : {0.f, 64.f, -64.f}) {
                openingSite = snapBuildSite(units, *type, {rm::sim::fxToFloat(at.x) + dx,
                                                           rm::sim::fxToFloat(at.z) + dz});
                if (!armedPlaceable(openingSite)) continue;
                focusSite();
                nextInputStage(157);
                return;
            }
        }
        inputCheck(false, "no clear land factory site");
        break;
    }
    case 160:
        inputFactory = inputFindSpawn("UEB0101", beforeWorkflow);
        if (!units.store.alive(inputFactory) || !inputSelect(inputFactory)) return;
        nextInputStage(161);
        break;
    case 161:
        inputCheck(buildWho.builder == inputFactory && std::ranges::any_of(buildOptions,
            [&](const auto& item) { return uppercase(item.id) == "UEL0105"; }),
            "completed factory did not expose its engineer");
        finishWorkflow("opening");
        break;
    }
    return;
}
