#pragma once
#include "common.h"
#include <vector>

// A mouse pointer as two layers of BGRA pixels: one blended over the picture by
// its alpha, then one whose bits are flipped (the old text cursor, for example).
struct PointerShape {
    int width = 0, height = 0;
    std::vector<uint32_t> color, flip;
};

// The pointer Windows reports apart from the duplicated picture.
struct Pointer {
    bool visible = false;
    POINT at{};  // top left corner, in the picture
    PointerShape shape;
    uint64_t version = 0;  // goes up with every new shape
};

// Empty if the description and the data don't match.
PointerShape decodePointer(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info, const std::vector<uint8_t>& data);
