# M1 — can a player finish a skirmish?

Use the [gate rules](milestones-acceptance.md). IDs below are M1-01 through M1-20. Reference: owned SCMP_009, Release, UEF player vs scripted Aeon, assassination, standard 1600×900 simulated 1×. No cheats, injected units or AI takeover for the human match. CLI setup is allowed; installation UX belongs to M5. Run the normal game with `mise exec -- make play BUILD=build/p0-release ARMIES=2 FACTIONS=uef,aeon`. A seeded native fixture may prove an isolated interaction, never the human match.

Use separate win and loss games. Give the player the objective, not instructions. An observer records revision, setup, time, input, visible result, confusion or help needed, and first divergence from expectation. Capture refusals as well as successes. Do not mark an unobserved action failed. All listed levels are required; one passing run is evidence, not the three-run release gate.

| ID | Required | Action → observable acceptance |
|---|---|---|
| 01 | L3 | Launch against installed archives → correct terrain and playable HUD, no fatal or missing required content. |
| 02 | L3 | Choose map, factions and opponent at launch → verify both commander identities, map and actual opponent, not only parsed arguments. |
| 03 | L3 | Start with the spawned commander → select it in the world and move by ordinary right click. |
| 04 | L3 | Select a mobile product, Move, append with Shift, Stop, then Guard → movement starts, queue appends, Stop clears, Guard retains the intended handle. |
| 05 | L3 | Zoom and pan, jump by minimap, issue a minimap move → view and destination agree with intended world positions. |
| 06 | L3 | Manually place a mass extractor on a free marker and try an invalid site → valid foundation completes, income rises, invalid site spends nothing. |
| 07 | L3 | Select a produced engineer, choose T1 power, click a site → correct generator finishes at that site. |
| 08 | L3 | Order a land factory from the ACU → see valid preview, foundation and completion; select the finished factory and open its tray. |
| 09 | L3 | Produce an engineer and combat unit through the tray → both finish, can be selected and receive orders. |
| 10 | L3 | Queue multiple products, change pending order, cancel pending and active items, clear → survivors retain identity, requested order executes, no ghost production. |
| 11 | L3 | Upgrade land factory and extractor to T2 → both finish, selection transfers, new build options or income take effect. |
| 12 | L3 | Assist construction, repair damaged ally, reclaim wreck → observe faster progress, restored HP and credited resources respectively. |
| 13 | L3 | Overcommit energy during construction, then restore supply → HUD reports shortage; same job resumes and finishes without reissue. |
| 14 | L3 | Scout into enemy territory and retreat → hidden enemies become identified in sight; no live position updates outside detection. |
| 15 | L3 | Manually order attack against a legal target → correct target takes damage and dies, order ends. Cancelling before firing is insufficient. |
| 16 | L4 | Repel an AI wave using player orders → attackers neutralized or driven off, commander survives, base remains usable. |
| 17 | L4 | Without coaching identify limiting resource, damaged unit and next queued order → answers agree with recorded state; note hesitations. |
| 18 | L4 | From ordinary start defeat the enemy commander → correct victory banner and stable result, no console intervention. |
| 19 | L3 | Leave player undefended against the script → commander dies, opposing team wins and correct banner appears. |
| 20 | L4 | Exit after verdict and launch another match → responsive fresh commander, no stale orders, resources or verdict. Process relaunch is allowed. |
