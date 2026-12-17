// A DMS archive: the track list the disk browser shows (DmsParser) and the decompression to an
// ADF (DmsConverter, over xdms). Both read a path, so the input goes through a temp file.
//
// DMS guards its file header, every track header and every track's packed data with a CRC, so
// almost every mutation would stop at the first check. The CRCs are recomputed over the mutated
// bytes before the file is written, to fuzz what lies behind them: the track walk and the
// decompressors.

#include "../../src/core/DmsConverter.h"
#include "../../src/core/DmsParser.h"
#include "../FuzzTarget.h"
#include "../TempFile.h"

extern "C" {
#include "cdata.h"
#include "crc_csum.h"
}

#include <vector>

namespace {

constexpr size_t kHeaderLen = 56;
constexpr size_t kTrackHeaderLen = 20;

void Put16(uint8_t* p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

void FixCrcs(std::vector<uint8_t>& d)
{
    if (d.size() < kHeaderLen || d[0] != 'D' || d[1] != 'M' || d[2] != 'S' || d[3] != '!')
        return;
    Put16(&d[kHeaderLen - 2], CreateCRC(&d[4], kHeaderLen - 6));
    size_t pos = kHeaderLen;
    while (pos + kTrackHeaderLen <= d.size() && d[pos] == 'T' && d[pos + 1] == 'R') {
        uint8_t* th = &d[pos];
        const size_t packed = static_cast<size_t>((th[6] << 8) | th[7]);
        const size_t data = pos + kTrackHeaderLen;
        if (packed <= d.size() - data)
            Put16(&th[16], CreateCRC(&d[data], static_cast<ULONG>(packed)));
        Put16(&th[kTrackHeaderLen - 2], CreateCRC(th, kTrackHeaderLen - 2));
        pos = data + packed;
    }
}

} // namespace

PEEKABOO_FUZZ_TARGET(dms)
{
    static adm::fuzz::TempFile file(".dms");
    std::vector<uint8_t> bytes(data, data + size);
    FixCrcs(bytes);
    const std::string path = file.Write(bytes.data(), bytes.size());
    (void)adm::core::DmsParser::Parse(path);
    (void)adm::core::DmsConverter::ConvertToBuffer(path);
    return 0;
}
