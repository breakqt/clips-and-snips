Clips and Snips
A small, local-only replay clipper for Windows.

GETTING STARTED
1. Extract the whole zip to a normal folder, such as one in Documents. Don't
   run it from inside the zip or put it in Program Files.
2. Open ClipsAndSnips.exe. If Windows shows "Windows protected your PC", click
   "More info", then "Run anyway". It appears because the app isn't signed.
3. Finish the short setup, then play. The app sits in the tray and records the
   last minute of your game, kept in memory only.
4. Press Alt+F10 to save a clip. You can change the hotkey in Settings.

To see your clips, left-click the tray icon or open ClipsAndSnips.exe again.
To exit, right-click the tray icon and choose Exit.

LICENSE
Copyright (C) 2026 breakqt

Clips and Snips is free software: you can redistribute it and/or modify it
under the terms of the GNU General Public License, version 3, as published by
the Free Software Foundation. It comes with ABSOLUTELY NO WARRANTY. The full
text is in the LICENSE file.

It bundles FFmpeg, in a build that is also licensed under GPLv3, and Dear
ImGui, under the MIT license. Their license texts are in the "licenses" folder
next to the app, and in third_party/ffmpeg and third_party/imgui when building
from source.

SOURCE CODE
Clips and Snips:  https://github.com/breakqt/clips-and-snips

The FFmpeg DLLs come unmodified from this BtbN build, which is unpacked to
third_party/ffmpeg when building from source:

Version:          n8.1.3-1018-g945159fc5b-20261130 (win64, GPL, shared)
FFmpeg commit:    945159fc5ba05803b630b64bfe62ace6d50b85ad
BtbN release tag: autobuild-2026-11-30-12-45
BtbN commit:      c749f2e6531ef8ff4b83c5babe7af739d5243aa6
SHA-256 of zip:   c857d67074b27ebbe31f22aaffea840dbf471d199c141b7fa89f1f18c28c4022
Zip:              ffmpeg-n8.1.3-1018-g945159fc5b-win64-gpl-shared-8.1.zip

Written offer: for at least three years after you receive a copy of this
program, you can get the complete corresponding source code for both Clips and
Snips and the exact FFmpeg build named above, for no more than the cost of
sending it. Ask at https://github.com/breakqt/clips-and-snips/issues
