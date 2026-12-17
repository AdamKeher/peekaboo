#include "BlankDisk.h"

#include "AdfWrapper.h"

namespace adm::core::blank_disk {

namespace {
constexpr size_t kHdBytes = 1802240;
constexpr uint8_t kMaxFormattableFlags = 5; // FFS | INTL | DIRCACHE combinations ADFlib writes
} // namespace

std::optional<uint8_t> DosFlags(const std::vector<uint8_t>& image)
{
    if (image.size() < 4 || image[0] != 'D' || image[1] != 'O' || image[2] != 'S')
        return std::nullopt;
    return image[3];
}

bool CanMakeHd(const std::vector<uint8_t>& ddTemplate)
{
    const auto flags = DosFlags(ddTemplate);
    return flags && *flags <= kMaxFormattableFlags;
}

std::optional<std::vector<uint8_t>> MakeHd(const std::vector<uint8_t>& ddTemplate)
{
    if (!CanMakeHd(ddTemplate))
        return std::nullopt;
    const uint8_t flags = *DosFlags(ddTemplate);

    std::string label = "Empty";
    {
        AdfHandler source;
        if (source.Mount(ddTemplate))
            label = source.GetDiskInfo().name;
    }

    // A scratch image, never a document: AdfHandler defaults to write-protected, which is
    // right for images the user opens and wrong for this.
    AdfHandler hd;
    hd.SetWriteProtected(false);
    if (!hd.Mount(std::vector<uint8_t>(kHdBytes, 0)) || !hd.FormatDosType(label, flags))
        return std::nullopt;
    return hd.GetFileContent();
}

} // namespace adm::core::blank_disk
