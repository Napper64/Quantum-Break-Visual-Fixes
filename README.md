# QBFixes.asi

Quantum Break (Steam, Windows x64) fixes in one ASI plugin. Each fix is a module that can
be switched off in `QBFixes.ini`.

| Module | .ini key | Status |
|---|---|---|
| A0 – uncap in-engine cinematics | `UncapCinematics` | working |
| A – clean shot cuts in uncapped cinematics | `FixShotCuts` | working (2 parked issues, below) |
| A – no time-stop distortion in listed cutscenes | `HideCutsceneDistortion` (+ `[CutsceneDistortion]`) | testing |
| Diagnostics – cutscene frame log | `CutDiagnostics` | off by default |
| Diagnostics – light change log | `LightDiagnostics` | off by default |
| B – frozen-time rewind recording at any frame rate | `FixRewindRecording` | working |
| B – exploded barrels/canisters put back after their smoke | `SyncBarrelRestore` | working |
| C – time-shift distortion on enemy bodies | – | not started |

A0 does the same job as `QuantumBreakCinematicUnlock.asi`
([source](https://github.com/omouren/quantum-break-cinematic-unlock), MIT licence):
uncaps in-engine cinematics and stops camera depth of field (blur) staying on after them.
It is reimplemented on MinHook from analysis of that plugin; credit to its author.
**Do not install both**: QBFixes detects the other plugin's patches and skips A0.

## Fix A: what it does

Uncapped, the cutscene timeline still runs at 30 ticks a second. Characters, props and
dialogue switch to a new shot on the tick, but the camera and lights were sampled each
rendered frame between the last two ticks, so they ran up to a frame behind. At every cut that
showed as a wrong image for one tick. `FixShotCuts` (in `shot_gap.cpp`):

1. Makes each camera shot cover its last frame (three byte patches in the camera event
   evaluate, `+0x101D10`), removing a one-tick gap where no shot drove the camera.
2. Syncs shot changes to the tick: once the timeline frame reaches a shot boundary, camera
   and curve (light, focus) events are sampled at that boundary, so they switch on the same
   tick as the rest of the scene. Within a shot nothing changes; at 30 FPS it does nothing.
3. Makes sure a cutscene's last shot still ends. With (1), a shot ends a frame later than
   the game made it. When a cutscene stops, the game evaluates each shot still running at that
   shot's last frame to end it, which no longer worked, and that end step is what gives the
   player weapons back (act 1 part 3, act 2 part 2). A shot on its last frame now ends there
   when its timeline has stopped or is on its own last frame.

## Time-stop distortion in a cutscene

Some world objects (`AnimatedObject`, `DynamicObject`, `KeyframedObject`) have a distortion
component (helper `+0x194630`) that starts `rend::GeometricDistortionWrapper` distortions. In
cutscene `c7003691-eac5-4306-908c-2c61e46d4c1f` about 18 of these were left running in the
background, although time isn't stopped there; the game only stops them when the cutscene
ends. `HideCutsceneDistortion` (in `cutscene_distortion.cpp`) stops them when a cutscene listed
in `[CutsceneDistortion] Timelines` starts, and blocks new ones until it ends. To add another
cutscene, play it with `CutDiagnostics=1` and copy the name from its `CINEMATIC start` line.
The cutscene just before it (`e2f321f6-decb-4a56-b38c-9ab90c4f544f`) starts with the same
distortions active; add it if it shows the effect too.

## Fix B: what it does

In a scripted frozen-time moment, a shot barrel or canister explodes, then rewinds: smoke and
fire reverse into it and it reassembles. Above 30 FPS the barrel was whole well before its
smoke and fire had rewound. Two causes, two modules:

1. `FixRewindRecording` (`rewind_recording.cpp`): the game's rewind recorder (update
   `+0x2EADC0`) adds one 30 Hz world tick to its recorded length on each call, but above
   30 FPS it is called once per rendered frame, so the recording, and the smoke's rewind,
   grew FPS/30 times too long (5.7 s instead of 1.5 s at about 115 FPS). It now runs once
   per world time step, as at 30 FPS.
2. `SyncBarrelRestore` (`barrel_restore.cpp`): barrels and canisters aren't in the rewind
   with their smoke. Their `RewindingStutterObjectComponent` (update `+0x28D0D0`) starts a
   0.3 s return animation on its own timer, then rebuilds them, about 0.4 s into a 1.5 s
   smoke rewind. While a rewind is playing, a broken object's return is now held until 0.3 s
   of the rewind are left, so the debris flies back from where it stopped as the smoke
   finishes; the rebuild is held until the rewind ends. Cars are rewound with their smoke
   and aren't affected.

## Parked issues (to return to)

- **Head and gun-arm shift after a cut.** Cutscene `9bfc4952-e37d-4c50-86be-867054dc5243`:
  a character's head and gun arm shift into place just after cuts (frames 513, 2445). It
  happens with cinematics uncapped, with or without `FixShotCuts` (with `FixShotCuts=0` the
  glitchy cuts hid it), and not at 30 FPS. Ruled out: curve sync, between-tick character
  blending, the camera release/attach at a cut (`[ShotCuts]` test switches). Pose logging
  (`CutDiagnostics`, renderer `BoneArrayWrapper::setBoneMatrices/setBoneMatrix`): at 513 the
  713-bone character's bones 356, 436, 392, 463 (about 1 m to the side, 1.4 m / 0.57 m up)
  jump 2-6 cm on the cut; they're set one by one through the game's set-one-bone helper
  `+0x4D5C50` (about ten callers), on top of the animation. At 2445 there's no single-update
  jump, so it's probably a slide over several frames. Next step: the `POSE SET` / `POSE ANIM`
  lines (written on F9) give those bones' path frame by frame and which system sets them.
- **Very short white flash at one cut.** In the second cutscene, at the cut at timeline frame
  355 (camera cut is clean in the log). Starts five `CharacterLightTimelineEvent`s and a
  `ParameterCurveTimelineEvent` on that tick; those aren't synced. Not yet checked at 30 FPS.

`CutDiagnostics=1` logs what these need (per-frame camera, shot events, generic event starts,
Morpheme seeks; F9 writes a MARK line).

## Build (on the Mac)

```bash
brew install mingw-w64
cd ~/develop/code/Quantum/plugins/qb_fixes
git clone https://github.com/TsudaKageyu/minhook
mkdir -p build && cd build
x86_64-w64-mingw32-gcc -O2 -c -I ../minhook/include \
  ../minhook/src/buffer.c ../minhook/src/hook.c ../minhook/src/trampoline.c \
  ../minhook/src/hde/hde64.c
x86_64-w64-mingw32-g++ -O2 -std=c++17 -shared -static -s -I ../minhook/include \
  ../main.cpp ../timeline_hook.cpp ../uncap_cinematics.cpp ../shot_gap.cpp \
  ../cutscene_distortion.cpp ../rewind_recording.cpp ../barrel_restore.cpp \
  ../cut_diagnostics.cpp ../light_diagnostics.cpp \
  buffer.o hook.o trampoline.o hde64.o \
  -o QBFixes.asi
```

## Install (on Windows)

1. Remove `QuantumBreakCinematicUnlock.asi` (and its `.log`).
2. Copy `QBFixes.asi` and `QBFixes.ini` to where the old `.asi` was: the `dx11` folder
   (Ultimate ASI Loader, with its `d3d11.dll`) or OptiScaler's `plugins` folder.
3. Start the game through Steam.

Uninstall: delete `QBFixes.asi`, `QBFixes.ini`, `QBFixes.log`.

## Check it works

`QBFixes.log` (next to the `.asi`) should contain:

```
QBFixes 0.5.0 loaded. Exe base 0x....
Game code is decrypted.
A0: patched 2 forced-mode checks, curve interpolate slot, timeline stop hook.
[A0 uncap in-engine cinematics] ACTIVE.
Shot cuts: shots cover their last frame (3 patches); camera and curve shot changes synced to the tick (curves need UncapCinematics).
[A clean shot cuts in uncapped cinematics] ACTIVE.
Cutscene distortion: hiding world-object distortion in: c7003691-eac5-4306-908c-2c61e46d4c1f
[A no time-stop distortion in listed cutscenes] ACTIVE.
Rewind recording: recorder runs once per world time step.
[B frozen-time rewind recording at any frame rate] ACTIVE.
Barrel restore: exploded objects are put back after their rewind ends.
[B exploded barrels restored after their smoke rewinds] ACTIVE.
[Diagnostics: cutscene frame log] disabled in QBFixes.ini.
```

During a cutscene the log also shows the first 40 `Shot sync:` lines. Cutscenes should run at
your normal frame rate with clean cuts. When a listed cutscene starts, the log shows
`Cutscene distortion: '<name>' started; stopped N world-object distortions.`
When an exploded barrel or canister rewinds, the log shows `Barrel restore:` lines for the
held return and restore.
