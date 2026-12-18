// M1-12: one funded factory job, then a firefight in the same engineer's reach.
if (session.window.workflow == Workflow::Engineering) {
    using Kind = rm::sim::CommandKind;
    using rm::sim::Mag;
    using rm::sim::magToFloat;
    // East of the SCMP_009 player start, outside commander weapon range:
    // ACU overkill could vaporize the light bot instead of leaving a wreck.
    constexpr float x = 5740, z = 2800;
    const auto& economy = units.economies.at(0);
    const auto& tank = attackProbe.target;
    const auto& enemy = attackProbe.shooter;
    const auto clickUnit = [&](rm::sim::UnitId id) {
        const auto& at = units.store.transforms()[id.index];
        inputWorldClick(at.x, at.z, rm::MouseButton::Right, false, rm::sim::fxToFloat(at.y));
    };
    const auto checkOrder = [&](Kind kind, rm::sim::UnitId target) {
        const auto* order = units.store.orders()[inputEngineer.index].active();
        inputCheck(order && order->kind() == kind && order->target() == target,
                   "engineer lost the clicked order or target at stage " + std::to_string(inputStage));
    };
    if (inputStage == 600) {
        inputCheck(units.playerArmy == 0 && units.armies.size() == 2, "expected a player duel");
        // Let the normal opening finish spending before measuring the bank. The
        // extra store leaves room for both the wreck and ongoing extractor income.
        if (!units.store.alive(inputFindSpawn("UEB1103", {}))) return;
        const auto factory = spawnUnit(units, content, map->field, "/units/UEB0101/UEB0101_unit.bp",
                                       {x - 48, 0, z}, units.armies[0], 0);
        const auto engineer = spawnUnit(units, content, map->field, "/units/UEL0105/UEL0105_unit.bp",
                                        {x, 0, z}, units.armies[0], 0);
        const auto storage = spawnUnit(units, content, map->field, "/units/UEB1106/UEB1106_unit.bp",
                                       {x - 112, 0, z}, units.armies[0], 0);
        inputCheck(factory && engineer && storage, "could not place engineering fixtures");
        inputFactory = *factory;
        inputEngineer = *engineer;
        nextInputStage(601);
    } else if (inputStage == 601) {
        if (inputSelect(inputFactory)) nextInputStage(602);
    } else if (inputStage == 602) {
        if (!inputBuildClick("UEL0105")) return;
        beforeProduct = inputLiveUnits();
        expectInputCommand(Kind::Build, inputFactory, true);
        nextInputStage(603);
    } else if (inputStage <= 606) {
        const auto* job = units.store.orders()[inputFactory.index].active();
        inputCheck(job && job->kind() == Kind::Build && job->payload().id != rm::kInvalidCommandId,
                   "factory lost the engineer job");
        const auto work = std::ranges::find_if(units.building, [&](const auto& build) {
            return build.builder == inputFactory && !build.finished();
        });
        if (inputStage == 603 && work == units.building.end()) return;
        inputCheck(work != units.building.end() && work->blueprintIndex == job->payload().buildType
                   && work->fundedLastTick == rm::sim::kFxOne && !work->paused,
                   "production sample was not fully funded");
        if (inputStage == 603) {
            if (!inputSelect(inputEngineer)) return;
            inputProductionId = job->payload().id;
            engineering.sampleRemaining = work->buildTimeRemaining;
            nextInputStage(604);
            return;
        }
        inputCheck(job->payload().id == inputProductionId, "Assist replaced the production job");
        const int ticks = matchTicks - stageStarted;
        if (inputStage == 604) {
            inputCheck(work->assistPerTick == Mag{}, "baseline already had an assistant");
            if (ticks < 5) return;
            engineering.soloTicks = ticks;
            engineering.soloWork = engineering.sampleRemaining - work->buildTimeRemaining;
            inputCheck(engineering.soloWork > Mag{}, "factory made no unassisted progress");
            inputCommandClick(9);
            inputCheck(armedCommand == Kind::Assist, "Assist did not arm");
            expectInputCommand(Kind::Assist, inputEngineer);
            clickUnit(inputFactory);
            nextInputStage(605);
        } else {
            checkOrder(Kind::Assist, inputFactory);
            if (inputStage == 605) {
                if (work->assistPerTick == Mag{}) return;
                engineering.sampleRemaining = work->buildTimeRemaining;
                nextInputStage(606);
                return;
            }
            inputCheck(work->assistPerTick > Mag{}, "engineer stopped lending build power");
            if (ticks < 5) return;
            // Measure actual work, not the advertised rates. AppKit can skip a frame.
            const Mag assisted = engineering.sampleRemaining - work->buildTimeRemaining;
            inputCheck(assisted.raw() * engineering.soloTicks > engineering.soloWork.raw() * ticks,
                       "assisted progress per tick did not beat the same job unassisted");
            std::printf("engineering: job=%u UEL0105 fully funded, solo %.2f work/%d ticks, "
                        "assisted %.2f work/%d ticks\n", inputProductionId, magToFloat(engineering.soloWork),
                        engineering.soloTicks, magToFloat(assisted), ticks);
            inputCheck(writePng(session.window.inputAcceptancePath + ".assisted.png", window.capture()),
                       "Assist capture failed");
            nextInputStage(607);
        }
    } else if (inputStage == 607) {
        checkOrder(Kind::Assist, inputFactory);
        if (const auto* job = units.store.orders()[inputFactory.index].active()) {
            inputCheck(job->payload().id == inputProductionId, "factory changed jobs before completion");
            return;
        }
        const auto product = inputFindSpawn("UEL0105", beforeProduct);
        inputCheck(units.store.alive(product) && units.armyOf(product.index) == units.playerArmy,
                   "assisted job retired without producing an engineer");
        // Assist is a standing order, unlike Repair and Reclaim.
        expectInputCommand(Kind::Stop, inputEngineer);
        inputCommandClick(4);
        nextInputStage(608);
    } else if (inputStage == 608) {
        inputCheck(units.store.orders()[inputEngineer.index].empty(), "Stop did not retire Assist");
        std::printf("engineering: job=%u complete, Assist stopped\n", inputProductionId);
        // Both guns are in range. The tank is the closest target and has no
        // regeneration; its opponent's wreck and the tank both fit in build reach.
        const auto ally = spawnUnit(units, content, map->field, "/units/UEL0201/UEL0201_unit.bp",
                                    {x + 32, 0, z - 16}, units.armies[0], 0);
        const auto hostile = spawnUnit(units, content, map->field, "/units/UAL0106/UAL0106_unit.bp",
                                       {x + 32, 0, z + 16}, units.armies[1], rm::sim::kBradHalfTurn);
        inputCheck(ally && hostile, "could not place combat fixtures");
        attackProbe.target = *ally;
        attackProbe.shooter = *hostile;
        attackProbe.startingHP = units.store.health()[tank.index].current;
        nextInputStage(609);
    } else if (inputStage == 609) {
        inputCheck(units.store.alive(tank), "repair target died in combat");
        if (units.store.alive(enemy)) return;
        engineering.damagedHP = units.store.health()[tank.index].current;
        inputCheck(attackProbe.firstHit >= 0 && engineering.damagedHP < attackProbe.startingHP,
                   "Aeon attacker did not damage the repair target");
        for (rm::UnitIndex slot = 0; slot < units.features.size(); ++slot) {
            if (!units.features.slotAlive(slot)) continue;
            const auto& wreck = units.features.all()[slot];
            // The attacker can move before death. Identify the only Aeon
            // light bot by owner and type, then click its actual wreck site.
            const auto* def = units.catalog.def(wreck.fromType);
            if (wreck.armyIndex != units.armies[1].index || !def || def->name != "UAL0106") continue;
            engineering.wreck = units.features.idAt(slot);
            break;
        }
        inputCheck(units.features.find(engineering.wreck), "combat left no Aeon wreck");
        inputCheck(writePng(session.window.inputAcceptancePath + ".damaged.png", window.capture()),
                   "combat damage capture failed");
        inputCommandClick(8);
        inputCheck(armedCommand == Kind::Repair, "Repair did not arm");
        expectInputCommand(Kind::Repair, inputEngineer);
        clickUnit(tank);
        nextInputStage(610);
    } else if (inputStage == 610) {
        checkOrder(Kind::Repair, tank);
        nextInputStage(611);
    } else if (inputStage == 611) {
        inputCheck(units.store.alive(tank), "repair target died");
        if (!units.store.orders()[inputEngineer.index].empty()) {
            checkOrder(Kind::Repair, tank);
            return;
        }
        const auto& hp = units.store.health()[tank.index];
        inputCheck(hp.current == hp.maximum && hp.current > engineering.damagedHP,
                   "Repair retired before restoring the tank");
        std::printf("engineering: %u:%u hit %u:%u at tick %d, HP %.1f -> %.1f -> %.1f, Repair retired\n",
                    enemy.index, enemy.generation, tank.index, tank.generation, attackProbe.firstHit,
                    magToFloat(attackProbe.startingHP), magToFloat(engineering.damagedHP), magToFloat(hp.current));
        const auto* wreck = units.features.find(engineering.wreck);
        inputCheck(wreck && wreck->massRemaining > Mag{}, "combat wreck has no reclaimable mass");
        engineering.wreckMass = wreck->massRemaining;
        engineering.storedMass = economy.stored.mass;
        engineering.generatedMass = economy.generatedLifetime.mass;
        inputCheck(engineering.storedMass + engineering.wreckMass < economy.storage.mass,
                   "not enough spare storage for the wreck");
        inputCommandClick(11);
        inputCheck(armedCommand == Kind::Reclaim, "Reclaim did not arm");
        expectInputCommand(Kind::Reclaim, inputEngineer);
        inputWorldClick(wreck->at[0], wreck->at[2], rm::MouseButton::Right);
        nextInputStage(612);
    } else {
        inputCheck(economy.usageLastTick.mass == Mag{} && economy.stored.mass < economy.storage.mass,
                   "spending or overflow confounded reclaim credit");
        if (inputStage == 612) {
            checkOrder(Kind::Reclaim, engineering.wreck);
            inputCheck(writePng(session.window.inputAcceptancePath + ".reclaim.png", window.capture()),
                       "Reclaim capture failed");
            nextInputStage(613);
            return;
        }
        if (!units.store.orders()[inputEngineer.index].empty()) {
            checkOrder(Kind::Reclaim, engineering.wreck);
            return;
        }
        inputCheck(!units.features.find(engineering.wreck), "Reclaim retired with the wreck still present");
        const Mag income = economy.generatedLifetime.mass - engineering.generatedMass;
        const Mag credit = economy.stored.mass - engineering.storedMass - income;
        inputCheck(credit == engineering.wreckMass, "net stored mass did not equal the wreck's value");
        std::printf("engineering: wreck %u:%u gone, mass %.3f -> %.3f of %.3f, income %.3f, "
                    "reclaimed %.3f, Reclaim retired\n", engineering.wreck.index, engineering.wreck.generation,
                    magToFloat(engineering.storedMass), magToFloat(economy.stored.mass),
                    magToFloat(economy.storage.mass), magToFloat(income), magToFloat(credit));
        finishWorkflow("engineering");
    }
    return;
}
