#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace adm::core {

// Puts a still image on the system clipboard.
//
// `rgb` is a tightly packed, top-row-first RGB8 buffer of `width` * `height` * 3 bytes - the shape
// AmigaEmulator hands back from its display texture. Windows writes a CF_DIB directly; the other
// platforms have no in-process clipboard API worth linking, so the image is written to a temporary
// PNG and handed to the platform's clipboard tool (osascript on macOS, xclip on Linux).
//
// Returns false and fills `outError` with something worth showing the user on failure.
bool CopyImageToClipboard(const uint8_t* rgb, int width, int height, std::string& outError);

// Whether the system clipboard holds a still image, without opening it. Windows only (a DIB);
// false elsewhere, where finding out means running the platform's clipboard tool.
bool ClipboardHasImage();

// Reads the system clipboard's image as a tightly packed, top-row-first RGB8 buffer. Windows
// only: CF_DIB at 1, 4, 8, 24 or 32 bits a pixel (alpha dropped). False, with `outError` empty,
// when there is no image; with the reason when there is one it cannot read.
bool ReadImageFromClipboard(std::vector<uint8_t>& rgb, int& width, int& height,
                            std::string& outError);

} // namespace adm::core
