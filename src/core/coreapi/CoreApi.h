#pragma once

// CoreApi.h - the C++ side of peekaboo_core.h: RAII for a PkcCore, spans and strings for the
// buffers, and pkc::Result<T> for the status. AmigaEmulator talks to a core through this.

#include "peekaboo_core.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace adm::pkc {

// A file of a .zip or .7z, as list_archive gives it: its path below the folder extract_archive
// writes to ('/'-separated UTF-8) and the bytes the archive says it holds, which is what is
// unpacked and written.
struct ArchiveFile
{
    std::string path;
    uint64_t bytes = 0;
};

// What a call came back with: a PkcStatus, the value when it worked, and last_error()'s text
// taken at the failure (the core's text is per thread and the next call replaces it). Shaped
// like std::expected (C++23) so it can become one: has_value(), value(), error(), operator bool.
template <class T> class [[nodiscard]] Result
{
public:
    Result(T value) : m_status(PKC_OK), m_value(std::move(value)) {}
    static Result Fail(PkcStatus status, std::string text)
    {
        Result r;
        r.m_status = status;
        r.m_error = std::move(text);
        return r;
    }

    bool has_value() const { return m_status == PKC_OK; }
    explicit operator bool() const { return has_value(); }
    PkcStatus status() const { return m_status; }
    const std::string& error() const { return m_error; }

    T& value() { return m_value; }
    const T& value() const { return m_value; }
    T& operator*() { return m_value; }
    const T& operator*() const { return m_value; }
    T* operator->() { return &m_value; }
    const T* operator->() const { return &m_value; }
    T value_or(T other) const { return has_value() ? m_value : std::move(other); }

private:
    Result() = default;
    PkcStatus m_status = PKC_E_INTERNAL;
    T m_value{};
    std::string m_error;
};

template <> class [[nodiscard]] Result<void>
{
public:
    Result() = default;
    static Result Fail(PkcStatus status, std::string text)
    {
        Result r;
        r.m_status = status;
        r.m_error = std::move(text);
        return r;
    }

    bool has_value() const { return m_status == PKC_OK; }
    explicit operator bool() const { return has_value(); }
    PkcStatus status() const { return m_status; }
    const std::string& error() const { return m_error; }

private:
    PkcStatus m_status = PKC_OK;
    std::string m_error;
};

using Status = Result<void>;

// A struct the core fills in, with `size` set as the ABI asks.
template <class T> T Sized()
{
    T value{};
    value.size = static_cast<uint32_t>(sizeof(T));
    return value;
}

// One machine: a PkcCore and the table that drives it. Move-only; destroying it destroys the
// machine (not the library, which whoever loaded it unloads). Every call on an empty Core
// returns PKC_E_STATE.
class Core
{
public:
    Core() = default;
    Core(const PkcApi* api, PkcCore* core) : m_api(api), m_core(core) {}
    ~Core() { Reset(); }

    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;
    Core(Core&& other) noexcept
        : m_api(std::exchange(other.m_api, nullptr)), m_core(std::exchange(other.m_core, nullptr))
    {
    }
    Core& operator=(Core&& other) noexcept
    {
        if (this != &other) {
            Reset();
            m_api = std::exchange(other.m_api, nullptr);
            m_core = std::exchange(other.m_core, nullptr);
        }
        return *this;
    }

    // Through the table's create().
    static Result<Core> Create(const PkcApi* api, const PkcHost& host)
    {
        if (!api || !api->create)
            return Result<Core>::Fail(PKC_E_ARGUMENT, "no core API");
        PkcCore* core = nullptr;
        const PkcStatus s = api->create(&host, &core);
        if (s != PKC_OK)
            return Result<Core>::Fail(s, api->last_error());
        return Core(api, core);
    }

    void Reset()
    {
        if (m_api && m_core)
            m_api->destroy(m_core);
        m_core = nullptr;
        m_api = nullptr;
    }

    bool valid() const { return m_api != nullptr && m_core != nullptr; }
    explicit operator bool() const { return valid(); }
    const PkcApi* api() const { return m_api; }
    PkcCore* handle() const { return m_core; }
    const char* version() const { return m_api ? m_api->version : ""; }

    // ---- Lifecycle and configuration

    Result<PkcCaps> GetCaps() const { return Fill<PkcCaps>(&PkcApi::get_caps); }
    Status Configure(const std::string& uaeText) const
    {
        return Call([&] { return m_api->configure(m_core, uaeText.c_str()); });
    }
    // No machine: configure(NULL).
    Status Unconfigure() const
    {
        return Call([&] { return m_api->configure(m_core, nullptr); });
    }
    Result<PkcApplyResult> ApplyConfig(const std::string& lines) const
    {
        auto result = Sized<PkcApplyResult>();
        if (Status s = Call([&] { return m_api->apply_config(m_core, lines.c_str(), &result); });
            !s)
            return Result<PkcApplyResult>::Fail(s.status(), s.error());
        return result;
    }
    Result<std::string> GetConfig(uint32_t what = PKC_CONFIG_EFFECTIVE) const
    {
        if (!valid())
            return Result<std::string>::Fail(PKC_E_STATE, "no core");
        size_t needed = 0;
        PkcStatus s = m_api->get_config(m_core, what, nullptr, 0, &needed);
        if (s != PKC_OK && s != PKC_E_BUFFER)
            return Result<std::string>::Fail(s, m_api->last_error());
        std::string text(needed, '\0');
        s = m_api->get_config(m_core, what, text.data(), text.size(), &needed);
        if (s != PKC_OK)
            return Result<std::string>::Fail(s, m_api->last_error());
        while (!text.empty() && text.back() == '\0')
            text.pop_back();
        return text;
    }
    Status ResetMachine(uint32_t kind) const
    {
        return Call([&] { return m_api->reset(m_core, kind); });
    }

    // ---- Running

    Result<PkcStop> Run(const PkcRunRequest& request) const
    {
        auto stop = Sized<PkcStop>();
        if (Status s = Call([&] { return m_api->run(m_core, &request, &stop); }); !s)
            return Result<PkcStop>::Fail(s.status(), s.error());
        return stop;
    }
    Result<PkcStop> RunFrame(uint32_t flags = 0) const
    {
        auto request = Sized<PkcRunRequest>();
        request.until = PKC_UNTIL_FRAME_END;
        request.flags = flags;
        return Run(request);
    }
    Status RequestStop() const
    {
        return Call([&] { return m_api->request_stop(m_core); });
    }

    // ---- Media

    Status MediaInsert(uint32_t slot, const char* path, uint32_t flags = 0,
                       uint32_t kind = PKC_MEDIA_KIND_AUTO) const
    {
        auto request = Sized<PkcMediaRequest>();
        request.path = path;
        request.flags = flags;
        request.kind = kind;
        return Call([&] { return m_api->media_insert(m_core, slot, &request); });
    }
    Status MediaEject(uint32_t slot) const
    {
        return Call([&] { return m_api->media_eject(m_core, slot); });
    }
    Result<PkcMediaInfo> MediaGet(uint32_t slot) const
    {
        auto info = Sized<PkcMediaInfo>();
        if (Status s = Call([&] { return m_api->media_get(m_core, slot, &info); }); !s)
            return Result<PkcMediaInfo>::Fail(s.status(), s.error());
        return info;
    }
    Status MediaSetFlags(uint32_t slot, uint32_t flags) const
    {
        return Call([&] { return m_api->media_set_flags(m_core, slot, flags); });
    }
    // One floppy track's sectors as the image stores them (F17); `needed` is the track's size,
    // set with PKC_E_BUFFER too. buf NULL and cap 0 ask for the size alone.
    Status MediaReadTrack(uint32_t slot, uint32_t track, void* buf, size_t cap,
                          size_t& needed) const
    {
        needed = 0;
        return Call(
            [&] { return m_api->media_read_track(m_core, slot, track, buf, cap, &needed); });
    }
    Status Action(uint32_t kind) const
    {
        return Call([&] { return m_api->action(m_core, kind, nullptr, 0); });
    }

    // ---- Stop conditions

    Result<uint32_t> StopAdd(const PkcStopCond& cond) const
    {
        uint32_t id = 0;
        if (Status s = Call([&] { return m_api->stop_add(m_core, &cond, &id); }); !s)
            return Result<uint32_t>::Fail(s.status(), s.error());
        return id;
    }
    Status StopRemove(uint32_t id) const
    {
        return Call([&] { return m_api->stop_remove(m_core, id); });
    }
    // A live condition by id; PKC_E_NOT_FOUND once it has gone.
    Result<PkcStopCond> StopFind(uint32_t id) const
    {
        size_t count = 0;
        if (Status s = Call([&] { return m_api->stop_list(m_core, nullptr, nullptr, 0, &count); });
            !s)
            return Result<PkcStopCond>::Fail(s.status(), s.error());
        std::vector<uint32_t> ids(count);
        std::vector<PkcStopCond> conds(count, Sized<PkcStopCond>());
        if (Status s = Call(
                [&] { return m_api->stop_list(m_core, ids.data(), conds.data(), count, &count); });
            !s)
            return Result<PkcStopCond>::Fail(s.status(), s.error());
        for (size_t i = 0; i < std::min(count, ids.size()); ++i) {
            if (ids[i] == id)
                return conds[i];
        }
        return Result<PkcStopCond>::Fail(PKC_E_NOT_FOUND, "no such condition");
    }
    // Every live condition and its id. PC and MEMORY are every node and watch slot of the core's
    // debugger, those its console made with PKC_COND_FOREIGN (ABI 0.6, F19).
    using StopEntry = std::pair<uint32_t, PkcStopCond>;
    Result<std::vector<StopEntry>> StopList() const
    {
        size_t count = 0;
        if (Status s = Call([&] { return m_api->stop_list(m_core, nullptr, nullptr, 0, &count); });
            !s)
            return Result<std::vector<StopEntry>>::Fail(s.status(), s.error());
        // The core lists again for the second call; a node made in between is not lost, only
        // left for the next list.
        std::vector<uint32_t> ids(count + 8);
        std::vector<PkcStopCond> conds(count + 8, Sized<PkcStopCond>());
        if (Status s = Call([&] {
                return m_api->stop_list(m_core, ids.data(), conds.data(), ids.size(), &count);
            });
            !s)
            return Result<std::vector<StopEntry>>::Fail(s.status(), s.error());
        std::vector<StopEntry> out;
        for (size_t i = 0; i < std::min(count, ids.size()); ++i)
            out.emplace_back(ids[i], conds[i]);
        return out;
    }

    // ---- Inspect

    // WinUAE's debugger console: one command; `written` is the output's length.
    Status DebugCommand(const char* command, char* out, size_t cap, size_t& written) const
    {
        written = 0;
        return Call([&] { return m_api->debug_command(m_core, command, out, cap, &written); });
    }

    // `len` bytes of a PKC_SPACE_*, as the bus holds them; `flags` PKC_MEM_*.
    Status ReadMemory(uint32_t space, uint32_t addr, void* buf, size_t len, uint32_t flags) const
    {
        return Call([&] { return m_api->read_memory(m_core, space, addr, buf, len, flags); });
    }
    // `len` bytes into a PKC_SPACE_*, as the CPU would write them.
    Status WriteMemory(uint32_t space, uint32_t addr, const void* buf, size_t len,
                       uint32_t flags) const
    {
        return Call([&] { return m_api->write_memory(m_core, space, addr, buf, len, flags); });
    }

    // A fixed-size snapshot record (one that starts with `size`).
    template <class T> Result<T> Snapshot(uint32_t kind, uint32_t index = 0) const
    {
        auto rec = Sized<T>();
        size_t needed = 0;
        if (Status s = Call(
                [&] { return m_api->get_snapshot(m_core, kind, index, &rec, sizeof(T), &needed); });
            !s)
            return Result<T>::Fail(s.status(), s.error());
        return rec;
    }

    // A variable-size snapshot into a buffer the caller has (one that may be empty); `got` is
    // its size.
    Status SnapshotInto(uint32_t kind, uint32_t index, void* buf, size_t cap, size_t& got) const
    {
        got = 0;
        return Call([&] { return m_api->get_snapshot(m_core, kind, index, buf, cap, &got); });
    }

    // A variable-size snapshot of bytes, into `out` (resized; its capacity is reused).
    Status SnapshotBytes(uint32_t kind, uint32_t index, std::vector<uint8_t>& out) const
    {
        size_t needed = 0;
        Status s =
            Call([&] { return m_api->get_snapshot(m_core, kind, index, nullptr, 0, &needed); });
        if (s.status() != PKC_E_BUFFER)
            return s ? Status::Fail(PKC_E_INTERNAL, "get_snapshot: no size") : s;
        out.resize(needed);
        return Call([&] {
            return m_api->get_snapshot(m_core, kind, index, out.data(), out.size(), &needed);
        });
    }

    // ---- Streams

    Status StreamConfig(uint32_t kind, uint32_t index, uint32_t flags, uint32_t mode = 0) const
    {
        auto config = Sized<PkcStreamConfig>();
        config.flags = flags;
        config.mode = mode;
        return Call([&] { return m_api->stream_config(m_core, kind, index, &config); });
    }
    // Bulk data a stream's records point into; `written` is what was copied.
    Status StreamPayload(uint32_t kind, uint64_t offset, void* buf, size_t count,
                         size_t& written) const
    {
        written = 0;
        return Call(
            [&] { return m_api->stream_payload(m_core, kind, offset, buf, count, &written); });
    }
    Status StreamClear(uint32_t kind, uint32_t index = 0) const
    {
        return Call([&] { return m_api->stream_clear(m_core, kind, index); });
    }
    // Up to `cap` records from `cursor` on into `records`; `cursor` moves past them.
    Result<PkcStreamInfo> StreamRead(uint32_t kind, uint32_t index, uint64_t& cursor, void* records,
                                     size_t cap) const
    {
        auto info = Sized<PkcStreamInfo>();
        if (Status s = Call([&] {
                return m_api->stream_read(m_core, kind, index, &cursor, records, cap, &info);
            });
            !s)
            return Result<PkcStreamInfo>::Fail(s.status(), s.error());
        return info;
    }

    Status KnobSet(uint32_t kind, uint32_t index, int64_t value) const
    {
        return Call([&] { return m_api->knob_set(m_core, kind, index, value); });
    }
    Result<int64_t> KnobGet(uint32_t kind, uint32_t index = 0) const
    {
        int64_t value = 0;
        if (Status s = Call([&] { return m_api->knob_get(m_core, kind, index, &value); }); !s)
            return Result<int64_t>::Fail(s.status(), s.error());
        return value;
    }

    // Reverse execution (group 8).
    Result<uint64_t> RevGetIcount() const
    {
        uint64_t icount = 0;
        if (Status s = Call([&] { return m_api->rev_get_icount(m_core, &icount); }); !s)
            return Result<uint64_t>::Fail(s.status(), s.error());
        return icount;
    }
    Status RevSetIcount(uint64_t icount) const
    {
        return Call([&] { return m_api->rev_set_icount(m_core, icount); });
    }
    Status RevRingPc(uint64_t position, uint32_t& pc) const
    {
        return Call([&] { return m_api->rev_ring_pc(m_core, position, &pc); });
    }
    // PKC_E_NOT_FOUND with `found` = the oldest position the ring covered.
    Status RevRingFind(uint64_t from, uint64_t low, const uint32_t* pcs, size_t count,
                       uint64_t& found) const
    {
        return Call([&] { return m_api->rev_ring_find(m_core, from, low, pcs, count, &found); });
    }

    // The clipboard (group 9, F6).
    Status ClipboardPut(uint32_t kind, const void* data, size_t len) const
    {
        return Call([&] { return m_api->clipboard_put(m_core, kind, data, len); });
    }
    Status ClipboardGet(uint32_t kind, std::vector<uint8_t>& out) const
    {
        out.clear();
        size_t needed = 0;
        Status s = Call([&] { return m_api->clipboard_get(m_core, kind, nullptr, 0, &needed); });
        if (s || s.status() != PKC_E_BUFFER)
            return s;
        out.resize(needed);
        s = Call(
            [&] { return m_api->clipboard_get(m_core, kind, out.data(), out.size(), &needed); });
        if (!s)
            out.clear();
        return s;
    }

    // The CPU test mode (group 9, F7).
    Status CputestBegin() const
    {
        return Call([&] { return m_api->cputest_begin(m_core); });
    }
    Status CputestRun(void* state, size_t stateSize, const uint32_t* ram, size_t ramCount,
                      const uint32_t* readAddrs, uint8_t* readOut, size_t readCount) const
    {
        return Call([&] {
            return m_api->cputest_run(m_core, state, stateSize, ram, ramCount, readAddrs, readOut,
                                      readCount);
        });
    }
    Status CputestEnd() const
    {
        return Call([&] { return m_api->cputest_end(m_core); });
    }

    // The services (group 9): the table alone, no PkcCore; any thread.
    Status IdentifyRom(const char* path, const char* keyDir, PkcRomInfo& info) const
    {
        info = Sized<PkcRomInfo>();
        return CallService([&] { return m_api->identify_rom(path, keyDir, &info); });
    }
    Status ExtractArchive(const char* archive, const char* destDir) const
    {
        return CallService([&] { return m_api->extract_archive(archive, destDir); });
    }
    // ABI 1.1's list_archive and extract_archive_limit (December review EMU-05): a 1.0 core's
    // table ends before them.
    bool HasArchiveLimits() const
    {
        return m_api &&
               m_api->size >=
                   offsetof(PkcApi, extract_archive_limit) + sizeof(m_api->extract_archive_limit) &&
               m_api->list_archive && m_api->extract_archive_limit;
    }
    // The files extract_archive would write, unpacking nothing.
    Status ListArchive(const char* archive, std::vector<ArchiveFile>& out) const
    {
        out.clear();
        if (m_api && !HasArchiveLimits())
            return Status::Fail(PKC_E_UNSUPPORTED, "list_archive: this core has none");
        std::vector<char> buf(4096);
        size_t needed = 0;
        const auto list = [&] {
            return CallService(
                [&] { return m_api->list_archive(archive, buf.data(), buf.size(), &needed); });
        };
        Status s = list();
        if (!s && s.status() == PKC_E_BUFFER) {
            buf.resize(needed);
            s = list();
        }
        if (!s)
            return s;
        // "<bytes> <path>" each, NUL-separated, an empty string at the end.
        std::string_view rest(buf.data(), std::min(needed, buf.size()));
        while (!rest.empty() && rest.front() != '\0') {
            const size_t end = rest.find('\0');
            const std::string_view item = rest.substr(0, end);
            const size_t space = item.find(' ');
            ArchiveFile file;
            const char* const digits = item.data();
            const auto parsed = space == std::string_view::npos
                                    ? std::from_chars_result{digits, std::errc::invalid_argument}
                                    : std::from_chars(digits, digits + space, file.bytes);
            if (end == std::string_view::npos || parsed.ec != std::errc() ||
                parsed.ptr != digits + space || space == 0) {
                out.clear();
                return Status::Fail(PKC_E_INTERNAL, "list_archive: an entry that isn't "
                                                    "'<bytes> <path>'");
            }
            file.path.assign(item.substr(space + 1));
            out.push_back(std::move(file));
            rest.remove_prefix(end + 1);
        }
        return s;
    }
    // extract_archive, refused with nothing written when the files come to more than maxBytes.
    Status ExtractArchiveLimit(const char* archive, const char* destDir, uint64_t maxBytes) const
    {
        if (m_api && !HasArchiveLimits())
            return Status::Fail(PKC_E_UNSUPPORTED, "extract_archive_limit: this core has none");
        return CallService(
            [&] { return m_api->extract_archive_limit(archive, destDir, maxBytes); });
    }
    Status DriveBridgeDrivers(std::vector<std::string>& out) const
    {
        return BridgeList(&PkcApi::drive_bridge_drivers, out);
    }
    Status DriveBridgePorts(std::vector<std::string>& out) const
    {
        return BridgeList(&PkcApi::drive_bridge_ports, out);
    }
    template <class T> Status KnobSetBlock(uint32_t kind, uint32_t index, const T& block) const
    {
        return Call([&] { return m_api->knob_set_block(m_core, kind, index, &block, sizeof(T)); });
    }
    // A block of `len` bytes (a table; empty is data NULL, len 0).
    Status KnobSetBytes(uint32_t kind, uint32_t index, const void* data, size_t len) const
    {
        return Call([&] { return m_api->knob_set_block(m_core, kind, index, data, len); });
    }
    // A block knob's bytes, into `out` (resized).
    Status KnobGetBytes(uint32_t kind, uint32_t index, std::vector<uint8_t>& out) const
    {
        size_t needed = 0;
        Status s =
            Call([&] { return m_api->knob_get_block(m_core, kind, index, nullptr, 0, &needed); });
        if (!s && s.status() != PKC_E_BUFFER)
            return s;
        out.resize(needed);
        if (needed == 0)
            return {};
        return Call([&] {
            return m_api->knob_get_block(m_core, kind, index, out.data(), out.size(), &needed);
        });
    }

    // One instruction at `addr` (length 0 when it does not decode).
    Result<PkcDisasmLine> DisassembleOne(uint32_t addr) const
    {
        auto line = Sized<PkcDisasmLine>();
        uint32_t written = 0;
        if (Status s = Call([&] { return m_api->disassemble(m_core, addr, 1, &line, &written); });
            !s)
            return Result<PkcDisasmLine>::Fail(s.status(), s.error());
        if (written == 0)
            return Result<PkcDisasmLine>::Fail(PKC_E_INTERNAL, "disassemble: no line");
        return line;
    }
    // One line of source at `addr` into `words` (F18); `count` is how many words it takes, set
    // with PKC_E_BUFFER too.
    Status Assemble(uint32_t addr, const char* text, uint16_t* words, size_t cap,
                    size_t& count) const
    {
        count = 0;
        return Call([&] { return m_api->assemble(m_core, addr, text, words, cap, &count); });
    }

    // ---- Output

    Result<PkcAvInfo> GetAvInfo() const { return Fill<PkcAvInfo>(&PkcApi::get_av_info); }
    Result<PkcFrame> GetFrame() const { return Fill<PkcFrame>(&PkcApi::get_frame); }
    Status Redraw() const
    {
        return Call([&] { return m_api->redraw(m_core); });
    }
    // Interleaved stereo: `buffer` holds two int16 a frame. Returns the frames copied.
    size_t AudioWaiting() const { return valid() ? m_api->read_audio(m_core, nullptr, 0) : 0; }
    size_t ReadAudio(std::span<int16_t> buffer) const
    {
        return valid() ? m_api->read_audio(m_core, buffer.data(), buffer.size() / 2) : 0;
    }
    size_t PollEvents(std::span<PkcEvent> events) const
    {
        if (!valid())
            return 0;
        for (PkcEvent& e : events)
            e.size = sizeof(PkcEvent);
        return m_api->poll_events(m_core, events.data(), events.size());
    }

    // ---- Input

    Status PushInput(std::span<const PkcInput> events) const
    {
        return Call([&] { return m_api->push_input(m_core, events.data(), events.size()); });
    }

    // ---- Savestates

    Result<size_t> StateSize() const
    {
        size_t size = 0;
        if (Status s = Call([&] { return m_api->state_size(m_core, &size); }); !s)
            return Result<size_t>::Fail(s.status(), s.error());
        return size;
    }
    Status StateSave(std::span<uint8_t> buffer) const
    {
        return Call([&] { return m_api->state_save(m_core, buffer.data(), buffer.size()); });
    }
    Status StateLoad(std::span<const uint8_t> buffer) const
    {
        return Call([&] { return m_api->state_load(m_core, buffer.data(), buffer.size()); });
    }

private:
    template <class F> Status Call(F&& call) const
    {
        if (!valid())
            return Status::Fail(PKC_E_STATE, "no core");
        const PkcStatus s = call();
        if (s == PKC_OK)
            return {};
        return Status::Fail(s, m_api->last_error());
    }
    // A service needs the table only.
    template <class F> Status CallService(F&& call) const
    {
        if (!m_api)
            return Status::Fail(PKC_E_STATE, "no core library");
        const PkcStatus s = call();
        if (s == PKC_OK)
            return {};
        return Status::Fail(s, m_api->last_error());
    }
    // A NUL-separated list ending with an empty string.
    Status BridgeList(PkcStatus (*PkcApi::*fn)(char*, size_t, size_t*),
                      std::vector<std::string>& out) const
    {
        out.clear();
        std::vector<char> buf(4096);
        size_t needed = 0;
        Status s = CallService([&] { return (m_api->*fn)(buf.data(), buf.size(), &needed); });
        if (!s && s.status() == PKC_E_BUFFER) {
            buf.resize(needed);
            s = CallService([&] { return (m_api->*fn)(buf.data(), buf.size(), &needed); });
        }
        if (!s)
            return s;
        for (size_t i = 0; i < buf.size() && buf[i] != '\0';) {
            std::string item(&buf[i]);
            i += item.size() + 1;
            out.push_back(std::move(item));
        }
        return s;
    }

    template <class T> Result<T> Fill(PkcStatus (*PkcApi::*fn)(PkcCore*, T*)) const
    {
        auto value = Sized<T>();
        if (Status s = Call([&] { return (m_api->*fn)(m_core, &value); }); !s)
            return Result<T>::Fail(s.status(), s.error());
        return value;
    }

    const PkcApi* m_api = nullptr;
    PkcCore* m_core = nullptr;
};

} // namespace adm::pkc
