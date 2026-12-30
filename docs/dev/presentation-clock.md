# Presentation clock ownership

Stage-one contract, 18 October 2026; the pace of the campaign and of network
games followed in December (#315). Owners: HF-01/HF-02 in the
[roadmap](roadmap.md). This contract does not promote a refresh rate or change
the game step, save formats or network packets.

| Clock | Production owner and units | Boundary |
| --- | --- | --- |
| Host elapsed time | `idSys::GetClockTicks` / `ClockTicksPerSecond`; monotonic fractional milliseconds | QPC on Windows and the platform monotonic implementation elsewhere. Calendar time is not an input. Integer `Sys_Milliseconds` remains the established event/scheduler boundary. |
| Scheduler (campaign tics, `com_ticNumber`) | `Common::Async`, `idCommon::GetTicTime`: tick * `GetUserCmdMSec()` | One tick every 16 ms of real time, 62.5 a second, because each one advances the campaign by 16 ms. Quake 4 ran the same way. Rendering may run between ticks. |
| Network frame deadlines | `idAsyncServer::RunFrame`, `idAsyncClient::RunFrame`: a frame when `gameTimeResidual` (and a client's `clientPredictTime`) holds `GetUserCmdMSec()` | One frame every 16 ms of real time, as in the campaign and in Quake 4, on every host, client and dedicated server. Up to protocol 2.44 the deadlines alternated 16 and 17 ms, 60 frames a second, and every match ran at 96% of real time (#315). A network game never reads `com_ticNumber`. |
| Authoritative game | SP/MP `idGameLocal::RunFrame`, `GetMSec()` | Ordinary 60 Hz game steps remain 16 ms. Physics, scripts, event dispatch, RNG, traces and damage keep this clock. |
| Network | `idAsyncServer::RunFrame`, game frame * integer game step | Snapshot labels and duplicated usercmd labels agree with the game and with the real time a frame takes. |
| Prediction | MP prediction/game frames and acknowledged snapshot state | Draw samples cannot submit commands, replay prediction or commit a pose. A remote player's displayed pose age is the client's lead less the replay tics it re-simulates that remote for; the client advertises that budget (`net_mpRemoteExtrapolation`) and lag compensation rewinds by the age, never by a draw-time sample (MP-07). Remote bodies stay outside presentation interpolation while the local client plays, so the rewind owes them no extra presentation delay; a spectator, which fires nothing, draws them on its camera's clock. |
| Sample time of a drawn frame | `PresentationSampleTime`, `idCommon::GetPresentationSampleTime` | Host milliseconds at which the frame samples motion: the clock when its scene is prepared or, while V-Sync spaces the frames, the smoothed frame start plus the usual distance from there to the scene. A headset frame always reads the clock. |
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
back to phase 0. More than four catch-up ticks that real time does not account for,
map/restore time reversal, backwards host time or a changed rate/step reset the
transient epoch. All game
delta arithmetic is widened before subtraction, so signed clock wrap does not
overflow this policy. Material output saturates at the integer boundary until
the next epoch rather than overflowing it. This is not a global repair of the
engine's other 32-bit timestamp users.

One long frame in play is no such break. Its ticks come late, but the scheduler keeps
its beat, and starting over put the beat at that one frame, up to a tick off, for the
half second a window takes. So the epoch goes on while the ticks and the real time
since the last drawing agree to within two ticks. The session runs ten ticks a frame
at most and drops the rest, which are whole ones: ten ticks after a longer time, a
second at most, mean that the whole ticks missing were dropped. Network games need no
such inference, since their code knows what a long frame lost. Loads, a restored save,
a menu, slow motion, a changed tick rate, a skipped cutscene (many ticks, no time) and
a sound load that made the session skip ticks still start over.

When a frame samples matters as much as the phase, and it depends on what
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
once. A long frame empties the driver's queue, so the next frame starts right behind
it and the one after that with the display again; only the fourth such start running
replaces the interval itself. The rule decides from the
smoothed interval, which has to be within 0.5% of the refreshes V-Sync waits for,
and changes over across 32 frames, so neither the change nor a doubtful rate shows
as a step. The sample never runs backwards and the phase still cannot pass the
newest tick. In VR the clock is read, as the headset releases a frame after it
began.

Only the drawing teaches the phase clock when a tick began:
`PreparePlayerSceneForRender` takes the one sample that moves the anchor, the lag
window and the last observed time. The game asks inside a tick as well, because the
player's think calculates the render view, and there are requests from outside a
prepared scene. All of those only read (`PresentationClock::Read`). They get the
phase from the anchor carried forward by the ticks since, 0 where the next drawing
will start over (no drawing yet, a load, a skipped cutscene) and 1 while the menu
holds the scene. The first observation of a
tick is what the clock believes, so a request inside it must not count: where a
driver waits for V-Sync before the scene is sampled, it comes 13 ms before the
drawing at 60 fps. Every tick then seemed that much too early, the picture stood at
the newest one for much of the 0.4 s beat and jumped at its end. Material time read
that way and drawn never runs behind the other. Network games follow the same rule
(`PresentationClock::ReadNetwork`).

No answer for the sample time may be kept for the rest of the frame either: without
V-Sync the drawing would get the time at which the tick asked. Every request gets
the clock instead or, under V-Sync, the frame's one planned time, and the usual
distance is measured to the frame's last request, which is the drawing's.

Known limit: one frame start a refresh out of line looks like a stall to this rule.
At two refreshes a frame that is just about half an interval, both when the start
strays and when the next one is back in place. OpenGL at 120 fps on a 240 Hz display,
with V-Sync waiting for two refreshes, showed such starts in up to a tenth of the
frames, although the images themselves were evenly spaced. Each is still sampled where
it starts. While two such starts running replaced the interval as well, the rule often
returned to the clock there and needed 32 frames to leave it. The step between two
drawn frames varied by 12% then (median of ten runs), against 23% in the build before
the change, with 60 ticks a second and the clock. With the interval kept, that has not
been measured yet.

Known limit, open until it is measured: the first two pictures after a long frame.
They start while the driver's queue is empty, so they are sampled up to two refreshes
closer to the moment they are shown than all others. From the third picture on the
campaign is where it would be without the long frame. In a model of the half second
after a stall at 60 Hz with V-Sync, a drawn step is off by 3.1 ms (rms) where the
driver waits in the swap and by 3.2 ms where it waits in the first draw call. With 60
ticks a second, before #315, it was 2.6 and 4.1 ms.

## Network games

A network game has the same tick length and the same sample time, but no ticks a
clock could predict. The server steers a client's lead by a millisecond with each
snapshot, a client replays ticks after a correction, and a long frame gives the game
100 ms at most. The code that schedules the ticks knows all of that, so the clock
reads the schedule: `idNetworkSystem::PresentationGameTime(sampleTime)` is the game
time reached at the sample time, `gameFrame * 16 + gameTimeResidual` (plus a client's
`clientPredictTime`) and the time since the network code last read its clock. A tick
runs when that passes a multiple of 16.

`PresentationClock::NetworkPhase` only learns how long after its due time the drawing
first sees a tick, by the campaign's rule: an earlier one at once, a later one only as
the least of 32 ticks, 1 ms a tick. Long frames, stalls, replayed ticks and
corrections of the lead therefore start nothing over. A new map or server, a restart
and a jump back in game time restart the learning, not the phase. A correction can
take back time that was drawn already; the picture then waits instead of running
back. The schedule counts whole milliseconds, but the residual loses what the real
time gains, so the sum is exact and no rounding reaches the picture. The offset
between that millisecond clock and the sample's clock is part of the learned lag. It
is constant where both read one clock (Linux, Android) and drifted by less than
0.02 ms a minute on Windows, where they do not. `game_mp` gets phase 1, the tick's
own pose, while no network game runs, such as in the loading screen.

The client's lead is steered on the same exact time (`idAsyncClient`,
`ProcessUnreliableServerMessage`). Before, it was compared in whole ticks at the
moment a snapshot happened to be read, and the server's report of how early the last
command came counted as exact although it lies up to a tick and a client frame off.
With one tick for each frame of a 60 Hz display neither showed. With 62.5 ticks they
made the lead wander, and the picture with it. Now both sides are exact, and
commands are kept 7 ms earlier than the target asks (`PREDICTION_REPORT_COVER_MSEC`).
Whole ticks had hidden up to a tick of extra lead, another amount on every connection.
What the server is told a client predicts, which sizes the rewind of a shot, is still
the lead in whole ticks that it always was, so hits are judged as before.

A client that joins starts with the round trip of its connect request plus what the target
asks for on top of it (`AsyncClient_StartPredictionMsec`). The target only moves by a
millisecond with each snapshot, so a start from the round trip alone, which whole ticks
had made good enough, left the commands of the first second late.

The 7 ms are a choice between how long a command waits at the server and how often one
comes late. On one PC, at a 60 and a 120 fps cap with 0, 30 and 80 ms of delay each way
and no long frames, the earliness steered by (the least between two snapshots) averaged
22.5 to 25.9 ms by case, where it was 24.5 to 28.2 ms. Single connections lay between
22.5 and 24.6 ms, and one at 42 ms after a 68 ms frame of its own; they were anywhere
from 16.5 to 34.6 ms. Under a 250 ms stall every second, 307 of 1,000 ticks went without
their command (304 before), with 42.8 resyncs (40.5). The model below has long frames of
20 to 60 ms about every two seconds instead: in 5.4 hours of play, 66 late commands
against 54 and 20 resyncs against 14. Those two totals miss the rule of being no worse
than before, and were accepted for the shorter wait.

Remote players are drawn at whole ticks and the local player's own view between them,
as before: a rewind for lag compensation counts on it. At 60 frames a second on a
60 Hz display they therefore step two ticks at once 2.5 times a second, which the 60
frames a second of the older protocol hid by running the match 4% slow.

Playback of a recorded match never asks this clock: `GetDemoState() == DEMO_PLAYING`
comes first in every place, and each picture shows the newest tick of the recording's
own timeline ([match recordings](multiview-demos.md)).

## The frozen sample

`PreparePlayerSceneForRender` freezes `presentationClockSample` before camera,
entity, weapon and material consumers run. `EndPresentationSceneForRender`
releases it, including multiplayer early exits. No clock policy state is saved
or transmitted. HF-03 through HF-05 added draw-only owners for late look,
alternate views, client debris and AF poses on this clock; their contract,
remaining exclusions (remote actors, angular joint modifiers, fractures) and
evidence are in [presentation owners](presentation-owners.md).

## Regression evidence

`openq4-presentation-clock` compiles the production policy and exercises
submillisecond samples, even 16 ms and uneven 16/17 ms deadlines, one million ticks, 30/60/120/
144/165/240/360/997 Hz sampling, jitter, catch-up, missed ticks, game/host wrap,
pause/resume, slow steps, resets and XR deltas. It also plays frames
paced by a cap, by a V-Sync wait in the swap and by one on either side of the
sample, compares the drawn position with the time each frame is shown, and runs
stalls, loads, rate changes and V-Sync being switched. Frames with no tick, one or
more ask before, inside and after them; without V-Sync the answers have to equal
the clock exactly, and the phase clock has to be the one that only the drawing ever
asked. Network games run on a model of the schedule: ten rates, long frames and
stalls, corrections of the lead, a restarted and a new map, another server, a
recording before a live game, and the millisecond clock's wrap. A synthetic authoritative event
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

`mp_client_prediction_state.py` runs the production steering, prediction margin and
network clock together against a server: 72 clients and 24 listen hosts, by display
rate, V-Sync, delay and long frames, nine seeds each. It compares the drawn position
with the time each frame is shown, against the controller and the clock of protocol
2.44, and checks late commands, resyncs, the wait at the server and the rewind. What
misses its rule is named there with a bound and printed as MISSED: the place of the own
view on four listen hosts under a frame cap (at most 0.33 ms off instead of 0.23), and
the totals of late commands and resyncs.

`presentation_clock_ownership.py` additionally compiles the actual `idCommon`
scheduler methods and the current SP/MP/server timestamp update expressions.
One million ticks keep SP, MP and snapshot labels identical at 16 ms.
`async_dedicated_idle_contract.py` and `async_client_frame_contract.py` run a minute
of the server's and the client's own frame loops and count 3,750 frames each.
`presentation_clock_ownership.py` also runs the production
`Async` for a minute of real time and counts 3,750 campaign ticks, so that game
time keeps up with the clock, and checks how long automatic fire then takes. This
tests those production boundaries, with the rest of the game intentionally
outside the fixture.

The final live Air Defense 1 SP and Q4DM1 MP controls record 256 buffered samples
each, including the exact frozen fractional host sample, game step, scheduler
rate and phase. Both retain monotonic host samples, bounded phase and 16 ms game
labels. Diagnostics preserve their original `rt/t/f` prefix and add
`hrt/step/hz/phase` (`hz` is 62.5). `hrt` is
when the draw was prepared and `sampled`, at the end, what its motion was sampled
at; the first observation is not a serialized clock anchor for
complete offline replay. Logs and hashes are in the baseline evidence index.
