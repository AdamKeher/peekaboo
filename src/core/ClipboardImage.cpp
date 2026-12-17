#include "ClipboardImage.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <chrono>
#include <filesystem>

#include <stb_image_write.h> // declarations only; implementation in external/stb/stb_image_write_impl.cpp
#endif

namespace adm::core {

#ifdef _WIN32

// CF_DIB is a BITMAPINFOHEADER followed by the pixels, bottom row first, in BGR order, with every
// row padded out to a 4-byte boundary. Every Windows image consumer understands it, which the
// newer CF_DIBV5 cannot be relied on for.
bool CopyImageToClipboard(const uint8_t* rgb, int width, int height, std::string& outError)
{
    if (!rgb || width <= 0 || height <= 0) {
        outError = "no image to copy";
        return false;
    }

    const size_t srcStride = static_cast<size_t>(width) * 3;
    const size_t dstStride = (srcStride + 3) & ~static_cast<size_t>(3);
    const size_t pixelBytes = dstStride * static_cast<size_t>(height);

    HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixelBytes);
    if (!handle) {
        outError = "out of memory building the clipboard bitmap";
        return false;
    }

    auto* header = static_cast<BITMAPINFOHEADER*>(GlobalLock(handle));
    if (!header) {
        GlobalFree(handle);
        outError = "could not lock the clipboard bitmap";
        return false;
    }

    *header = BITMAPINFOHEADER{};
    header->biSize = sizeof(BITMAPINFOHEADER);
    header->biWidth = width;
    header->biHeight = height; // positive: bottom-up
    header->biPlanes = 1;
    header->biBitCount = 24;
    header->biCompression = BI_RGB;
    header->biSizeImage = static_cast<DWORD>(pixelBytes);

    auto* dst = reinterpret_cast<uint8_t*>(header + 1);
    for (int y = 0; y < height; ++y) {
        const uint8_t* src = rgb + static_cast<size_t>(height - 1 - y) * srcStride;
        uint8_t* row = dst + static_cast<size_t>(y) * dstStride;
        for (int x = 0; x < width; ++x, src += 3, row += 3) {
            row[0] = src[2];
            row[1] = src[1];
            row[2] = src[0];
        }
        // Zero the alignment padding rather than leaving whatever GlobalAlloc handed us.
        for (size_t pad = srcStride; pad < dstStride; ++pad)
            dst[static_cast<size_t>(y) * dstStride + pad] = 0;
    }
    GlobalUnlock(handle);

    if (!OpenClipboard(nullptr)) {
        GlobalFree(handle);
        outError = "another application is holding the clipboard open";
        return false;
    }
    EmptyClipboard();
    // On success the clipboard owns the handle and must not be freed here.
    if (!SetClipboardData(CF_DIB, handle)) {
        CloseClipboard();
        GlobalFree(handle);
        outError = "the clipboard rejected the image";
        return false;
    }
    CloseClipboard();
    return true;
}

bool ClipboardHasImage() { return IsClipboardFormatAvailable(CF_DIB) != 0; }

namespace {

int MaskShift(DWORD mask)
{
    int s = 0;
    while (mask && !(mask & 1)) {
        mask >>= 1;
        ++s;
    }
    return s;
}

// A DIB (a BITMAPINFOHEADER or a later one, the colour masks or palette, the pixels) to RGB8.
bool DibToRgb(const uint8_t* dib, size_t size, std::vector<uint8_t>& rgb, int& width, int& height,
              std::string& outError)
{
    if (size < sizeof(BITMAPINFOHEADER)) {
        outError = "the clipboard's bitmap is truncated";
        return false;
    }
    BITMAPINFOHEADER h;
    std::memcpy(&h, dib, sizeof h);
    const int bits = h.biBitCount;
    const bool bitfields = h.biCompression == BI_BITFIELDS;
    if (h.biSize < sizeof h || h.biWidth <= 0 || h.biHeight == 0 || h.biWidth > 32768 ||
        std::abs(h.biHeight) > 32768 || (h.biCompression != BI_RGB && !bitfields) ||
        (bits != 1 && bits != 4 && bits != 8 && bits != 24 && bits != 32) ||
        (bitfields && bits != 32)) {
        outError = "the clipboard's bitmap is in a form this cannot read";
        return false;
    }
    width = h.biWidth;
    height = std::abs(h.biHeight);
    const bool topDown = h.biHeight < 0;
    size_t offset = h.biSize;
    DWORD masks[3] = {0x00FF0000, 0x0000FF00, 0x000000FF};
    if (bitfields) {
        // In a BITMAPINFOHEADER the masks follow it; later headers hold them.
        const size_t at = h.biSize == sizeof h ? sizeof h : 40;
        if (at + 12 > size) {
            outError = "the clipboard's bitmap is truncated";
            return false;
        }
        std::memcpy(masks, dib + at, 12);
        if (h.biSize == sizeof h)
            offset += 12;
    }
    const uint8_t* palette = nullptr;
    size_t colours = 0;
    if (bits <= 8) {
        colours = h.biClrUsed ? h.biClrUsed : (size_t{1} << bits);
        palette = dib + offset;
        offset += colours * 4;
    }
    const size_t stride = ((static_cast<size_t>(width) * bits + 31) / 32) * 4;
    if (offset + stride * height > size) {
        outError = "the clipboard's bitmap is truncated";
        return false;
    }
    const int shifts[3] = {MaskShift(masks[0]), MaskShift(masks[1]), MaskShift(masks[2])};
    rgb.assign(static_cast<size_t>(width) * height * 3, 0);
    for (int y = 0; y < height; ++y) {
        const uint8_t* src = dib + offset + stride * (topDown ? y : height - 1 - y);
        uint8_t* dst = rgb.data() + static_cast<size_t>(y) * width * 3;
        for (int x = 0; x < width; ++x, dst += 3) {
            if (bits == 32) {
                DWORD v;
                std::memcpy(&v, src + x * 4, 4);
                for (int c = 0; c < 3; ++c)
                    dst[c] = static_cast<uint8_t>((v & masks[c]) >> shifts[c]);
            } else if (bits == 24) {
                dst[0] = src[x * 3 + 2];
                dst[1] = src[x * 3 + 1];
                dst[2] = src[x * 3 + 0];
            } else {
                const int perByte = 8 / bits;
                const int shift = (perByte - 1 - x % perByte) * bits;
                const size_t i = (src[x / perByte] >> shift) & ((1u << bits) - 1);
                if (i < colours) {
                    dst[0] = palette[i * 4 + 2];
                    dst[1] = palette[i * 4 + 1];
                    dst[2] = palette[i * 4 + 0];
                }
            }
        }
    }
    return true;
}

} // namespace

bool ReadImageFromClipboard(std::vector<uint8_t>& rgb, int& width, int& height,
                            std::string& outError)
{
    outError.clear();
    if (!IsClipboardFormatAvailable(CF_DIB))
        return false;
    if (!OpenClipboard(nullptr)) {
        outError = "another application is holding the clipboard open";
        return false;
    }
    bool ok = false;
    if (HANDLE handle = GetClipboardData(CF_DIB)) {
        if (const auto* dib = static_cast<const uint8_t*>(GlobalLock(handle))) {
            ok = DibToRgb(dib, GlobalSize(handle), rgb, width, height, outError);
            GlobalUnlock(handle);
        }
    }
    CloseClipboard();
    return ok;
}

#else

bool ClipboardHasImage() { return false; }

bool ReadImageFromClipboard(std::vector<uint8_t>&, int&, int&, std::string& outError)
{
    outError.clear();
    return false;
}

namespace {

// A per-call temp filename: two copies in flight would otherwise fight over one path.
std::filesystem::path MakeTempPngPath()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
           ("peekaboo-clipboard-" + std::to_string(stamp) + ".png");
}

} // namespace

bool CopyImageToClipboard(const uint8_t* rgb, int width, int height, std::string& outError)
{
    if (!rgb || width <= 0 || height <= 0) {
        outError = "no image to copy";
        return false;
    }

    std::error_code ec;
    const std::filesystem::path png = MakeTempPngPath();
    if (!stbi_write_png(png.string().c_str(), width, height, 3, rgb, width * 3)) {
        outError = "could not write the temporary PNG";
        return false;
    }

    // The path is one we just generated, so there is no injection surface in the quoting below.
#ifdef __APPLE__
    // osascript reads the file and exits, so the temporary can go straight afterwards.
    // «class PNGf» in UTF-8. The literal is split after \xab because a hex escape runs on
    // through every hex digit that follows it: "\xabclass" would be read as \xabc.
    const std::string cmd = "/usr/bin/osascript -e 'set the clipboard to (read (POSIX file \"" +
                            png.string() +
                            "\") as \xc2\xab"
                            "class PNGf\xc2\xbb)' >/dev/null 2>&1";
    const int rc = std::system(cmd.c_str());
    std::filesystem::remove(png, ec);
    if (rc != 0) {
        outError = "osascript could not put the image on the clipboard";
        return false;
    }
    return true;
#else
    // xclip has to be probed separately. The launch below ends in '&', so the shell forks and
    // exits 0 whether or not xclip exists - checking the return of that command can never report
    // a missing binary.
    if (std::system("command -v xclip >/dev/null 2>&1") != 0) {
        std::filesystem::remove(png, ec);
        outError = "could not run xclip - install xclip to copy images to the clipboard";
        return false;
    }

    // xclip backgrounds itself and serves the selection from memory for as long as it owns it, so
    // the call returns immediately - and the temporary is left in place rather than raced against.
    const std::string cmd =
        "xclip -selection clipboard -t image/png -i '" + png.string() + "' >/dev/null 2>&1 &";
    if (std::system(cmd.c_str()) != 0) {
        std::filesystem::remove(png, ec);
        outError = "could not start xclip";
        return false;
    }
    return true;
#endif
}

#endif

} // namespace adm::core
