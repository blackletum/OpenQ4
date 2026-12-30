# Presentation clock ownership

Stage-one contract, 18 October 2026. Owners: HF-01/HF-02 in the
[roadmap](roadmap.md). This contract does not promote a refresh rate or change
authoritative simulation, save formats, network timestamps or demo timing.

| Clock | Production owner and units | Boundary |
| --- | --- | --- |
| Host elapsed time | `idSys::GetClockTicks` / `ClockTicksPerSecond`; monotonic fractional milliseconds | QPC on Windows and the platform monotonic implementation elsewhere. Calendar time is not an input. Integer `Sys_Milliseconds` remains the established event/scheduler boundary. |
| Scheduler (campaign tics, `com_ticNumber`) | `Common::Async`, `idCommon::GetTicTime`: tick * `GetUserCmdMSec()` | One tick every 16 ms of real time, 62.5 a second, because each one advances the campaign by 16 ms. Quake 4 ran the same way. Rendering may run between ticks. |
| Network frame deadlines | `idCommon::GetUserCmdTime`: floor(tick * 1000 / Hz), widened multiplication; `idAsyncServer`/`idAsyncClient` | 60 frames a second: deadlines alternate 16 and 17 ms. A network game still paces itself on this ladder and never reads `com_ticNumber`. Each of its frames also advances the game by 16 ms, so a network game runs at 96% of real time, the defect #315 removed from the campaign. The same correction for multiplayer is a separate change, because server, client and prediction have to move together. |
| Authoritative game | SP/MP `idGameLocal::RunFrame`, `GetMSec()` | Ordinary 60 Hz game steps remain 16 ms. Physics, scripts, event dispatch, RNG, traces and damage keep this clock. |
| Network | `idAsyncServer::RunFrame`, game frame * integer game step | Snapshot labels and duplicated usercmd labels agree with the game. Changing them to the deadline ladder accumulates 40 ms of disagreement per real second. |
| Prediction | MP prediction/game frames and acknowledged snapshot state | Draw samples cannot submit commands, replay prediction or commit a pose. A remote player's displayed pose age is the client's lead less the replay tics it re-simulates that remote for; the client advertises that budget (`net_mpRemoteExtrapolation`) and lag compensation rewinds by the age, never by a draw-time sample (MP-07). Remote bodies stay outside presentation interpolation while the local client plays, so the rewind owes them no extra presentation delay; a spectator, which fires nothing, draws them on its camera's clock. |
| Sample time of a drawn campaign frame | `PresentationSampleTime`, `idCommon::GetPresentationSampleTime` | Host milliseconds at which the frame samples motion: the clock when its scene is prepared or, while V-Sync spaces the frames, the smoothed frame start plus the usual distance from there to the scene. A headset frame and a network game always read the clock. |
| Camera, eligible roots and view weapon | SP/MP `PreparePlayerSceneForRender` | One frozen high-resolution phase over previous/current authoritative poses. The intentional delay is at most one tick; no collision extrapolation. Opt-in late look turns only the drawn first-person eye and what it holds toward unapplied input, frozen once per draw ([presentation owners](presentation-owners.md)). Alternate views, client debris and active AF poses share the same phase. |
| Skeletons | `presentationAnimationTime` | Previous time plus the rounded phase-scaled interval, clamped to the two snapshots. Integer animator API is retained. Altered tic rates/discontinuous intervals remain authoritative. |
| Materials and effects | `GetPresentationTimeMsec` | Current time plus the bounded phase-scaled game step, monotonic within an epoch. It consumes the same frozen phase as camera/root sampling. Integer renderer/effect APIs stay integer. |
| Root UI | `common->GetPresentationTime`, retained UI frame/timer ownership | Host presentation time continues through an SP menu pause; it does not advance game scripts. World-GUI semantics remain UI-09/HF-06 work. |
| Audio | Sound-world time, pause and sound-system sample clock | Sound is not advanced by presentation sampling. Cinematic skip explicitly carries sound time forward. AUD-02 owns audible lifecycle qualification, including Arena's known pause gap. |
| Capture/demo | Session render-demo, game/network-demo and AVI clocks | Game demo/timedemo presentation bypasses remain. Capture uses engine render targets, not wall-clock screenshots; deterministic demo semantics are unchanged. |
| XR pose/display | OpenXR `predictedDisplayTime` | Runtime-domain time for `xrLocate*` and frame submission only. It is not numerically compared with QPC/host ticks. |
| XR smooth turn | `PresentationFrameDelta` sampled after successful wait/begin | Host elapsed seconds, clamped to 0..0.1; first frame/restart/frequency changes seed zero. No millisecond truncation; no assumed XrTime conversion. |

## Pause, time scale and discontinuities

Ordinary SP menu pause and `g_stopTime` hold the authoritative scene: phase 1,
material time equal to game time. Resume reanchors the transient phase. SP slow
motion retains the normal usercmd cadence while using a smaller integer game
step. Its altered animation cadence still selects the authoritative skeletal
fallback. Accelerated time and other altered scheduler rates retain their
existing behavior; this change does not claim smooth animation at arbitrary
tic rates.

Competitive pause and the Arena tableau/menu freeze use the existing MP
`ThinkMatchPaused`/deadline rebasing path while network/game labels advance.
They are not an SP stop-time switch. The existing draw admission and effect
owners remain authoritative; audio pause parity belongs to AUD-02/MP-04.

The shared `PresentationClock` predicts a real tick boundary from each game
delta rather than reanchoring to every late draw. Early observations correct
immediately. A late one is expected, since a draw sees a tick up to a frame after
it ran and that lag sweeps through its range whenever the display rate is not a
multiple of the tick rate. So only the least lag of each 32-tick window is made
up, at most 1 ms per tick; following every lag pulled the phase back and forth
several times a second. A reseed also empties the window. Long stalls with
an unchanged game sample saturate at phase 1 instead of periodically cycling
back to phase 0. More than four catch-up ticks, map/restore time reversal,
backwards host time or a changed rate/step reset the transient epoch. All game
delta arithmetic is widened before subtraction, so signed clock wrap does not
overflow this policy. Material output saturates at the integer boundary until
the next epoch rather than overflowing it. This is not a global repair of the
engine's other 32-bit timestamp users.

When a campaign frame samples matters as much as the phase, and it depends on what
spaces the frames. A frame shown as soon as it is ready is late by whatever its
tick took, so it samples the clock when its scene is prepared. That covers V-Sync
off (the default), `r_vrr`, and any cap or load that keeps the frames below the
rate V-Sync allows, where a display with a variable rate the engine was not told
about may show them when they are ready. Under V-Sync at that rate the display
spaces the frames. A tick then delays nothing that is seen, and a driver may wait
before the sample in one frame and after it in the next, so reading the clock put
those milliseconds into the motion. There `PresentationSampleTime` follows the
frame starts: it corrects a fifth of each error, stays within 2 ms or a quarter of
a frame of the frame's own start, and adds the mean distance from start to scene,
so drawn poses are on average as old as before. A frame more than half an interval
off is a stall, a load or a missed refresh: the sample is at that frame's start at
once, and twice running the interval itself is replaced. The rule decides from the
smoothed interval, which has to be within 0.5% of the refreshes V-Sync waits for,
and changes over across 32 frames, so neither the change nor a doubtful rate shows
as a step. The sample never runs backwards and the phase still cannot pass the
newest tick. In VR the clock is read, as the headset releases a frame after it
began.

In the campaign only the drawing teaches the phase clock when a tick began:
`PreparePlayerSceneForRender` takes the one sample that moves the anchor, the lag
window and the last observed time. The game asks inside a tick as well, because the
player's think calculates the render view, and there are requests from outside a
prepared scene. All of those only read (`PresentationClock::Read`). They get the
phase from the anchor carried forward by the ticks since, 0 where the next drawing
will start over (no drawing yet, a load, more than four ticks without one, as in a
skipped cutscene) and 1 while the menu holds the scene. The first observation of a
tick is what the clock believes, so a request inside it must not count: where a
driver waits for V-Sync before the scene is sampled, it comes 13 ms before the
drawing at 60 fps. Every tick then seemed that much too early, the picture stood at
the newest one for much of the 0.4 s beat and jumped at its end. Material time read
that way and drawn never runs behind the other. In a network game every request
still teaches the clock.

No answer for the sample time may be kept for the rest of the frame either: without
V-Sync the drawing would get the time at which the tick asked. Every request gets
the clock instead or, under V-Sync, the frame's one planned time, and the usual
distance is measured to the frame's last request, which is the drawing's.

Known limit: one frame start a refresh out of line looks like a stall to this rule.
At two refreshes a frame that is just about half an interval, both when the start
strays and when the next one is back in place, so the rule often takes the interval
for changed as well. It then returns to the clock and needs 32 frames to leave it.
OpenGL at 120 fps on a 240 Hz display, with V-Sync waiting for two refreshes, showed
such starts in up to a tenth of the frames, although the images themselves were
evenly spaced. The step between two drawn frames therefore still varied by 18%
there (median of ten runs), against 26% with 60 ticks a second and the clock, and
31% with 62.5 ticks and the clock. Recognizing a single stray start and keeping the
old rhythm would lower that further.

Network games keep both former rules, the clock and the lag made up on every tick.
Their own change has to drop the `isMultiplayer` cases in
`GetPresentationTicFraction` and `GetPresentationTimeMsec` and the `lagWindow`
argument, besides the pace itself.

`PreparePlayerSceneForRender` freezes `presentationClockSample` before camera,
entity, weapon and material consumers run. `EndPresentationSceneForRender`
releases it, including multiplayer early exits. No clock policy state is saved
or transmitted. HF-03 through HF-05 added draw-only owners for late look,
alternate views, client debris and AF poses on this clock; their contract,
remaining exclusions (remote actors, angular joint modifiers, fractures) and
evidence are in [presentation owners](presentation-owners.md).

## Regression evidence

`openq4-presentation-clock` compiles the production policy and exercises
submillisecond samples, even 16 ms and exact 16/17 ms deadlines, one million ticks, 30/60/120/
144/165/240/360/997 Hz sampling, jitter, catch-up, missed ticks, game/host wrap,
pause/resume, slow steps, resets and XR deltas. It also plays frames
paced by a cap, by a V-Sync wait in the swap and by one on either side of the
sample, compares the drawn position with the time each frame is shown, and runs
stalls, loads, rate changes and V-Sync being switched. Frames with no tick, one or
more ask before, inside and after them; without V-Sync the answers have to equal
the clock exactly, and the phase clock has to be the one that only the drawing ever
asked. Network games are held to a copy of their former rule, also right after a
campaign. A synthetic authoritative event
ledger is identical across presentation caps; it is a policy test, not a claim
to replay the entire game.

`ui_retained_pause.py` compiles the actual SP clock methods against a deterministic
clock and renderer recorder, including repeated reads of a frozen scene and a
request inside a tick long before the drawing.
The recovered `presentation_interpolation_contract.py` protects both in-tree
games' presentation-only ownership, restoration and admission paths. Its old
Python copies of clock algorithms were removed in favor of the native policy
test. Runtime results and exact workload identities are recorded in the
[baseline evidence](baseline-evidence.md); physical motion/latency and real XR
comfort remain separate qualification gates.

`presentation_clock_ownership.py` additionally compiles the actual `idCommon`
scheduler methods and the current SP/MP/server timestamp update expressions.
One million ticks keep SP, MP and snapshot labels identical at 16 ms while
network deadlines follow their own 16/17 ms ladder, which records how network
games run today and is not a target. It also runs the production
`Async` for a minute of real time and counts 3,750 campaign ticks, so that game
time keeps up with the clock, and checks how long automatic fire then takes. This
tests those production boundaries, with the rest of the game intentionally
outside the fixture.

The final live Air Defense 1 SP and Q4DM1 MP controls record 256 buffered samples
each, including the exact frozen fractional host sample, game step, scheduler
rate and phase. Both retain monotonic host samples, bounded phase and 16 ms game
labels. Diagnostics preserve their original `rt/t/f` prefix and add
`hrt/step/hz/phase` (`hz` is 62.5 in the campaign, 60 in a network game). `hrt` is
when the draw was prepared and `sampled`, at the end, what its motion was sampled
at; the first observation is not a serialized clock anchor for
complete offline replay. Logs and hashes are in the baseline evidence index.
