# Live 4v4 assessment — 2026-12-19

**Result: not a sustained pass.** A full sample cleared the 20 FPS target, but independent launches also produced long stalls above 1,000 living units. The fastest launch is not a reliability claim.

## Reproduction

Apple M4 Pro, 24 GiB, Release on main 9f9a9b6 plus this wave, SCMP_009, 1600×900 points at 2× backing, observer with HUD, muted. Set `RM_FA_ROOT` as in the [M1 setup](m1-evidence.md). Keep the window exposed; record desktop focus and competing load in future runs.

```sh
mise exec -- make bench-4v4 BUILD=build/p0-release
# Short repetitions: archive 4v4.csv and stdout before the next invocation.
mise exec -- make bench-4v4 BUILD=build/p0-release FRAMES=90
```

Eight scripted Aeon seats, alternating alliances, 240 UAL0201 hover tanks per army (12 columns × 20 ranks). Two opposing lines cover the central strait. 1,928 live entities including commanders at launch. This tests live simulation, effects, gathering, HUD and presentation, not a static offscreen upload, networking, FAF AI or a representative mixed-tech game. The 60 warmup frames are excluded. Timer polling may overshoot the requested sample. `cpu_ms` is the display-paced interval, not CPU utilization. GPU durations overlap it. FPS = 1,000 divided by mean interval in ms; p95 is nearest rank. Threshold: 50 ms/frame at 20 FPS.

| Run | Frames | Min live | FPS | p95 frame ms | p95 GPU ms | Frames >50 ms |
|---|---:|---:|---:|---:|---:|---:|
| timed1 | 90 | 920 | 3.0 | 1147.28 | 24.82 | 33 |
| timed2 | 93 | 1616 | 59.3 | 34.92 | 9.85 | 0 |
| timed3 | 94 | 1616 | 59.3 | 34.09 | 12.03 | 0 |
| full | 243 | 1366 | 59.2 | 33.87 | 12.34 | 0 |

Local observations: `build/m2.ItZRbL/{timed1,timed2,timed3,full}.{log,csv}`. Each recorded 2,106 shots by tick 20. The long tail of timed1 fell below the population threshold; its whole-run average is **not** a 1,000-unit-only result. But from ticks 20 to 50 it advanced from 14 to just 30 recorded frames with 1,715 to 1,436 living units. Full advanced from 32 to 210 over that same interval. A separate 90-frame sample (`dense1`) stayed above 1,030 throughout and averaged 5.2 FPS.

**Next probe:** correlate display-link delivery, occlusion, drawable waits and command-buffer completion. In timed1 the intervals near 1.1 s often recurred every third frame. Simulation work including selection follow-up peaked at 127.87 ms in ticks 71–80, but at ticks 21–50 the three ten-tick totals were only 147–160 ms each. Neither the sampled GPU times nor those tick costs alone explain the repeated second-long gaps. Test an exposed window versus an occluded one before changing render quality. Then repeat with a long mixed-unit session and confirm sustained tick rate and frame pacing.
