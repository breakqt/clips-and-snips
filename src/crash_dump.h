#pragma once

// On an unhandled exception, adds a line to ClipsAndSnips.log and writes
// ClipsAndSnips-crash.dmp, both next to the exe. The process then ends without a dialog.
void installCrashDump();
