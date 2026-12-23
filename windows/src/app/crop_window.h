// The crop window: picks the region to export by clicking a picture, dragging on a preview frame, or typing
// exact pixels. Counterpart of App/CropEditor.swift.
#pragma once

#include <windows.h>

#include <optional>

#include "export/crop.h"
#include "export/sequence.h"
#include "vbn_decode.h"

namespace vbnx {

struct CropRequest {
    Sequence sequence;          // previewed
    vbn::Header header;         // of its frames
    std::optional<Crop> crop;   // in: where to start; out: the choice, none for the whole frame
    Format format = Format::png;
    bool isBatch = false;       // several sequences share the crop
};

/// Runs the window over `owner`. True when the user pressed Done.
bool showCropWindow(HINSTANCE instance, HWND owner, CropRequest& request);

}  // namespace vbnx
