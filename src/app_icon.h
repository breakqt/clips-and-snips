#pragma once
#include <cstdint>
#include <string>
#include <vector>

// A program's own icon as size x size BGRA pixels, top row first, alpha not multiplied in.
// Empty if it has none. Only the file itself is read.
std::vector<uint32_t> appIcon(const std::wstring& exe, int size);
