                if (inputStage >= 200 && inputStage < 300) {
                    inputCheck(units.playerArmy >= 0
                        && static_cast<std::size_t>(units.playerArmy) < units.economies.size(),
                        "economy acceptance requires a seated skirmish player");
                    const auto& economy = units.economies[static_cast<std::size_t>(units.playerArmy)];
                    const auto perSecond = [](rm::sim::Mag rate) {
                        return rm::sim::magToFloat(rate) * static_cast<float>(gAppTickRate.ticksPerSecond());
                    };
                    if (inputStage == 200) {
                        inputExtractor = inputFindSpawn("UEB1103", {});
                        inputCheck(units.store.alive(inputExtractor)
                            && units.armyOf(inputExtractor.index) == units.playerArmy,
                            "start after the UEF commander's opening extractor finishes");
                        if (!inputSelect(inputExtractor)) return;
                        nextInputStage(201);
                    } else if (inputStage == 201) {
                        inputCheck(activeBuilder == inputExtractor, "extractor click did not expose its tray");
                        initialMassRate = economy.incomePerTick.mass;
                        if (!inputBuildClick("UEB1202")) return;
                        expectInputCommand(rm::sim::CommandKind::Build, inputExtractor);
                        nextInputStage(202);
                    } else if (inputStage == 202) {
                        const auto upgrading = gatherProduction(units, inputExtractor);
                        inputCheck(upgrading && upgrading->building && upgrading->queue.size() == 1
                            && uppercase(upgrading->queue.front().id) == "UEB1202"
                            && std::ranges::any_of(units.building, [&](const auto& work) {
                                return work.upgradeOf == inputExtractor && !work.finished();
                            }), "extractor click did not start an in-place T2 upgrade");
                        inputCheck(writePng(session.window.inputAcceptancePath + ".upgrading.png", window.capture()),
                                   "extractor upgrade capture failed");
                        nextInputStage(203);
                        acceptanceFastForward = true;
                    } else if (inputStage == 203) {
                        if (units.store.alive(inputExtractor)) return;
                        // No selection click after the upgrade. Income is recomputed before
                        // the replacement spawns, so read it on the following beat.
                        nextInputStage(204);
                    } else if (inputStage == 204) {
                        inputCheck(selected.size() == 1 && units.store.alive(selected.front()),
                                   "extractor upgrade lost the selection");
                        const auto replacement = selected.front();
                        const auto* def = units.catalog.def(units.store.typeAt(replacement.index));
                        inputCheck(replacement != inputExtractor && units.armyOf(replacement.index) == units.playerArmy
                            && def && uppercase(def->name) == "UEB1202" && activeBuilder == replacement,
                            "selection did not follow the upgraded extractor");
                        inputCheck(economy.incomePerTick.mass > initialMassRate,
                                   "T2 extractor did not increase actual mass income");
                        std::printf("input acceptance: UEB1103 %u:%u -> UEB1202 %u:%u selection followed, "
                                    "mass/s %.2f -> %.2f\n", inputExtractor.index, inputExtractor.generation,
                                    replacement.index, replacement.generation, perSecond(initialMassRate),
                                    perSecond(economy.incomePerTick.mass));
                        finishWorkflow("native extractor upgrade");
                    } else if (inputStage == 250) {
                        inputFactory = inputFindSpawn("UEB0101", {});
                        inputAcu = inputFindSpawn("UEL0001", {});
                        inputCheck(units.store.alive(inputFactory) && units.store.alive(inputAcu)
                            && units.armyOf(inputFactory.index) == units.playerArmy
                            && units.armyOf(inputAcu.index) == units.playerArmy,
                            "supply recovery needs the UEF hud-production.commands pre-run");
                        if (!inputSelect(inputFactory)) return;
                        nextInputStage(251);
                    } else {
                        inputCheck(units.store.alive(inputFactory), "production factory died");
                        const auto& queue = units.store.orders()[inputFactory.index].entries();
                        const auto work = std::ranges::find_if(units.building, [&](const auto& build) {
                            return build.builder == inputFactory && !build.finished();
                        });
                        const auto tankCount = [&] {
                            std::size_t count = 0;
                            for (rm::UnitIndex slot = 0; slot < units.store.slotCount(); ++slot) {
                                if (!units.store.slotAlive(slot) || units.armyOf(slot) != units.playerArmy) continue;
                                const auto* def = units.catalog.def(units.store.typeAt(slot));
                                if (def && uppercase(def->name) == "UEL0201") ++count;
                            }
                            return count;
                        };
                        if (inputStage == 261 && queue.empty()) {
                            inputCheck(work == units.building.end() && tankCount() == initialTankCount + stalledCount,
                                       "factory retired the batch without producing all remaining tanks");
                            const auto log = units.commands.all();
                            for (std::size_t i = expansionLogStart; i < log.size(); ++i) {
                                inputCheck(log[i].kind != rm::sim::CommandKind::Build
                                    || std::ranges::find(log[i].units, inputFactory) == log[i].units.end(),
                                    "factory production was reissued during recovery");
                            }
                            std::printf("input acceptance: job=%u completed all %u remaining UEL0201, queue empty\n",
                                        inputProductionId, stalledCount);
                            finishWorkflow("native energy recovery");
                            return;
                        }
                        inputCheck(queue.size() == 1 && queue.front().kind() == rm::sim::CommandKind::Build,
                                   "factory lost the active production job");
                        const auto& job = queue.front().payload();
                        if (inputStage == 251) {
                            const auto panel = gatherProduction(units, activeBuilder);
                            inputCheck(activeBuilder == inputFactory && panel && panel->building
                                && panel->queue.size() == 1 && uppercase(panel->queue.front().id) == "UEL0201"
                                && job.id != rm::kInvalidCommandId && job.remainingCount == 30
                                && work != units.building.end() && work->fundedLastTick == rm::sim::kFxOne,
                                "expected a fully funded 30-tank job at 405 seconds");
                            inputProductionId = job.id;
                            expansionLogStart = units.commands.size();
                            std::printf("input acceptance: job=%u UEL0201 count=%u fully funded at tick %d\n",
                                        job.id, job.remainingCount, matchTicks);
                            nextInputStage(252);
                            acceptanceFastForward = true;
                            return;
                        }
                        inputCheck(job.id == inputProductionId, "factory changed command ID during recovery");
                        if (inputStage == 261) return; // Finish the rest of the original stack.
                        if (inputStage == 260) {
                            if (job.remainingCount == stalledCount) return;
                            inputCheck(job.remainingCount + 1 == stalledCount && tankCount() == initialTankCount + 1,
                                       "funded job did not finish its stalled tank");
                            nextInputStage(261);
                            acceptanceFastForward = true;
                            return;
                        }
                        if (inputStage == 252 && work == units.building.end()) return;
                        inputCheck(work != units.building.end() && work->blueprintIndex == job.buildType,
                                   "active tank construction disappeared");
                        const float progress = constructionProgress(*work);
                        if (inputStage >= 254) {
                            inputCheck(job.remainingCount == stalledCount, "stalled tank changed during recovery");
                            if (inputStage < 259) {
                                inputCheck(work->paused && progress == stalledProgress,
                                           "production hold did not preserve the stalled tank");
                            }
                        }
                        const auto frame = rm::ui::frameLayout(window.uiViewport());
                        const auto click = [&](const rm::ui::Rect& rect) {
                            inputHudClick(rect.x + rect.width / 2, rect.y + rect.height / 2);
                        };
                        if (inputStage == 252) {
                            if (economy.massIsBinding || economy.stored.energy >= rm::sim::Mag::fromInt(1)
                                || work->fundedLastTick >= rm::sim::kFxOne || progress <= 0 || progress > 0.75f) return;
                            click(frame.economy);
                            nextInputStage(253);
                        } else if (inputStage == 253 || inputStage == 258) {
                            const auto row = std::ranges::find_if(econView.rows, [&](const auto& entry) {
                                return entry.members.size() == 1 && entry.members.front() == inputFactory;
                            });
                            inputCheck(econOpen && row != econView.rows.end() && row->pausable,
                                       "factory missing from the economy overlay");
                            const auto rect = rm::ui::economyWindowRect(frame, econView.rows.size());
                            const auto index = static_cast<std::size_t>(row - econView.rows.begin());
                            if (inputStage == 253) {
                                inputCheck(econView.stalling() && !econView.massBinding && !row->allPaused()
                                    && row->funded > 0 && row->funded < 1 && row->anySelected,
                                    "economy HUD did not report an energy-bound factory");
                                stalledCount = job.remainingCount;
                                stalledProgress = progress;
                                initialTankCount = tankCount();
                                initialEnergyRate = economy.incomePerTick.energy;
                                std::printf("input acceptance: job=%u remaining=%u progress=%.3f ENERGY-BOUND "
                                            "ledger=%.1f%% work=%.1f%% energy/s=%.2f\n", job.id, stalledCount,
                                            progress, econView.fundedFraction * 100, row->funded * 100,
                                            perSecond(initialEnergyRate));
                                inputCheck(writePng(session.window.inputAcceptancePath + ".stalled.png", window.capture()),
                                           "energy shortage capture failed");
                            } else {
                                inputCheck(row->allPaused(), "factory hold not visible in economy HUD");
                                click(rm::ui::econRowRect(rect, index));
                            }
                            // Hold this exact tank while the ACU banks and builds power.
                            // Without the hold the batch can advance to another tank.
                            click(rm::ui::econPauseCellRect(rect, index));
                            expectInputCommand(rm::sim::CommandKind::ToggleProduction, inputFactory);
                            click(frame.economy);
                            nextInputStage(inputStage == 253 ? 254 : 259);
                        } else if (inputStage == 254) {
                            if (inputSelect(inputAcu)) nextInputStage(255);
                        } else if (inputStage == 255) {
                            if (!inputBuildClick("UEB1101")) return;
                            inputCheck(armedOption.has_value(), "ACU generator cell did not arm placement");
                            nextInputStage(256);
                            acceptanceFastForward = true;
                        } else if (inputStage == 256) {
                            // Building throttles the ACU's own trickle. Bank the generator's
                            // energy cost first so the only power source cannot starve itself.
                            if (rm::sim::magToFloat(economy.stored.energy) < buildOptions.at(*armedOption).energyCost) return;
                            const auto& at = units.store.transforms()[inputAcu.index];
                            for (float dx : {48.0f, -48.0f, 72.0f, -72.0f}) {
                                for (float dz : {0.0f, 48.0f, -48.0f}) {
                                    const float x = rm::sim::fxToFloat(at.x) + dx;
                                    const float z = rm::sim::fxToFloat(at.z) + dz;
                                    if (!armedPlaceable({x, z})) continue;
                                    beforeGenerator = inputLiveUnits();
                                    inputWorldClick(rm::sim::fxFromFloat(x), rm::sim::fxFromFloat(z), rm::MouseButton::Left);
                                    expectInputCommand(rm::sim::CommandKind::Build, inputAcu);
                                    nextInputStage(257);
                                    acceptanceFastForward = true;
                                    return;
                                }
                            }
                            inputCheck(false, "no visible generator site near the ACU");
                        } else if (inputStage == 257) {
                            if (inputFindSpawn("UEB1101", beforeGenerator).generation == 0
                                || economy.incomePerTick.energy <= initialEnergyRate) return;
                            click(frame.economy);
                            nextInputStage(258);
                        } else if (inputStage == 259) {
                            inputCheck(activeBuilder == inputFactory && !work->paused, "factory did not resume");
                            if (progress <= stalledProgress) return;
                            inputCheck(work->fundedLastTick == rm::sim::kFxOne
                                && economy.incomePerTick.energy > initialEnergyRate
                                && economy.incomePerTick.energy >= economy.requestedLastTick.energy,
                                "generator did not sustainably fund the same tank");
                            std::printf("input acceptance: UEB1101 restored energy/s %.2f -> %.2f, "
                                        "job=%u remaining=%u progress=%.3f work=100%%\n", perSecond(initialEnergyRate),
                                        perSecond(economy.incomePerTick.energy), job.id, job.remainingCount, progress);
                            inputCheck(writePng(session.window.inputAcceptancePath + ".resumed.png", window.capture()),
                                       "production recovery capture failed");
                            nextInputStage(260);
                            acceptanceFastForward = true;
                        }
                    }
                    return;
                }
