# Clips and Snips: plan

A small, local-only replay clipper for Windows: a RAM-only buffer, a save hotkey, separate sound tracks, per-game folders, quick trimming and small exports. Called Clipper until 2026-12-26. All milestones are done; the history is in git.

## Next
- [x] **Swap FFmpeg to the BtbN `n9.1` build** (win64, GPL, shared): `n9.1-63-g97bfcd7fe3` from `autobuild-2026-12-27-12-42`, all 13 tests pass. The exact tag, commits and checksum are in `README.txt`; update them with every swap. The zip is kept in `third_party/_dl`.
- [ ] Run `ClipsAndSnips-cli --hw-test --bench` on the new FFmpeg while no game is running. Then the rollback, `third_party/_dl/ffmpeg-9.1-full_build-shared.zip`, can go.

## Decisions
- **Native capture, not libobs.** No injection, so nothing touches the game process. The price: A/V sync and the capture edge cases are ours.
- **Two capture backends, never both at once on one monitor.** WGC captures the game window. Desktop Duplication (DDA) takes over only while the game is in front and exactly fills its monitor with nothing on top, so the desktop is never recorded. After three interruptions in 20 s, DDA waits for 3 s of steady fullscreen.
- **Interruptions:** sleep, a driver reset or a move to another GPU ends the recording and starts an empty buffer.
- **One exe, two processes.** The tray recorder stays small; the window (`--browse`) can crash without losing the buffer. It reads the recorder's state from shared memory it can't write to.
- **`config.json` is the storage, the window is the way to change it.** Both processes edit it and `clips.json` under a lock, starting from what is on disk.
- **Frames stay on the GPU** from capture to encoder, 60 fps by default. Encoders are chosen by a test encode, not the GPU's name: the game GPU's own, another GPU's, then x264. One that fails while recording is skipped until the app restarts. H.264 by default, HEVC above 4096 wide, AV1 optional at 70% of the bitrate.
- **Buffer:** encoded packets in one locked block, sized at 1.4x the bitrate, at most 4 GB or a quarter of the PC's RAM.
- **Sound:** a clip starts with a mix, because most players only play the first track; the separate tracks follow. Sources are system, game only, game + Discord, or none, plus the microphone. A lost device is filled with silence and reopened.
- **Game detection:** by path only, from Steam, Epic, GOG, Battle.net, Xbox and Windows' own list. Choices are remembered per exe.
- **Deleting:** the storage limit is off until set, and removes only the oldest unstarred clips the app recorded. With a limit set, only the 15 newest exports are kept; with it off, none are deleted.
- **Exports:** the window offers Discord and YouTube. Lossless and separate tracks remain in `exporter`, used only by tests. Discord is two-pass x264 or SVT-AV1 under 20, 50 or 100 MB, dropping frame rate before resolution, with sound at -16 LUFS (at most +12 dB). YouTube is a GPU encode with at least 1440 lines and 24 Mbps. Sound stays at 192 kbps, because FFmpeg's AAC encoder can hang at 384.
- **Private and portable:** no networking code. Settings, log and crash dumps sit beside the exe. FFmpeg ships with the app; its GPL build means a distributed app must be GPL-compatible.
- **Old names kept on purpose:** the hidden mutex and window classes, so an old copy and a new one never record at once, and `Videos\Clipper` if that folder exists.

## Files
- **App:** `tray`, `chime`, `crash_dump`, `startup`, `hotkey`, `app.rc`. **Command line:** `main`, `hw_test`.
- **Window:** `browser_ui`, `browser_ui_helpers` (no ImGui, so tests can call it), `player`, `thumbnails`, `app_icon`, `recycle`.
- **Capture:** `capture_wgc`, `capture_dda`, `capture_switch`, `fullscreen_gate.h`, `converter`, `shaders.hlsl`, `pointer`, `displays`, `window_info`.
- **Recording:** `session`, `encoder`, `ring_buffer`, `locked_memory`, `clip_saver`, `muxer`, `pause_clock.h`, `sleep_watch.h`, `recorder_link`.
- **Sound:** `audio_wasapi`, `audio_track`, `audio_timeline`, `audio_mix`, `mic_balance.h`, `track_volume.h`.
- **Clips and settings:** `config`, `clip_library`, `game_detect`, `media_file`, `exporter`, `sized_export`. **Shared:** `common.h`, `text.h`, `ff.h`, `ff_log`.

## Theme
Contrast is WCAG, on the window / on panels. Text needs 4.5, controls 3.

| Role | Colour | Contrast |
|---|---|---|
| Window, panels | `#26222f`, `#302b3b` | |
| Text, primary button | `#d8d4f2` lavender | 10.8 / 9.5 |
| Secondary text, borders | `#bdb5ca` mauve | 7.9 / 6.9 |
| Hints | `#a29587` taupe | 5.3 / 4.7 |
| Selected rows, controls that are on | `#846c5b` brown, white text on it 4.9 | 3.2 / 2.8 |

## Tests
13 CTest entries, none of which opens a window: `audio`, `buffer`, `library`, `mix`, `picture`, `export`, `encoder`, `ui_titles`, `ui_times`, `ui_storage`, `ui_tracks`, `ui_memory` and `hardware` (`ClipsAndSnips-cli --hw-test`). Not registered: `player_test` needs a clip; `swap_test` needs real sound devices; `fullscreen_window` and `flash_beep` open windows.

Passed in real use: Diablo IV (+2.1% average fps, -4.0% 1% low; AV1 recording at 1080p60), Stardew Valley (48 minutes, flat memory, device hot-swap), League of Legends (hotkey), sleep and wake, resolution changes, AV1 playback in Discord.

## Untested
- **Hardware:** NVENC, QSV, older AMD GPUs, two GPUs, Windows 10, a real HDR monitor, real driver resets, a clean second PC.
- **Capture:** a game in proven true exclusive fullscreen, OpenGL games, Epic, GOG and Xbox games.
- **Recording:** an hour of real buffering, game-only sound with a real game, AV1's fps cost and quality against H.264.
- **Window:** no automated test covers how it looks or its clicks and drags. A YouTube export hasn't been uploaded.

## Known limits
- DDA can't do rotated monitors, NVIDIA Surround and some two-GPU laptops. Those need borderless mode.
- Notifications and overlays drawn over a game can appear in DDA recordings.
- Capturing one app's sound needs Windows 10 build 20348 or later; before that the track is silent.
- FFmpeg 9.1's NVENC needs NVIDIA driver 610.00 or newer. An older one records with x264.
- Recording at another resolution and joining clips don't exist.
