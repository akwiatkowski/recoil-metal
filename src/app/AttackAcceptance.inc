// M1-15: unlike the product matrix, let the native Attack run to completion.
if (session.window.workflow == Workflow::Attack) {
    auto& shooter = attackProbe.shooter;
    auto& target = attackProbe.target;
    if (inputStage == 400) {
        inputCheck(units.playerArmy == 0 && units.armies.size() == 2, "expected a player duel");
        // Clear land near the SCMP_009 player start. UEL0201 has 20 ogrids of
        // vision and 18 of range: at 19 it must approach before it can fire.
        constexpr float x = 5500, z = 2800;
        constexpr float separation = 19 * rm::kSquareSize;
        const auto tank = spawnUnit(units, content, map->field, "/units/UEL0201/UEL0201_unit.bp",
                                    {x, 0, z}, units.armies[0], 0);
        const auto generator = spawnUnit(units, content, map->field, "/units/UAB1101/UAB1101_unit.bp",
                                         {x + separation, 0, z}, units.armies[1], 0);
        inputCheck(tank && generator, "could not place combat fixtures");
        shooter = *tank;
        target = *generator;
        attackProbe.startingHP = units.store.health()[target.index].current;
        nextInputStage(401);
    } else if (inputStage == 401) {
        if (!inputSelect(shooter)) return;
        // Let the selected tank's rack render before clicking its Attack cell.
        nextInputStage(402);
    } else if (inputStage == 402) {
        inputCheck(units.store.alive(target) && units.store.health()[target.index].current == attackProbe.startingHP,
                   "enemy took damage before player input");
        inputCheck(commandAvailable[2], "no Attack control");
        inputCommandClick(2);
        inputCheck(armedCommand == rm::sim::CommandKind::Attack, "Attack did not arm");
        const auto& at = units.store.transforms()[target.index];
        expectInputCommand(rm::sim::CommandKind::Attack, shooter);
        inputWorldClick(at.x, at.z, rm::MouseButton::Right, false, rm::sim::fxToFloat(at.y));
        nextInputStage(403);
    } else if (inputStage == 403) {
        const auto* order = units.store.orders()[shooter.index].active();
        inputCheck(order && order->kind() == rm::sim::CommandKind::Attack && order->target() == target,
                   "native Attack did not retain the enemy handle");
        nextInputStage(404);
    } else if (inputStage == 404) {
        inputCheck(units.store.alive(target), "missed the nonlethal damage transition");
        if (attackProbe.firstHit < 0) return;
        const auto hp = units.store.health()[target.index].current;
        inputCheck(hp < attackProbe.startingHP, "attributed damage did not reduce HP");
        std::printf("attack: %u:%u hit %u:%u at tick %d, HP %.1f -> %.1f\n", shooter.index,
            shooter.generation, target.index, target.generation, attackProbe.firstHit,
            rm::sim::magToFloat(attackProbe.startingHP), rm::sim::magToFloat(hp));
        inputCheck(writePng(session.window.inputAcceptancePath + ".hit.png", window.capture()),
                   "first hit capture failed");
        nextInputStage(405);
    } else if (inputStage == 405) {
        inputCheck(units.store.alive(shooter), "attacker died");
        if (units.store.alive(target)) return;
        inputCheck(attackProbe.killed > attackProbe.firstHit, "attacker did not receive kill credit");
        nextInputStage(406);
    } else {
        inputCheck(units.store.orders()[shooter.index].empty(), "dead target left an active order");
        std::printf("attack: target destroyed at tick %d, order retired\n", attackProbe.killed);
        finishWorkflow("attack");
    }
    return;
}
