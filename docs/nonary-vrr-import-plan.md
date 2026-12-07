# Plan: Nonary's latest VRR Pacing, the log writer, and "Use global" buttons

Written 2026-12-06. Nonary (`upstream`) was last checked at `93c43e74`
(2026-12-04). This fork's `master` already has every Nonary VRR buffer and
controller fix through `09be827b` (2026-11-27).

Three pieces of work, in the order they should land:

1. **Log writer.** Small, stands alone.
2. **"Use global" buttons** in the PC and app stream settings dialog. Small to
   medium, stands alone.
3. **VRR Pacing Mode brought up to Nonary's latest**, including Ultra Low
   Latency. Large.

Parts 1 and 2 don't depend on Part 3 and can land first.

## Status (2026-12-07)

All three parts are done. Where the work differed from the plan below:

- **Batch B was ported, not picked.** The four commits rewrite the same files
  several times, so their end state at `26e7a442` was merged into the fork in
  one commit, with the stock pacer and Timestamp Pacing hunks put back.
  `vrrDisplay` follows VRR Pacing Mode with V-Sync, since the fork never sends
  fixed refresh to Nonary's worker.
- **Capture latency** is recorded on the stock and VRR paths. Timestamp Pacing
  keeps its plain render call and records nothing.
- **Batch C:**
  - `aba1c92c` brings only the SteamOS 3.10.x limit for the host Vulkan
    layer. The fork has no overlay warning or Gamescope stats grant.
  - `5922a2ac` keeps the fork's libva launcher instead of Nonary's plain
    `AppRun`.
  - `f6986d90` wasn't needed.
  - From `8e6638d7`, only the `DISABLE_GAMESCOPE_WSI` check in `plvk.cpp` is
    taken, so the renderer agrees with the Flatpak launcher.
  - The libplacebo patch that upstream deleted is restored in
    `packaging/flatpak/`, because the Flatpak's pinned libplacebo still needs
    it.
- **HUD and graph:** as planned. The row reads "Capture to display latency"
  (adding "predicted scanout" for a Gamescope prediction) or "Estimated
  latency to present". The graph is hidden when the host didn't agree to
  capture timing or Timestamp Pacing is on.

Not checked here: Linux and macOS builds (CI builds the AppImage, not the
Flatpak or macOS), and the play tests under [Checks](#checks).

## Ground rules

- **Timestamp Pacing does not change.** VRR Pacing Mode takes Nonary's latest
  code. Timestamp Pacing keeps the fork's code, and the vsync sources it runs
  on (`dxvsyncsource`, `waylandvsyncsource`) stay. "Unchanged" is checked, not
  assumed: `tsreplay` must produce byte-identical results before and after
  (see [Checks](#checks)).
- **Cherry-pick, never merge.** Use `git cherry-pick -x` in Nonary's order.
  Never run `git merge upstream/master`: that would bring in the console UI,
  PyroWave, DualSense and CI work this fork skips.
- **Partial picks are labelled.** When a commit mixes VRR code with skipped
  UI, take only the VRR parts and note that in the trailer, e.g.
  `(cherry picked from commit d1828172, VRR presenter parts only)`.
- **Fork names and settings stay.** Keep "VRR Pacing Mode", V-Sync, Frame
  pacing, Reduce judder, the per-PC and per-app overrides, the TV UI and the
  in-stream gamepad menu. Nonary's settings renames (for example V-Sync
  becoming "Allow Tearing") are not taken. Nonary's code is wired to the fork's
  settings instead.
- **One branch per part.** Each batch must pass the [checks](#checks) before
  the next starts. Nothing is pushed without asking first, and the submodule
  has to be pushed before the main repository.

---

## Part 1: Log writer

**Why.** The fork logs through a one-thread `QThreadPool` (`app/main.cpp:91`).
That thread exits after Qt's default 30 seconds idle. The next log message then
starts a new thread from whatever thread is logging, which can be a decoder
thread mid-stream. The priority workaround at `app/main.cpp:657` exists because
of this. Nonary's `AsyncLogWriter` starts one thread at launch and keeps it
until exit.

**Steps**

1. Cherry-pick `73142655` ("drain stream messages on a dedicated worker"). It
   adds `app/diagnostics/asynclogwriter.h` and rewires `main.cpp`.
2. Resolve `main.cpp` against the fork's `LogDispatch` (`app/logdispatch.h`),
   keeping three fork behaviours:
   - `DiagnosticCapture::appendLog` stays on the write path. Nonary has this
     too, so just check it survives.
   - **A warning raised by the writer thread goes to stderr.** Nonary silently
     drops it (`s_WritingLog`). Keep the fork's raw `fwrite` to stderr instead.
   - The log-size limit and key redaction stay as they are.
3. Remove `app/logdispatch.h` and the pool setup at `main.cpp:652-657`.
4. Replace `tests/vrr/tst_logdispatch.cpp` and `logdispatch.pro` with
   `tst_asynclogwriter`. It should cover:
   - messages are written in order
   - `drain()` waits for a message that is mid-write
   - the destructor writes out what is left
   - logging falls back to direct writes if the thread can't start
   - a warning from the writer thread reaches stderr without deadlocking
5. Update the logging notes in `architecture.md` (around line 2705).

**Done when:** the app builds, the new test passes, and a stream's log in
`%LOCALAPPDATA%\Temp\Moonlight-<epoch>.log` is complete after a normal quit and
after quitting mid-stream.

---

## Part 2: "Use global" buttons

**What exists.** Each row in `HostSettingsDialog.qml` is a `HostSettingRow`
with an **Override** switch. Its editors only show while the switch is on, and
switching it off already returns to the global (or PC) setting. A button that
did the same thing next to the switch would add nothing.

**What Nonary does better** (`GameStreamProfile.qml:240-267` on `upstream`):

- The editor always shows the value that will be used. Changing it creates the
  override; there is no switch to turn on first.
- When a value is overridden, a button names the value it goes back to, e.g.
  "Use global bitrate (20 Mbps)".

**Recommended change:** adopt that pattern in `HostSettingRow`.

1. Remove the Override switch. Always show the editors, filled from the
   override when there is one, otherwise from the global (or PC) value.
2. Editing a value sets the override for that row's group (`resolutionOn`,
   `fpsOn`, `bitrateOn`, `hdrOn`, `vsyncOn`, `codecOn`, `yuv444On`).
3. While overridden, show a button under the editors:
   - "Use global setting (X)" for a PC
   - "Use PC setting (X)" for an app

   X is the existing `globalText`. Pressing it clears the override and moves
   focus back to the row's first editor.
4. **TV mode:** the button is a focusable card button, and the gamepad hint
   reads "Use global" or "Use PC's". Remove the switch's `tvHintSelect` along
   with the switch.
5. The badge marking PCs and apps with overrides, saving in `save()`, and the
   in-stream menu writing back to the level the setting came from
   (`saveStreamSetting`) all stay unchanged. Only the dialog changes.
6. Tests:
   - extend `tests/vrr/tst_vrrpreferences.cpp` so that clearing an override
     falls back to the PC or global value
   - add a controller navigation check that the button can be reached and
     pressed

**Fallback if you'd rather keep the switch:** leave the switch as it is and
change only the wording under the title to name the value, e.g. "Uses the
global setting: 20 Mbps". That is a few lines, but it doesn't give the
edit-to-override flow.

---

## Part 3: VRR Pacing Mode from Nonary

### How the pacer will be split

Nonary's late-November rewrite (`f3d9d052`, `26e7a442`) cuts `pacer.cpp` from
about 900 lines to 228. Every mode then runs through the adaptive worker, and
the vsync sources are deleted. The fork can't take that file as it is, because
Timestamp Pacing runs on those vsync sources. Instead, `Pacer` becomes a small
dispatcher:

```text
Pacer::initialize
  Timestamp Pacing on  -> fork path, unchanged: vsync source + TimestampPacer
  VRR Pacing Mode on   -> Nonary's adaptive worker (native or buffered presenter),
                          including Ultra Low Latency
  neither              -> moonlight-stream's stock pacer, unchanged (Decision 1)
```

- **On the VRR path,** the body of Nonary's `Pacer::initialize` is copied
  as-is, behind the fork's existing entry checks (`pacer.cpp:453-512`).
  Nonary's worker only starts when:
  - V-Sync is on
  - the refresh rate is valid
  - the stream leaves adaptive headroom (Ultra Low Latency's FPS cap provides
    this)
  - the renderer has a native presenter that passes `checkSupport()`

  Otherwise the session falls back to the stock pacer, as it does today.
  Nonary instead runs its buffered presenter in those cases (V-Sync off, no
  native presenter, a fixed-refresh display). Keeping the fallback follows
  from Decision 1.
- **The fork's accessors must keep working on every path.** These feed the
  fork's stats graphs, HUD and trace files:
  - `queueDepth()`, `takeFrametimeStats()`, `telemetryCounters()`
  - `vrrReadiness()`
  - `isTimestampPacingActive()`, `isTimestampVblankGridAvailable()`
  - `describeForPacingLog()`
  - the trace hook
- **`pacertelemetry.h` is the main shared file.** Nonary rewrote it (+119/−281
  lines), and Timestamp Pacing writes into it. Take Nonary's version and
  re-add the Timestamp Pacing counters as a fork block.
- **`plvk.cpp` is the other shared file.** Nonary adds scheduled Vulkan
  presentation for Ultra Low Latency. The fork's Timestamp Pacing Mailbox and
  present-timing hooks (`plvk.cpp:674-685`, `1280-1295`, `3312-3338`) must
  survive each pick.
- **Untouched:** `timestamppacer.*`, `timestamppacingpolicy.h`,
  `timestamptrace.h` and `vrr/vrrtargetwaiter.h`. Nonary doesn't change
  `vrrtargetwaiter.h`.
- **The stock pacer's code stays as it is on `master`.** That covers the
  `handleVsync` queue, the vsync thread and the render thread in `pacer.cpp`.
  Only its place in `Pacer::initialize` moves, into the "neither" branch.

### Commits to take

All are from `upstream`, in pick order. "Partial" means VRR parts only.

**Batch 0: moonlight-common-c (submodule).** The capture-timing data the newer
pacer telemetry is built on. Cherry-pick these onto the fork's submodule branch
(`codex/upstream-qt-merge`), then move the submodule pointer:

| Commit | What |
|---|---|
| `3fa17b6` | Expose first-packet RTP timing to the client |
| `e33c4d0` | Negotiate host capture timing metadata |
| `0577df8` | Negotiate capture timing by default when supported |
| `f0de13c` | Choose a fresh full capture-clock bound |

Leave out `6f05ee8` (a PyroWave offer change). The host only sends this timing
when it supports it, so stock Sunshine should be unaffected. That needs a check
against a stock host.

**Batch A: Ultra Low Latency, presenters and latency data** (Nonary 11-26 to
11-29)

| Commit | What | Notes |
|---|---|---|
| `17cf90ed` | Ultra Low Latency mode | Drop the `GameStreamProfile.qml` and console-mock hunks. Wire the toggle into the fork's settings (see below) |
| `8b72b245` | Opt-in Windows Composition pacing experiments | Off unless an environment variable is set |
| `e0bc7eba` | Composition / GPU overlap probe (test tool) | |
| `c4bc7097` | Keep adaptive buffering in Ultra Low Latency | |
| `89c48cc6` | Wayland: 120 FPS with bounded Vulkan presentation | Adds `vulkantiming.*` |
| `7d4940e5` | Gamescope: 120 FPS without a queued frame | |
| `041a3048` | Gamescope: honour buffer deadlines on Steam Deck | |
| `f4c82715` | Gamescope: scheduled Vulkan for Ultra Low Latency | |
| `2941e414` | Settings help explaining VRR latency savings | Partial: help text only, reworded for the fork's settings page |
| `5c716ab4` | Host capture-to-display latency | Data and telemetry only. The HUD line and graph are the fork's (see [below](#capture-to-display-latency-on-the-hud-and-graphs)) |
| `f4810ac0` | Build fix for the above | |
| `d1828172` | Deck launch, settings and latency updates | Partial: `vulkantiming`, `plvk*`, `vrrpacingworker`, `capturelatency.h`, `pacertelemetry.h`, `prediction.h`, `presentationtiming.h`, overlay tests. No Console UI |
| `41784d6c` | Overlay fixture test fix | |
| `6d00087a` | Matched capture latency in fixed refresh and VRR | |
| `b7557cb8` | Keep capture latency uncertainty conservative | |
| `7a618137` | Simplified in-stream HUD | Partial: only the latency calculation. The fork's HUD and graphs stay |
| `ac76892f` | Standalone buffer sizing experiments (scripts) | |
| `92b3ef10` | Keep custom FPS with Ultra Low Latency | Partial: the frame rate cap logic only. Skip the `customFps` setting and its UI (Decision 3) |
| `56e7c2eb` | Mac Metal Ultra Low Latency | Small conflict in `ivrrframepresenter.h`. Keep the fork's texture cache fix at `vt_metal.mm:1033`. Untested: macOS isn't in CI any more |

**Batch B: the pacer rewrite** (Nonary 11-29 to 11-30). Apply with the
dispatcher described above.

| Commit | What | Notes |
|---|---|---|
| `f3d9d052` | Share adaptive pacing across refresh modes | Keep the vsync sources, the stock pacer and the Timestamp Pacing path. Skip the settings renames, `framePacing` removal and FPS preset UI, the BenQ dock and Steam overlay hunks in `session.cpp`, and `docs/how-vrr-improves-game-streaming.md` |
| `ded29a15` | Prepare frames ahead of Wayland FIFO admission | |
| `f2de0fc5` | Let Wayland FIFO pace full-refresh playback | |
| `26e7a442` | Separate fixed-refresh pacing; restore VRR presentation | Take the VRR presentation fixes. `refreshslots.h` and `tst_fixedrefresh` come along because Nonary's controller code uses them, but the app never sends fixed refresh to them: with VRR Pacing Mode off, the stock pacer runs. No opt-in setting |

**Batch C: Linux packaging for scheduled Vulkan.** Scheduled Vulkan
(Gamescope Ultra Low Latency) only works in the Flatpak and AppImage with these
commits:

| Commit | What |
|---|---|
| `505f4a75` | Enable scheduled Vulkan presentation in the Flatpak on SteamOS |
| `3feb4357` | Keep the executable identity when preloading |
| `669d8b52` | Vulkan-Headers archive name |
| `409a0d7b` | Prefer the working host Gamescope Vulkan layer |
| `aba1c92c` | Restore Steam Deck Gaming Mode launches |
| `5922a2ac` | Require scheduled Vulkan in AppImage builds |
| `099f36b9` | Verify the compiled Wayland feedback path |

Check `f6986d90` (one Flatpak manifest recipe) while picking. Take it if the
later Flatpak commits need it.

**Left out**

| Commit(s) | Why |
|---|---|
| `a96a2439`, `91c84259`, `6a6a3c63`, `e4edba20` | BenQ GR10 dock VRR recovery: USB resets for one dock model (Decision 2) |
| `3f1bd7e5`, `58a4dd30` | Steam Performance Overlay warning: built into Nonary's console launch screen (Decision 2) |
| `8e6638d7`, `acb017db`, `f0ef6f6e`, `afae07c5`, `e77ff437` and other `ci(release)` commits | Nonary's release process |
| Console UI, PyroWave, DualSense, per-game profile commits | Not VRR pacing |

### Wiring Nonary's settings into the fork

- **Ultra Low Latency** is a new option under VRR Pacing Mode, shown only when
  VRR Pacing Mode is on. It needs to go into:
  - `SettingsView.qml` (desktop and TV)
  - the "V-Sync and pacing" group in `HostSettingsDialog.qml`, including
    `vsyncSummary()`, so it can be overridden per PC and per app
  - `StreamingPreferences` storage and the per-PC/per-app override keys
  - the command line (`commandlineparser.cpp`)
  - optionally, the in-stream gamepad menu
- **Frame pacing** (moonlight-stream's setting) stays. Nonary removed it.
  - In fixed refresh it keeps its meaning.
  - On the VRR path, Reduce judder (`smoothVrrFrameTiming`) feeds
    `config.smoothFrameTiming`, as the fork does today.
- **The Ultra Low Latency FPS cap** (for example 116 FPS at 120 Hz) is applied
  by `vrrratepolicy` on top of the fork's FPS settings, which don't change
  (Decision 3). It must also work when the FPS comes from a PC or app
  override.
- **Session wiring:** in `session.cpp`, map the fork's settings onto Nonary's
  `Pacer::initialize` arguments:
  - `vsync`
  - `nativePresentation`
  - `displayHz`
  - `framePacing`
  - latency mode
  - `vrrDisplay`

### Capture-to-display latency on the HUD and graphs

Nonary labels this "Glass to Glass Latency", but it isn't. It starts when the
host begins capturing the frame and ends when the OS reports the frame on
screen, so it leaves out the game's rendering before capture and the panel's
response time. It is only measured when the host sends capture timing, and
only on the VRR Pacing Mode path, the one that records display events.

**Text overlay.** One line, shown as median and p95 over 5 seconds with the
± uncertainty:

- "Capture to display latency" when the host sends capture timing.
- Otherwise, Nonary's estimate (host processing + half the control round trip
  + reassembly + decode + client processing), labelled "Estimated latency to
  present". The fork's existing timing rows stay as they are.

**Graph.** A new graph, `PG_CAPTURE_TO_DISPLAY_LATENCY = 25`, in the Client
group.

- **Bit number:** 25 is the next free bit. The numbers are saved in
  `performanceGraphsToggled`, so never reuse an old one.
- **What it plots:** the matched per-frame values, using a
  `StatsGraphAccumulator` so each point shows that interval's min and max like
  the other per-frame graphs.
- **No mixing:** it plots only measured values, never the estimate, so one
  line never mixes two kinds of number. When nothing is measured (stock host,
  stock pacer or Timestamp Pacing), the graph is hidden the same way
  `PG_PRESENTATION_LATENESS` is hidden when it doesn't apply
  (`ffmpeg.cpp:1019`).

Where it plugs in:

- `streamingpreferences.h`: the enum value
- `streamingpreferences.cpp:~667`: name and group in the graph table
- `SettingsView.qml:~4564`: the description in the graph picker
- `statsgraphs.h/.cpp`: the counter, accumulator and point fields
- `ffmpeg.cpp`: feed it from the pacer's matched capture-latency samples in
  the counter snapshot, and hide it when unavailable
- `overlaypainter.cpp:~993`: the drawing table entry

Add the new graph to the existing graph tests, and check that old saved
graph choices load unchanged.

### Decisions (answered 2026-12-06)

1. **Fixed refresh with neither Timestamp Pacing nor VRR Pacing Mode on:**
   keep moonlight-stream's stock pacer. Nonary's whole-refresh buffer
   (`RefreshSlots`) is not offered as an option. Its code still arrives with
   `26e7a442` because Nonary's controller uses it.
2. **BenQ dock recovery and the Steam overlay warning:** left out. Remove the
   hunks in `session.cpp` that reference them (`benqGr10VrrRestart`,
   `supportsSteamPerformanceOverlayWarning`).
3. **FPS settings:** keep the fork's FPS settings (`nativeFps`,
   `recommendedFps` and the per-PC/per-app overrides). Port only the Ultra Low
   Latency cap logic onto them. No settings migration. The cost is more
   conflicts on future Nonary FPS changes.
4. **Capture-to-display latency:** one honestly labelled HUD line plus a new
   graph, as described above.
5. **Mac Metal Ultra Low Latency (`56e7c2eb`):** take it so later picks stay
   clean, and mark it untested, since macOS isn't built in CI.

---

## Checks

**Before starting Part 3:** record baselines on current `master`:

- `tst_vrrbufferregressions` and `tests/vrr/run_trace_contracts.py`
- `vrrbuffersim --cpu-budget-ms 5000`
- exact replay of the fixtures
- `tsreplay` JSON for every capture it accepts, saved for byte comparison

**After each batch:**

| Check | Requirement |
|---|---|
| App build (Windows, local) | Builds |
| `tst_vrrbufferregressions` | No new `FAIL`. `KNOWN` entries that start passing are removed from `g_Known` |
| `run_trace_contracts.py` and `vrrbuffersim` | Pass |
| New Nonary tests (`tst_vulkantiming`, `tst_waylandfeedback`, `tst_plvkpresentation`, `tst_compositionpresentpolicy`, `tst_fixedrefresh`) | Added to `tests/vrr/vrr.pro`, the contract runner and the Windows CI steps where they run on Windows; pass |
| Exact replay of the fixtures | Exact |
| **Timestamp Pacing unchanged** | `tst_tsreplay` passes, and `tsreplay` output is byte-identical to the baseline |
| CI on the pushed branch (after asking) | Windows build and AppImage pass. The Flatpak is checked after Batch C |

**Play tests (you, on hardware):**

- **Windows, VRR display:**
  - VRR Pacing Mode with Ultra Low Latency off, then on
  - Timestamp Pacing
  - plain V-Sync with Frame pacing
- **Steam Deck Gaming Mode (Flatpak):**
  - VRR Pacing Mode with Ultra Low Latency on (scheduled Vulkan) and off
  - Timestamp Pacing at 60 Hz and 90 Hz
- **Settings:** Ultra Low Latency overridden per PC and per app; in-stream
  gamepad menu changes saved back.
- **A stock Sunshine host:** the stream connects, the HUD shows "Estimated
  latency to present", and the capture-to-display graph is hidden.
- **A host that sends capture timing, with VRR Pacing Mode on:** the HUD line
  and graph show measured values.

## Risks

- **Things CI no longer covers:**
  - The Steam Link app code is still in the tree, but CI no longer builds it,
    so a Nonary change using Qt 6-only APIs would break it unnoticed.
  - macOS isn't built, so the Metal changes are unchecked.
- **The submodule must be pushed first.** The submodule commit has to be on
  the fork's `moonlight-common-c` remote before the main repository is pushed,
  or CI can't check it out.
- **Nonary's evidence is synthetic.** Its Gamescope and Ultra Low Latency
  claims come with simulated tests only, no captures. Judge them by the play
  tests and new captures, not by the commit messages.
- **Future picks get harder.** Keeping the vsync sources and the stock pacer
  means later Nonary commits that touch `pacer.cpp` will conflict. Keep the
  fork layer small and in one place to limit this.
- **Code that compiles but never runs.** Nonary's fixed-refresh code
  (`RefreshSlots`, `BufferedRendererPresenter`) is compiled but never reached,
  because the fork's entry checks send those cases to the stock pacer. Nonary's tests still cover it, so
  breakage would show up there. Don't spend time tuning it.

## After landing

- Update the source baseline in `architecture.md` and add a section describing
  the pacer dispatcher.
- Record `93c43e74` (or whatever is newest then) as the last Nonary commit
  reviewed.
