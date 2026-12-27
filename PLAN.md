# Clips and Snips: plan

## Context
Clips and Snips (called Clipper until 2026-12-26) is a small, local-only replay clipper: a RAM-only buffer, a save hotkey, separate game and mic tracks, per-game folders, quick trimming, and an export under 20 MB with readable text. It must run on any PC, whatever the GPU vendor, monitor or drive letter. The project folder is empty, so this is a fresh build.

**Status:** M0 is done: the fps cost passed in Diablo IV. M4, M6 and M7 are done. True exclusive fullscreen is still unproven. OpenGL games are untested but optional.

## Decision: native WGC + hardware encoding, not libobs

| | libobs | Native WGC + FFmpeg libraries |
|---|---|---|
| Capture | Injects a hook into the game. Best coverage, including exclusive fullscreen | Windows' own capture APIs, no injection. WGC for windowed/borderless, Desktop Duplication for exclusive fullscreen |
| Anti-cheat | Depends on the hook being accepted by each anti-cheat | Nothing touches the game process |
| Footprint | OBS runtime, plugins, data files and hook helpers to ship | One exe plus FFmpeg DLLs |
| Replay buffer, A/V sync, encoders | Already solved | Buffer and sync are ours to write; FFmpeg covers the encoders |

libobs would get to a working recorder faster. Native wins on "no bloat" and anti-cheat exposure. The price is that we own A/V sync and the capture edge cases.

### Exclusive fullscreen: two capture backends, no injection
- **WGC** captures the game window when it is windowed or borderless.
- **DXGI Desktop Duplication (DDA)** captures the game's monitor when the game is in exclusive fullscreen, where WGC gives a frozen or black picture. It is also the default on Windows 10, where the yellow WGC border can't reliably be removed.
- **Switch rule:** use DDA only while the game is foreground and its window exactly fills its monitor with no other app's window on top. Otherwise return to WGC, or hold the last frame if the game is minimized, so the desktop never gets recorded. Notifications and overlays drawn over the game can still appear.
- **Never run both at once on one monitor.** Another project found WGC repeatedly kills the DDA session. Both feed the same encoder, so the buffer continues across a switch.
- **Multi-monitor:** duplicate only the game's monitor, on the GPU that drives it.
- **Mode changes:** `ACCESS_LOST` is expected; release, back off briefly, recreate. If it keeps repeating, stop retrying and tell the user, so a frozen clip is never saved silently.
- **DDA gaps:** rotated monitors, NVIDIA Mosaic/Surround, and some two-GPU laptops. Those need borderless mode.
- **Fallback for the whole decision:** if M0 fails on capture or overhead, switch to libobs before any real code exists.

## Stack
- **C++20 / C++/WinRT, MSVC + CMake.** Direct access to the D3D11, WGC and WASAPI APIs, no runtime to ship. MSVC 14.52, CMake and Windows SDK 26100 are already on this PC; the .NET SDK and Rust are not.
- **FFmpeg shared libraries (GPL build), pinned and shipped in the app folder.** They provide NVENC/AMF/QSV, x264, muxing and preview decoding. The app never uses a system FFmpeg.
- **Dear ImGui on D3D11** for the clip browser and settings. No Electron or WebView.
- **One exe, two modes.** The tray recorder stays small. The browser/exporter runs as a separate process, so closing it frees its memory and an export crash can't kill the buffer.

GPL is fine for personal use. If you later distribute it, the whole app must be GPL-compatible, or we drop x264.

## How each requirement works
- **Low overhead:** frames stay on the GPU from capture through NV12 conversion to the encoder. Capture is capped at 60 fps by default, so a 240 Hz monitor doesn't mean 240 encodes. Windows 11 24H2+ can cap this in the API (`MinUpdateInterval`); older builds drop the extra frames.
- **Encoder detection:** test-encode a few frames on the GPU that owns the game's monitor instead of trusting the GPU name. Order: that GPU's hardware encoder, another GPU's, then x264 at 1080p60 maximum. H.264 by default; HEVC when the width exceeds 4096, for super-ultrawides.
- **RAM buffer:** holds encoded packets, not raw frames, in a fixed-size block locked in memory so Windows can't page it to the SSD. Rough video size for 60 s:

  | Capture | Bitrate | RAM |
  |---|---|---|
  | 1080p60 | 30 Mbps | ~225 MB |
  | 1440p60 | 50 Mbps | ~375 MB |
  | 4K60 | 80 Mbps | ~600 MB |

- **Audio:** saved clips start with a mix of game and mic, because most players and chat apps play only the first track. The separate game and mic tracks follow it, for editing. A mic that arrives on one side of a stereo input is put on both. Game track defaults to all system audio, which **includes Discord voices**. A "game only" switch uses Windows per-process capture where available, and "game + Discord" adds the Discord app (or PTB or Canary) as a track of its own.
- **Game detection:** foreground window, local Steam/Epic/GOG/Battle.net/Xbox install data, and Windows' own list of known games. It reads only the process path, never game memory. The buffer runs only while a game is detected, with a manual "capture this window" override.
- **Wrong guesses:** the Settings tab offers "Rename / reassign" and "Ignore this app". Choices are remembered per exe, with an option to move existing clips.
- **Portable:** `config.json` sits beside the exe. The log is `ClipsAndSnips.log`, also beside the exe. Clips go to `Videos\Clips and Snips` by default, or to `Videos\Clipper` if that folder exists, so clips from before the rename stay in the library. If a chosen drive is missing, it falls back there and tells you.
- **Private:** no networking code, accounts, telemetry or update checks.

## Export tradeoffs
**Lossless trim** copies the video untouched. It can only start on a keyframe, so there is one every second and the start point snaps up to 1 s early. Many players and chat apps play only the first audio track, so it mixes the unmuted tracks into one by default, with a "keep separate" option.

**Under 20 MB** (20,000,000 bytes, configurable) uses two-pass x264 at low priority. It checks the final size and retries if it's over. Clip length decides the quality:

| Length | Approx. video bitrate | Starting preset |
|---|---|---|
| 15 s | 10.3 Mbps | 1080p60 |
| 30 s | 5.1 Mbps | 1080p30 |
| 60 s | 2.5 Mbps | 900p30 |

It drops frame rate before resolution, because resolution is what keeps text legible. A 60 s fast-motion clip will still look soft, so the UI shows the expected result as you trim. A "crop to region" option can follow if needed.

**AV1 option** (in Settings, or `"exportCodec": "av1"` in `config.json`; H.264 stays the default): two-pass SVT-AV1 preset 6. On a 21 s League clip at the same size, VMAF was 93.3 against 89.9 for x264, and 90.9 with 30% fewer bits. A busy 60 s clip gets 900p30 instead of 720p30. Not tested: the checkbox on screen and playback in Discord.

**AV1 recording** (`"recordCodec": "av1"` in `config.json`; H.264 stays the default, because old devices can't play AV1): the game GPU's own AV1 encoder is test-encoded first, and if it fails the usual order applies (`h264_amf` on AMD). A name in `encoder` overrides it. It gets 70% of H.264's automatic bitrate (21 Mbps at 1080p60, 32 at 1440p60, 59 at 4K60), and the RAM buffer shrinks with it; a `bitrateMbps` set by hand is used as it is. The 70% comes from the SVT-AV1 export test, not from a GPU encoder. The small export scales an AV1 clip's bitrate back up before judging how busy it is. `encoder_test` runs both codecs at 1080p60 on the RX 9070 XT through the replay buffer, clip saver and lossless trim, without a window: a keyframe exactly every second, every picture decodes, and the trimmed video is bit-identical. Confirmed active in Diablo IV 2026-12-26: `clipper.log` shows `av1_amf` at 1080p60, 21 Mbps, with frames staying on the GPU. Not tested: cost in fps, picture quality against H.264, other resolutions, and NVENC, QSV and older AMD GPUs.

## Milestones
Each is one session, one commit, and one test you can do yourself.

- [x] **M0: Capture and overhead test, no app code.** Use the FFmpeg 9.1 already installed: `gfxcapture` is WGC, `ddagrab` is DDA.
  - *Capture:* record 5 minutes with `ddagrab` of one DX11 game (and, optionally, an OpenGL one: osu! stable or Minecraft Java) in exclusive fullscreen, with the second monitor active. Pass: moving picture, correct monitor, no black or frozen stretches, no `ACCESS_LOST` loop.
  - *Reading a failure:* start capture once the game is already fullscreen. If FFmpeg stops only on alt-tab, that may be FFmpeg not recreating the session, so restart it and retest. Repeated loss during steady gameplay is a real fail and means libobs.
  - *Overhead:* same game scene with no capture, `gfxcapture` (borderless) and `ddagrab` (exclusive), output discarded. Pass: average fps drops 3% or less, 1% lows drop 5% or less, no visible stutter or VRR flicker.
  - You supply the games and the frame-time numbers.
  - *Partial result 2026-12-25:* osu!lazer (DX11, Fullscreen, 1080p500, second monitor active), 80 s in its menus. DDA held with 0 lost sessions, recovered from every alt-tab, and recorded no desktop. Windows did not report it as D3D exclusive. Still open: a 5-minute run in real gameplay and the fps cost. Optional, untested: an OpenGL game. Decision: stay native; test these with the M2 build.
  - *Overhead passed, recorded 2026-12-26, in Diablo IV:* PresentMon, 60 s active captures, alt-tab frames of 50 ms or more filtered out. Average fps 265.5 -> 271.1 (+2.1%, limit 3% drop); 1% low 218.4 -> 209.7 (-4.0%, limit 5% drop). Raw, unfiltered: average 262.3 -> 264.4, 1% low 217.8 -> 208.4.
- [x] **M1: Capture core.** Console build with both backends and automatic switching: pick a window, detect the encoder, record to MP4.
  *Pass:* native resolution, steady 60 fps, each encoder on this PC plus x264 can be forced, and one recording survives borderless to exclusive to alt-tab and back without showing the desktop.
  *Tested 2026-12-25 (RX 9070 XT, Windows 11 26H2):* h264_amf, hevc_amf and libx264 at 60 fps; DX11 and OpenGL test windows through windowed, fullscreen, minimized and back with no desktop frames. WGC alone also captured those windows, so they do not prove true exclusive fullscreen: that is still M0, with a real game. NVENC, QSV, two-GPU and Windows 10 paths are untested.
- [x] **M2: RAM buffer + hotkey.** Rolling 60 s, configurable hotkey, video only.
  *Pass:* no clip data written until the hotkey; 30 minutes running with flat memory; the saved clip is the last 60 s.
  *Built 2026-12-25:* unit tests pass (eviction, keyframe starts, slow saves, refused `VirtualLock`). Against a 720p test window: no clip file and under 1 KB written before the first hotkey press, a 60.9 s clip from h264_amf, an 11.0 s clip from libx264 with a 10 s buffer, no decode errors, and memory level at 217 MB over 130 s. Clips run up to 1 s long because they start on a keyframe.
  *Passed 2026-12-25 in Stardew Valley:* 48 minutes with memory flat at 365-367 MB, 0 lost fullscreen sessions over 150 switches, 223 of 172,046 frames missed (0.13%), 1.29 ms per frame, and three 60 s clips saved in 0.1 s or less. Two follow-ups, done with M3: h264_amf averaged 38 Mbps over a minute against a 37.5 Mbps peak setting and squeezed the buffer, so it is now sized at 1.4x the target rate; and capture flapped between WGC and DDA every 1-3 s, so after three interruptions in 20 s it waits for 3 s of steady fullscreen before going back to DDA. The hotkey is a command-line option until `config.json` arrives in M4.
  *Passed 2026-12-25 in League of Legends (Practice Tool):* `Alt+F10` works through Raw Input (`76090a7`). Before that, League matches logged no presses at all.
- [x] **M3: Two audio tracks.** System or game-only, plus mic, with clock-drift correction.
  - *Hot-swap:* `IMMNotificationClient` detects default-device changes and unplugs. Only the affected audio input is reopened, on the new default device; the gap is filled with silence and resampled to the same format. The video, the other track and the rolling buffer never restart. A mic you picked by name stays silent until it returns, rather than switching to another mic.

  *Pass:* tracks are isolated, sync is within 40 ms after an hour of buffering, and one saved clip spans a headset unplug and a default-device switch with full length and sync intact.
  *Built 2026-12-25:* a simulated hour with a device clock 300 ppm off stays within 1.5 ms. On this PC, clips with a flash-and-beep window were within about 20 ms of the true offset, game-only audio contained nothing from a second app, and a simulated device change reopened only the affected track with no gap in any track.
  *Passed 2026-12-25 in Stardew Valley (5.6 minutes):* the default device switched to the monitor in 10 ms and back in 20 ms, with 0.2 s of silence filled across 3 opens. The microphone was lost and reconnected 4.6 s later, filled with silence. Sync held at -0.1 to -0.2 ms and memory at 410-412 MB. Stardew itself lost its sound when its device went away; that is the game, not the clipper. Still untested: an hour of real buffering, and game-only audio with a real game.
- [x] **M4: Tray + game detection + storage cap.** Per-game folders, reassign, ignore, settings, save confirmation sound.
  - *Storage cap:* configurable GB limit. After each save, the oldest unstarred clips are deleted until the total fits. The tray gets "Star last clip"; stars live in the app's clip index.
  - *Safety:* off until you set a limit, because deletion is permanent (the Recycle Bin wouldn't free the space). It only touches clips the app recorded, never exports or other files, and never the clip just saved. If starred clips alone exceed the cap, it warns instead of deleting.

  *Pass:* games from two launchers sort correctly (a third is optional); a browser and a video player don't trigger it; with a small test cap, only the oldest unstarred clips are removed.
  *Built 2026-12-25:* `ClipsAndSnips.exe` is now the tray app and `ClipsAndSnips-cli.exe` the old command line. Detection goes by install folder first (Steam, Epic, GOG, Battle.net, Xbox, Windows' own game list), then exe, so mod loaders and launchers in a game's folder resolve to the game. Stars live in `clips.json` in the clip folder; only clips listed there at their original size can be deleted. Unit tests cover settings, detection, pruning and moving clips. The real app filed the real `StardewModdingAPI.exe` as Stardew Valley, ignored a stand-in `chrome.exe`, and with a tiny cap kept only the newest clip. Still open: the other launchers, a real browser and video player, the sounds, tray notifications, and "Capture this window".
  *Tested 2026-12-25:* with a small cap, 20 clips were deleted oldest first, and the starred clip and clips outside the index were left alone. Chrome never triggered it. "Capture this window" worked. Diablo IV (Battle.net) was not detected, so Battle.net was added afterwards; its real install records now resolve to Diablo IV and Overwatch, not yet confirmed with a game running. Optional, untested: a game from a third launcher (Epic, GOG or Xbox).
  *Passed, recorded 2026-12-26:* Diablo IV sorted into its own folder automatically. Rename / reassign and "Ignore this app" worked from the tray. A fullscreen video player with no game open didn't trigger it (the tray dot stayed grey).
- [x] **M5: Clip browser + lossless trim.** Thumbnails, star toggle, preview with per-track mute, I/O trim keys, export. When an export finishes: **Copy file** (pastes straight into a chat app) and **Open folder** (with the file selected).
  Clips from 2026-12-25 on have the mix as audio track 1: preview and export must use the separate tracks after it, not all three.
  *Pass:* the trimmed video stream is copied, not re-encoded, mutes apply in both preview and export, and both buttons work.
  *Built 2026-12-25:* tray menu, "Browse clips", which runs `ClipsAndSnips.exe --browse` as its own process. Exports go to `Exports` in the clip folder and are never in the index, so the storage cap can't delete them. "Keep separate" puts the mix first and the single tracks after it. The tray and the browser share `clips.json` under a lock, so neither undoes the other's stars. Tests cover bit-identical video, the mutes and timing of exported sound, and the player without a window (seeks within 0.3 s, picture within 16 ms of the clock). Not tested: the editor on screen, mutes by ear, Copy file, Open folder, software-only decoding and other screen scalings.
  *Passed 2026-12-25:* you ran through stars, mutes, trim, export and the file buttons. Added afterwards and done: vertical volume meters beside the picture, one per track plus a master with a playback volume slider that leaves exports alone.
- [x] **M6: 20 MB export.** Same Copy file / Open folder buttons when it finishes.
  *Pass:* 15, 30 and 60 s clips all land under the cap, and you judge HUD text readable at each length.
  *Built 2026-12-25:* "Export under 19MB" beside the lossless button, with a forecast line that follows the trim and a Cancel button. It starts exactly at the mark, puts the unmuted tracks into one, and runs below normal priority. The limit is `exportLimitMB` in `config.json`, read when the browser opens. The table above holds for busy clips; one the recorder needed few bits for keeps 1080p60 at any length that fits. From real Stardew clips: 15 s at 1080p60 = 18.2 MB, 30 s at 1080p30 = 18.0 MB, 60 s at 720p30 = 17.7 MB (15 s to make), and a calm 60 s at 1080p60 = 3.9 MB. HUD text was readable in the one frame checked of each busy clip. Tests cover the limit, exact start, sound timing, mutes and cancelling. Not tested: the new controls on screen, fast motion by eye, 1440p, ultrawide and HEVC clips. The app now also ships `swscale-10.dll`.
  *Passed, recorded 2026-12-26:* AV1 exports of a chaotic Diablo IV clip (`Diablo IV 2026-12-26 07-13-29.mp4`), measured under the old 19 MB cap. All started on the exact frame:
  - 15 s (10.5 to 25.5 s): 18.48 MB, 1080p60, after an automatic retry pass.
  - 15 s, the busiest part (30.5 to 45.5 s): 18.65 MB, 1080p60.
  - 30 s (10.5 to 40.5 s): 18.71 MB, 1080p60.
  - 60 s (0.3 to 60.3 s): 18.67 MB, 900p30. A bit rough during heavy action, readable enough to share.
  - Discord inline playback: pass.

  The cap went up to 20 MB afterwards, which makes a busy 60 s clip 1080p30 in AV1 (900p30 in H.264). Not yet judged by eye.
- [x] **M7: Hardening + portable zip.** HDR-to-SDR, resolution changes, alt-tab, sleep/wake, laptops with two GPUs, Windows 10, and drawing the Windows mouse pointer in DDA recordings.
  *Pass:* runs from a different folder and drive with nothing else needed. A clean second PC is an optional check.
  *Built 2026-12-25:*
  - *HDR:* on an HDR monitor both backends capture in Windows' linear format and a shader converts it. SDR white lands at 243 of 255, to leave room for highlights. Switching HDR on or off is noticed within a second.
  - *Pointer:* drawn into DDA recordings, including pointers that invert what is under them.
  - *Interruptions:* sleep, a GPU driver reset, or moving to a monitor on another GPU ends the recording and starts a new one, so the buffer starts empty. Before, hours of sleep would have ended up in the next clip as silence and a frozen picture.
  - *Zip:* `cmake --build build --config Release --target portable` makes `portable/ClipsAndSnips-portable.zip` in the build folder, 53 MB (136 MB unpacked). Rebuilt 2026-12-26 with 70% AV1 bitrate (`3ba424b`) and the 20 MB export cap (`4ea72c5`). It holds no `config.json`: the app writes one on first run, with `exportLimitMB` at 20.
  - *Tests:* `picture_test` covers the pointer, HDR conversion, resolution changes with letterboxing, and the sleep check, on GPU textures without a window. The unpacked DLLs load from another drive with only System32 on the PATH.
  - *Not tested:* a real HDR monitor, real driver resets, two GPUs, and Windows 10. Optional, untested: a clean second PC. Game-only audio needs Windows 10 build 20348 or later; on older versions that track is silent.
  *Passed live, recorded 2026-12-26:*
  - Windows cursor in fullscreen, no trailing: pass.
  - Resolution change mid-session: pass.
  - Recovery after sleep and wake: pass.

### The window takes over from `config.json` and the tray menu
Agreed 2026-12-26, from your mockup. `config.json` stays as the storage; the window becomes the way to change it. One piece per session.

- [x] **P1: Rename to Clips and Snips.** Window titles, messages, tray, log, zip and `ClipsAndSnips.exe`. The hidden mutex and window class names keep the old name, so an old copy and a new one never record at once.
  *Pass:* the zip holds only the new names, and existing clips still show.
  *Built 2026-12-26:* all 7 headless tests pass, including the folder rule. `ClipsAndSnips-portable.zip` (53 MB) unpacks to a `ClipsAndSnips` folder with nothing under the old name. Not tested: the app running, so the tray, the messages and your existing clips in the library are still to be looked at. To upgrade, quit the old app first and copy `config.json` across.
- [x] **P2: Window shell.** The theme below, and the Library, Editor and Settings tabs. Left-clicking the tray icon opens the window; right-clicking still opens the menu.
  *Built 2026-12-26:* Release builds and all 7 headless tests pass, but none of them covers the window or the tray. Not tested: how it looks, the tabs, and the tray clicks. Settings is a placeholder until P3.
- [x] **P3: Settings that already exist.** Capture mode, buffer length, hotkey, chime, microphone, storage limit, clip folder, export size and codec, ignored apps. The tray and the window both write `config.json`, so neither may undo the other's change.
  *Built 2026-12-26:* the Settings tab also has frame rate, bitrate, encoder and recording codec. Both sides change the file through `ConfigFile`: it takes a lock, reads what is on disk, changes one setting and writes it back, and never writes over a broken file. The recorder picks a change up within a second; one that affects recording starts the buffer over. A lower storage limit, or a new folder already over it, asks before clips can be deleted. The window follows a changed clip folder at once.
  Release builds and all 7 headless tests pass, now including two copies of the settings changing the same file, and hotkey names. Not tested, as no window was opened: how the tab looks, every control, picking a hotkey or folder, and the running recorder reacting. Apps are still added to the ignored list from the tray, until P4.
- [x] **P4: Live link to the recorder.** Recording status, active game, buffer memory, target window, rename / reassign and ignore. The window stays a separate process, so a crash there can't lose the buffer.
  *Built 2026-12-26:* a status pill at the right of the tab bar on every tab, and a "Now recording" card at the top of Settings with the game and its own icon, buffer memory and target window. The recorder writes its state to shared memory that the window can only read, so it never waits for the window. The window looks twice a second.
  Choosing a target window is a message to the recorder. Picking the window already being recorded, or going back to automatic during a known game, keeps the buffer. Rename and ignore go through `config.json`, so the recorder follows within a second; the window moves existing clips itself, closing the open clip first if it is one of them. With nothing recording, both act on the last clip's app. Apps can be added to the ignored list from the open windows or by picking an exe, and ignoring one now also ends a recording of it started by hand.
  Release builds and all 7 headless tests pass, now including the shared state (also while it is being written) and reading icons. Not tested, as no window was opened: how the pill, card and rename box look, and every action against a running recorder.
- [x] **P5: Short tray menu.** Status, Save clip, Star last clip, Open Clips and Snips, Exit. Only after P3 and P4 have replaced everything it drops.
  *Built 2026-12-26:* checked in the code that the Settings tab covers everything dropped: clip folder, rename / reassign, ignore and stop ignoring, target window, storage limit and save sound. "Edit config.json" had no replacement, so the Settings tab now has that button at the bottom. It also works when the file is broken and everything else there is disabled. The tray's own rename dialog is gone.
  Release builds and all 7 headless tests pass, but none of them covers the tray or the window. Not tested: the menu on screen, its five items, and the new button.
- [x] **P6: New features.** Start with Windows, pause when the game is minimized, volume sliders and level meters.
  *Built 2026-12-26:* a General card in Settings has the two switches, both off by default. Start with Windows is a `Run` entry in the registry for this user. The recorder checks it at each start, so it follows a moved folder, and turning it off leaves another copy's entry alone. The window says so if Task Manager has the entry switched off.
  A pause cuts the time out of picture and sound alike. The buffer is kept, saving still works, and a clip goes straight from before the pause to after it. The tray and the window show "paused".
  The Sound card has a volume (0 to 200%) and a level meter for the PC's sound and the microphone. The volume is recorded into the clip, applies within a second and doesn't start the buffer over. Above 100%, loud parts are softened instead of clipped. The meters show the level after the volume, about 20 times a second, through the same shared memory that the window can only read.
  Release builds and all 7 headless tests pass, now including the new settings, the startup entry (under a test key), levels in the shared memory, volume, and pausing a track without a sound device. Not tested, as no window was opened: how the cards look, a real sign-in, pausing with a real game, and the sliders and meters with real sound.
- [x] **P7: Studio editor.** The Editor tab as a clip list, preview, trim / sound / export column and a full-width timeline.
  *Built 2026-12-26:* the filmstrip decodes one keyframe a second (at most 300 a clip) on its own thread and stops when the clip changes. The waveforms come from the sound the player already holds. Each track has a volume (0 to 200%) for the preview and both exports; at 100% a lossless export still copies the sound, otherwise it is encoded again, and separate tracks stay as recorded. Deleting asks first, goes to the Recycle Bin and refuses where there is none. "Save as" picks the name and folder. There is no hotkey marker, because a clip always ends at the press.
  Not tested, as no window was opened: how any of it looks, and every control.
  *Decluttered 2026-12-26:* panels are flat, the clip list can be hidden, and its star and delete icons show on hover or for the open clip. The shortcuts moved to the "?" tooltip, and the editor's level meters use the theme's colours and dim while nothing plays. Release builds and all 7 headless tests pass; how it looks isn't tested.
  *Trimming 2026-12-26:* one mauve bracket around the kept part, with wider handles outside it. Dragging a handle shows its picture and takes the playhead along; Shift makes it 10 times slower, and the wheel zooms around it. Playback stays inside the trim, so the parts outside can be scrubbed but not played. Release builds and all 7 headless tests pass; the look and the dragging aren't tested.
  *Polish 2026-12-26:* double-clicking a volume, the zoom or the inside of the bracket resets it. Copy file and Open folder moved from under the preview to under the Export button. Shift-dragging a handle shows its time above it, and the zoom reads "Fit" or "2.4x". Release builds and all 7 headless tests pass; the controls themselves aren't tested.
  *Trim range removed 2026-12-26:* the right panel is only audio tracks and export; trimming is by the bracket alone. The export forecast shows the kept length once the clip is trimmed. Release builds and all 7 headless tests pass; the look isn't tested.
  *Export presets 2026-12-26:* Original (lossless), Discord (size limit and codec from Settings) and YouTube, which encodes on the GPU (AV1 if it can, else H.264) at 24 Mbps or more, scaled up to 1440 lines if the clip has fewer, and at 60 fps at most. Its sound stays at 192 kbps: FFmpeg's AAC encoder hung at 384 in the export test. Not tried on a real upload yet.
  *Scrub bar 2026-12-27:* a bar with the whole clip replaces the level meter under the preview. Clicking or dragging it seeks, however far the timeline is zoomed in, and what the trim leaves out is dimmed. The meters of the single tracks stay. Release builds and all 7 headless tests pass; the look and the dragging aren't tested.
  *Export result 2026-12-27:* how an export went (length and size, or why it failed), the file name, Copy file and Open folder are one block under "Save as" in the right panel, for the open clip only. The line under the preview keeps the progress bar and other messages. All 7 headless tests pass; the look and the buttons aren't tested.
  *UI polish 2026-12-27:* Library: search, sort, "Hide exports", date headers (not when sorted by size), star and delete icons on hover, and a right-click menu to rename a clip, reassign it, or rename or merge its game (new clips follow if ticked). Editor: click the title to rename the clip, trim range above "Output", stronger dimming, mute and solo per track on the timeline; both also apply to the export. Settings: "Start recorder", and the storage ring shows clips against the limit when one is set. All 7 headless tests pass; the look, the clicks and starting the recorder aren't tested.
  *Old exports 2026-12-27:* when the tray app starts and after each Discord export, only the 15 newest videos directly in `Exports` stay; older ones are deleted for good. The export just made and files changed in the last minute are spared and not counted, as are files not named the way the app names exports. Nothing is deleted while `clips.json` is missing or damaged. `library_test` covers it; the two calls in the app aren't tested.

Where it differs from the mockup:
- *Audio:* a System / Game only / Game + Discord / Off picker plus the microphone. System and game are never both recorded, as that would double the game's sound.
- *Exports:* the size limit and codec, not on/off presets. Lossless or small is chosen per clip.
- *Skip desktop recording:* left out. Automatic capture already records only games.
- *Ignored apps:* not "Ignored Apps & Overlays". Ignoring a program doesn't stop its overlay interfering with DDA.
- *Storage ring:* the ring is the storage limit, or the whole drive without one; free space is an empty section, and the note says "Oldest unstarred clips are deleted".
- *Cover art:* the game's own icon, because covers would need networking.
- *Notification bell:* left out; there is no history to show.
- *Clip folder:* changing it affects new clips only. The window says that existing clips stay in the old folder and leave the library view.

**Theme:** your five colours with the light and dark roles swapped. A lavender window is about 68% as bright as white, a flashbang beside a dark game. Ratios are WCAG contrast; text needs 4.5, controls 3.
| Role | Colour | Contrast |
|---|---|---|
| Window background | `#25212c`, a darker plum-charcoal | |
| Panels | `#332e3c` plum-charcoal | |
| Text, switches that are on | `#d8d4f2` lavender | 11.0 on the window, 9.2 on panels |
| Borders of controls, secondary text | `#c4b2bc` dusty mauve | 7.8 / 6.5 |
| Hints, secondary accents | `#a29587` taupe | 5.4 / 4.5 |
| Selected and primary buttons | `#846c5b` warm brown, with white text | white on it 4.9 |

Brown is only 2.7 against panels, so a brown control there also gets a mauve border. Brown is never used for text. The Settings tab draws borders at 60% mauve, 3.4 on panels.

Files for M1: `CMakeLists.txt`, `src/main.cpp`, `src/capture_wgc.*`, `src/capture_dda.*`, `src/capture_switch.*`, `src/converter.*`, `src/encoder.*`, `src/muxer.*`. M3 added `src/audio_*`. M4 added `src/tray.cpp`, `game_detect`, `clip_library`, `config`, `chime` and `session` (the recording loop, out of `main.cpp`). M5 added `browser_ui`, `player`, `thumbnails`, `media_file` and `exporter`, and Dear ImGui 1.93.1 in `third_party/imgui`. M6 added `sized_export`. M7 added `displays`, `pointer`, `sleep_watch.h` and `shaders.hlsl`. P4 added `recorder_link` and `app_icon`. P6 added `startup`, `pause_clock.h` and `track_volume.h`.

## Verification
- **Files:** `ffprobe` checks codec, resolution, frame timing, track count and size.
- **Buffer:** a unit test covers eviction and keyframe-aligned starts; Resource Monitor confirms no clip data is written before the hotkey.
- **Sync:** record a flash-and-beep test clip and measure the offset.
- **Overhead:** repeat the M0 comparison after M3 and M7.
- **Another PC:** `ClipsAndSnips-cli --hw-test [--bench]`, beside the FFmpeg DLLs, prints what its GPU, encoders and capture can do. FFmpeg 9.1's NVENC needs NVIDIA driver 610.00 or newer; an older one records with x264.
- **Not testable on this PC alone:** GPU vendors it doesn't have. Those stay marked "untested" until tried on other machines.

## Known limits
- Exclusive fullscreen on a setup listed under "DDA gaps" needs borderless mode.
- Zero overhead isn't possible. The goal is a cost you can't notice, measured rather than assumed.
