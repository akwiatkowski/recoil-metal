// M1-10: keep the first job active, swap the next two, then cancel a
// fourth by ID. Both swapped products must actually leave the factory.
if (session.window.workflow == Workflow::Queue) {
    using Kind = rm::sim::CommandKind;
    if (inputStage == 500) {
        inputFactory = inputFindSpawn("UEB0101", {});
        if (!inputSelect(inputFactory)) return;
        inputProducts = {"UEL0201", "UEL0105", "UEL0101", "UEL0103"};
        nextInputStage(501);
        return;
    }
    const auto panel = gatherProduction(units, inputFactory);
    inputCheck(panel && activeBuilder == inputFactory, "missing factory controls");
    const auto rect = rm::ui::productionPanelRect(rm::ui::frameLayout(window.uiViewport()));
    const auto click = [&](const rm::ui::Rect& cell) {
        inputCheck(cell.width > 0, "queue action not visible");
        inputHudClick(cell.x + cell.width / 2, cell.y + cell.height / 2);
    };
    if (inputStage == 501) {
        if (productIndex < inputProducts.size()) {
            if (!inputBuildClick(inputProducts[productIndex])) return;
            expectInputCommand(Kind::Build, inputFactory, true);
            ++productIndex;
            return;
        }
        inputCheck(panel->building && panel->queue.size() == inputProducts.size(), "jobs did not queue");
        for (const auto& entry : panel->queue) productionProbeIds.push_back(entry.commandId);
        const auto page = rm::ui::productionPage(rect, panel->queue.size());
        click(rm::ui::productionAdvanceRect(rect, *panel, page, 2));
        expectInputCommand(Kind::AdvanceFactoryBuild, inputFactory);
        std::swap(productionProbeIds[1], productionProbeIds[2]);
        std::swap(inputProducts[1], inputProducts[2]);
        nextInputStage(502);
    } else if (inputStage == 502 || inputStage == 503) {
        inputCheck(std::ranges::equal(panel->queue, productionProbeIds, {},
            &rm::ui::ProductionEntry::commandId), "queue edit changed the wrong IDs");
        if (inputStage == 502) {
            inputCheck(writePng(session.window.inputAcceptancePath + ".ordered.png", window.capture()),
                       "queue capture failed");
            click(rm::ui::productionCancelRect(rect, productionProbeIds.size() - 1));
            expectInputCommand(Kind::CancelFactoryBuild, inputFactory);
            productionProbeIds.pop_back();
            inputProducts.pop_back();
            nextInputStage(503);
        } else {
            nextInputStage(504);
            acceptanceFastForward = true;
        }
    } else if (panel->queue.empty()) {
        inputCheck(!panel->building && runner.matrixBuilt.size() == inputProducts.size(),
                   "incorrect number of products completed");
        for (std::size_t i = 0; i < inputProducts.size(); ++i) {
            const auto* def = units.catalog.def(runner.matrixBuilt[i].type);
            inputCheck(def && uppercase(def->name) == inputProducts[i], "wrong completion order");
            std::printf("queue: completed %s (command %u)\n", def->name.c_str(), productionProbeIds[i]);
        }
        finishWorkflow("queue");
    }
    return;
}
