#pragma once

// Checks this PC's GPU, FFmpeg's encoders, the app's own choice between them and screen capture, and
// prints a PASS / WARN / FAIL / SKIP table. Opens no window and writes no file.
// bench also times the recording encoder. Returns the exit code: 1 if anything failed.
int runHwTest(bool bench);
