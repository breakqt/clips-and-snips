#pragma once
#include <filesystem>

// Moves a file to the Recycle Bin, without asking. Throws, and leaves the file alone,
// where that isn't possible: it is never deleted for good. The thread needs COM.
void recycle(const std::filesystem::path& file);
