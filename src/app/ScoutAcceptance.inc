                if (inputStage >= 300 && inputStage < 400) {
                    // Across Seton's isthmus toward the Aeon start. Both aircraft are
                    // unarmed: neither combat nor a kill can account for losing sight.
                    using Point = std::array<float, 2>;
                    constexpr Point home{4344, 3880}, lookout{3408, 4872};
                    constexpr Point enemyPost{3344, 4896}, flank{3168, 4896};
                    auto& scout = inputProduct;
                    auto& enemy = inputAttackTarget;
                    if (inputStage == 300) {
                        inputCheck(units.playerArmy == 0 && units.armies.size() == 2
                            && units.viewingAlliance() != UnitScene::kNoAlliance,
                            "scouting requires a two-army skirmish with player intel");
                        const auto ours = spawnUnit(units, content, map->field,
                            "/units/UEA0101/UEA0101_unit.bp", {home[0], 0, home[1]}, units.armies[0], 0);
                        const auto theirs = spawnUnit(units, content, map->field,
                            "/units/UAA0101/UAA0101_unit.bp", {enemyPost[0], 0, enemyPost[1]}, units.armies[1], 0);
                        inputCheck(ours && theirs, "could not spawn the UEF and Aeon air scouts");
                        scout = *ours;
                        enemy = *theirs;
                        nextInputStage(301);
                        return;
                    }

                    inputCheck(units.store.alive(scout) && units.store.alive(enemy), "scout fixture died");
                    const auto& at = units.store.transforms()[scout.index];
                    const auto& hostile = units.store.transforms()[enemy.index];
                    const auto checkEnemy = [&](bool seen) {
                        // Read the player's actual frame, not a second projection of sim state.
                        const auto& contacts = units.contactScratch;
                        const auto contact = std::ranges::find(contacts, enemy, &rm::sim::Contact::unit);
                        const bool drawn = std::ranges::any_of(units.drawSlotOf, [&](const auto& slots) {
                            return std::ranges::find(slots, enemy.index) != slots.end();
                        });
                        const bool pip = std::ranges::any_of(minimapPips, [&](const auto& marker) {
                            return marker.worldX == rm::sim::fxToFloat(hostile.x)
                                && marker.worldZ == rm::sim::fxToFloat(hostile.z);
                        });
                        if (seen) {
                            inputCheck(contact != contacts.end() && contact->kind == rm::sim::ContactKind::Seen
                                && contact->x == hostile.x && contact->z == hostile.z && drawn && pip,
                                "scout did not identify the enemy at its true position in view and minimap");
                        } else {
                            inputCheck(contact == contacts.end() && !drawn && !pip,
                                "out-of-sight enemy leaked into player contacts, world or minimap");
                        }
                    };
                    const auto mapClick = [&](Point site, rm::MouseButton button) {
                        const auto layout = rm::ui::minimapLayout(rm::ui::frameLayout(window.uiViewport()));
                        const auto point = rm::ui::worldToMinimap(layout, map->field.widthElmos(),
                            map->field.depthElmos(), site[0], site[1]);
                        inputHudClick(point[0], point[1], button);
                    };
                    const auto& camera = window.camera();
                    const auto moveScout = [&](Point site) {
                        const auto before = units.commandInput.size();
                        const auto view = camera.target;
                        expectInputCommand(rm::sim::CommandKind::Move, scout);
                        mapClick(site, rm::MouseButton::Right);
                        inputCheck(units.commandInput.size() == before + 1 && simd_distance(view, camera.target) == 0,
                            "minimap right click must issue exactly one Move without jumping the camera");
                    };
                    const auto nearSite = [](rm::sim::Fx x, rm::sim::Fx z, Point site, float tolerance) {
                        return std::hypot(rm::sim::fxToFloat(x) - site[0], rm::sim::fxToFloat(z) - site[1])
                            <= tolerance;
                    };
                    if (inputStage == 301) {
                        if (!inputSelect(scout)) return;
                        checkEnemy(false);
                        const float x = static_cast<float>(window.width()) / 2;
                        const float y = static_cast<float>(window.height()) / 2;
                        const auto start = camera.target;
                        const float pan = 80 * camera.elmosPerPoint(2 * y);
                        window.sendMouseDrag(x, y, false, true);
                        window.sendMouseDrag(x - 80, y, false, true);
                        window.sendMouseDrag(x - 80, y, true, true);
                        const auto right = simd_make_float3(std::cos(camera.yaw), 0, -std::sin(camera.yaw));
                        inputCheck(simd_distance(camera.target, start + right * pan) < 0.1f,
                            "Shift-drag did not pan by the requested ground distance");
                        const auto panned = camera.target;
                        const float distance = camera.distance;
                        window.sendScroll(6);
                        inputCheck(camera.distance < distance, "native wheel did not zoom in");
                        const float zoom = camera.distance;
                        mapClick(enemyPost, rm::MouseButton::Left);
                        const auto jump = simd_make_float3(enemyPost[0],
                            map->field.heightAtWorld(enemyPost[0], enemyPost[1]), enemyPost[1]);
                        inputCheck(simd_distance(camera.target, jump) < 0.1f && camera.distance == zoom
                            && selected.size() == 1 && selected.front() == scout,
                            "minimap jump missed the enemy post or changed zoom or selection");
                        std::printf("input acceptance: Shift-pan %.1f,%.1f -> %.1f,%.1f; wheel %.1f -> %.1f; "
                            "minimap jump %.1f,%.1f PASS\n", start.x, start.z, panned.x, panned.z,
                            distance, zoom, camera.target.x, camera.target.z);
                        nextInputStage(302);
                    } else if (inputStage == 302) {
                        checkEnemy(false);
                        std::printf("input acceptance: UAA0101 hidden at %.1f,%.1f before scouting\n",
                            rm::sim::fxToFloat(hostile.x), rm::sim::fxToFloat(hostile.z));
                        moveScout(lookout);
                        nextInputStage(303);
                    } else if (inputStage == 303 || inputStage == 305) {
                        const auto* order = units.store.orders()[scout.index].active();
                        const Point site = inputStage == 303 ? lookout : home;
                        inputCheck(order && order->kind() == rm::sim::CommandKind::Move
                            && nearSite(order->targetX(), order->targetZ(), site, 0.1f),
                            "accepted minimap Move has the wrong world destination");
                        std::printf("input acceptance: UEA0101 minimap right click %.1f,%.1f -> Move %.2f,%.2f\n",
                            site[0], site[1], rm::sim::fxToFloat(order->targetX()), rm::sim::fxToFloat(order->targetZ()));
                        nextInputStage(inputStage + 1);
                    } else if (inputStage == 304 || inputStage == 306) {
                        if (!units.store.orders()[scout.index].empty() || units.store.motion()[scout.index].airborne) return;
                        const bool outbound = inputStage == 304;
                        inputCheck(nearSite(at.x, at.z, outbound ? lookout : home, 1.0f),
                            "scout landed away from its minimap order");
                        checkEnemy(outbound);
                        std::printf("input acceptance: tick %d UEA0101 landed %.2f,%.2f; UAA0101 %s at %.1f,%.1f PASS\n",
                            matchTicks, rm::sim::fxToFloat(at.x), rm::sim::fxToFloat(at.z), outbound ? "Seen" : "hidden",
                            rm::sim::fxToFloat(hostile.x), rm::sim::fxToFloat(hostile.z));
                        if (outbound) {
                            inputCheck(writePng(session.window.inputAcceptancePath + ".seen.png", window.capture()),
                                "scouting contact capture failed");
                            moveScout(home);
                            nextInputStage(305);
                        } else {
                            // Only the opponent is scripted. Leave the camera over its post
                            // and check the player's contacts throughout the enemy's flight.
                            inputCheck(nearSite(hostile.x, hostile.z, enemyPost, 1.0f), "enemy left its post prematurely");
                            expectInputCommand(rm::sim::CommandKind::Move, enemy);
                            inputCheck(issueMove(units, enemy, playerDriving(units, units.armyOf(enemy.index)),
                                static_cast<rm::TickIndex>(matchTicks), rm::sim::fxFromFloat(flank[0]),
                                rm::sim::fxFromFloat(flank[1])), "enemy fixture Move refused");
                            nextInputStage(307);
                        }
                    } else if (inputStage == 307) {
                        checkEnemy(false);
                        if (!units.store.orders()[enemy.index].empty() || units.store.motion()[enemy.index].airborne) return;
                        inputCheck(nearSite(hostile.x, hostile.z, flank, 1.0f), "hidden enemy never reached its flank");
                        std::printf("input acceptance: UAA0101 moved unseen %.1f,%.1f -> %.2f,%.2f; "
                            "no contact, mesh or minimap pip PASS\n", enemyPost[0], enemyPost[1],
                            rm::sim::fxToFloat(hostile.x), rm::sim::fxToFloat(hostile.z));
                        finishWorkflow("scout");
                    }
                    return;
                }
