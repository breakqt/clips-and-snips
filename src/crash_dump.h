#pragma once

// On an unhandled exception or abort(), on any thread, adds a line to ClipsAndSnips.log and writes
// ClipsAndSnips-crash.dmp, both next to the exe. The process then ends without a dialog.
void installCrashDump();
