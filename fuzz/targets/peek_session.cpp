// A .peek session file, built from the input so the fuzzer works on the JSON and the entries
// rather than on zip CRCs: the input is entries, each [name, NUL][u32 length][bytes], stored
// uncompressed into a zip in a temp file, which SessionSerializer::Read then opens.

#include "../../src/core/SessionSerializer.h"
#include "../FuzzInput.h"
#include "../FuzzTarget.h"
#include "../TempFile.h"

#include <zip.h>

#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(peek_session)
{
    static adm::fuzz::TempFile file(".peek");
    const std::string path = file.Write(nullptr, 0);

    int err = 0;
    zip_t* archive = zip_open(path.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &err);
    if (!archive)
        return 0;
    adm::fuzz::FuzzInput in(data, size);
    for (int n = 0; n < 32 && in.Remaining() > 0; ++n) {
        const std::string name = in.String(128);
        const auto bytes = in.Sized();
        if (name.empty())
            continue;
        zip_source_t* src = zip_source_buffer(archive, bytes.data(), bytes.size(), 0);
        if (!src)
            continue;
        const zip_int64_t index = zip_file_add(archive, name.c_str(), src, ZIP_FL_OVERWRITE);
        if (index < 0) {
            zip_source_free(src);
            continue;
        }
        zip_set_file_compression(archive, static_cast<zip_uint64_t>(index), ZIP_CM_STORE, 0);
    }
    if (zip_close(archive) != 0) {
        zip_discard(archive);
        return 0;
    }

    adm::core::PeekSession session;
    std::string error;
    (void)adm::core::SessionSerializer::Read(path, session, error);
    return 0;
}
