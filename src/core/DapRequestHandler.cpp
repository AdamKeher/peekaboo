#include "DapRequestHandler.h"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>

#include "JsonRead.h"
#include "LocalListenerPolicy.h"

namespace adm::core {

namespace {

using json = nlohmann::json;

// Variable references. Frame-independent: only the innermost frame has registers and locals
// (an outer frame's registers are not recoverable without a full CFI register unwind).
constexpr int kRegistersRef = 1;
constexpr int kFlagsRef = 2;
constexpr int kLocalsRef = 3;

// The largest readMemory answer. VS Code's hex editor asks for 64 KB pages at most.
constexpr uint32_t kMaxReadBytes = 0x10000;
// How many polls with no machine before a live session counts as ended (about half a second):
// a launch may stop and restart the machine on its way.
constexpr int kTerminatePolls = 30;

std::string Hex8(uint32_t v) { return fmt::format("${:08X}", v); }
std::string MemRef(uint32_t v) { return fmt::format("0x{:08X}", v); }

std::string Lower(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string Trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

std::string BaseName(const std::string& path)
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool IsAbsolutePath(const std::string& p)
{
    if (p.empty())
        return false;
    if (p[0] == '/' || p[0] == '\\')
        return true;
    return p.size() > 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' &&
           (p[2] == '/' || p[2] == '\\');
}

std::vector<std::string> PathParts(const std::string& path)
{
    std::vector<std::string> parts;
    std::string cur;
    for (char c : path) {
        if (c == '/' || c == '\\') {
            if (!cur.empty() && cur != ".")
                parts.push_back(Lower(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty() && cur != ".")
        parts.push_back(Lower(cur));
    return parts;
}

// Trailing path components two paths share ("../src/a.c" and "C:\p\src\a.c" share two).
int SharedTail(const std::string& a, const std::string& b)
{
    const auto pa = PathParts(a), pb = PathParts(b);
    int n = 0;
    size_t i = pa.size(), j = pb.size();
    while (i > 0 && j > 0 && pa[i - 1] == pb[j - 1] && pa[i - 1] != "..") {
        ++n;
        --i;
        --j;
    }
    return n;
}

// GDB's numbering: 0-7 d0-d7, 8-14 a0-a6, 15 sp, 16 sr, 17 pc. -1 when not a register name.
int RegisterIndex(const std::string& name)
{
    const std::string n = Lower(Trim(name));
    if (n.size() == 2 && (n[0] == 'd' || n[0] == 'a') && n[1] >= '0' && n[1] <= '7') {
        const int i = n[1] - '0';
        return n[0] == 'd' ? i : 8 + i; // a7 -> 15, the stack pointer
    }
    if (n == "sp")
        return 15;
    if (n == "sr")
        return 16;
    if (n == "pc")
        return 17;
    return -1;
}

uint32_t RegisterValue(const GdbRegs& r, int idx)
{
    if (idx < 8)
        return r.d[idx];
    if (idx < 16)
        return r.a[idx - 8];
    if (idx == 16)
        return r.sr;
    return r.pc;
}

// The SR's flags, as the Registers scope expands them.
struct SrFlag
{
    const char* name;
    int shift;
    uint32_t mask;
};
constexpr std::array<SrFlag, 9> kSrFlags = {{{"T", 15, 1},
                                             {"S", 13, 1},
                                             {"M", 12, 1},
                                             {"I", 8, 7},
                                             {"X", 4, 1},
                                             {"N", 3, 1},
                                             {"Z", 2, 1},
                                             {"V", 1, 1},
                                             {"C", 0, 1}}};

struct ExceptionFilter
{
    const char* id;
    const char* label;
    uint64_t mask;
};

uint64_t TrapMask()
{
    uint64_t m = 0;
    for (int v = 32; v <= 47; ++v)
        m |= uint64_t{1} << v;
    return m;
}

const std::vector<ExceptionFilter>& Filters()
{
    static const std::vector<ExceptionFilter> f = {
        {"bus", "Bus error", uint64_t{1} << 2},
        {"address", "Address error", uint64_t{1} << 3},
        {"illegal", "Illegal instruction", uint64_t{1} << 4},
        {"zerodiv", "Division by zero", uint64_t{1} << 5},
        {"chk", "CHK", uint64_t{1} << 6},
        {"trapv", "TRAPV", uint64_t{1} << 7},
        {"privilege", "Privilege violation", uint64_t{1} << 8},
        {"linea", "Line A", uint64_t{1} << 10},
        {"linef", "Line F", uint64_t{1} << 11},
        {"trap", "TRAP #0-#15", TrapMask()},
    };
    return f;
}

std::string VectorName(int v)
{
    switch (v) {
        case 2:
            return "Bus error";
        case 3:
            return "Address error";
        case 4:
            return "Illegal instruction";
        case 5:
            return "Division by zero";
        case 6:
            return "CHK";
        case 7:
            return "TRAPV";
        case 8:
            return "Privilege violation";
        case 9:
            return "Trace";
        case 10:
            return "Line A";
        case 11:
            return "Line F";
        default:
            break;
    }
    if (v >= 32 && v <= 47)
        return fmt::format("TRAP #{}", v - 32);
    return fmt::format("Exception vector {}", v);
}

const json& Args(const json& req)
{
    static const json empty = json::object();
    auto it = req.find("arguments");
    return (it != req.end() && it->is_object()) ? *it : empty;
}

bool ReadLong(const DapTargetOps& ops, uint32_t addr, uint32_t& out)
{
    if (!ops.readMem)
        return false;
    uint8_t b[4] = {};
    std::vector<bool> valid;
    if (ops.readMem(addr, b, 4, &valid) != 4)
        return false;
    for (bool v : valid)
        if (!v)
            return false;
    out = (uint32_t{b[0]} << 24) | (uint32_t{b[1]} << 16) | (uint32_t{b[2]} << 8) | b[3];
    return true;
}

// A memoryReference is one of our own ("0x00C00000"), or whatever a user typed ("$C00000").
bool ParseMemRef(const json& args, uint32_t& out)
{
    auto it = args.find("memoryReference");
    if (it == args.end() || !it->is_string())
        return false;
    return DapRequestHandler::ParseNumber(it->get<std::string>(), out);
}

int64_t IntArg(const json& args, const char* key, int64_t dflt)
{
    auto it = args.find(key);
    if (it == args.end() || !it->is_number_integer())
        return dflt;
    return it->get<int64_t>();
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------------

std::string DapRequestHandler::Base64Encode(const uint8_t* data, size_t len)
{
    static const char* kAlpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = i + 1 < len ? data[i + 1] : 0;
        const uint32_t b2 = i + 2 < len ? data[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlpha[(v >> 18) & 63]);
        out.push_back(kAlpha[(v >> 12) & 63]);
        out.push_back(i + 1 < len ? kAlpha[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < len ? kAlpha[v & 63] : '=');
    }
    return out;
}

bool DapRequestHandler::Base64Decode(const std::string& text, std::vector<uint8_t>& out)
{
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+' || c == '-')
            return 62;
        if (c == '/' || c == '_')
            return 63;
        return -1;
    };
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '=' || std::isspace(static_cast<unsigned char>(c)))
            continue;
        const int v = val(c);
        if (v < 0)
            return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return true;
}

bool DapRequestHandler::ParseNumber(const std::string& text, uint32_t& out)
{
    std::string s = Trim(text);
    int base = 10;
    if (!s.empty() && s[0] == '$') {
        s = s.substr(1);
        base = 16;
    } else if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s = s.substr(2);
        base = 16;
    }
    if (s.empty())
        return false;
    uint64_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    if (ec != std::errc() || p != s.data() + s.size() || v > 0xFFFFFFFFull)
        return false;
    out = static_cast<uint32_t>(v);
    return true;
}

bool DapRequestHandler::ParseCondition(const std::string& text, DapBreakCondition& out,
                                       std::string& err)
{
    // Operators longest first, so "<=" is not read as "<".
    static const std::array<const char*, 6> kOps = {"==", "!=", "<=", ">=", "<", ">"};
    const std::string s = Trim(text);
    for (const char* op : kOps) {
        const size_t at = s.find(op);
        if (at == std::string::npos)
            continue;
        std::string lhs = Trim(s.substr(0, at));
        const std::string rhs = Trim(s.substr(at + std::char_traits<char>::length(op)));
        // An optional "& mask" on the left: (d0 & $FF) == 3.
        uint32_t mask = 0xFFFFFFFFu;
        if (!lhs.empty() && lhs.front() == '(' && lhs.back() == ')')
            lhs = Trim(lhs.substr(1, lhs.size() - 2));
        if (const size_t amp = lhs.find('&'); amp != std::string::npos) {
            if (!ParseNumber(lhs.substr(amp + 1), mask)) {
                err = "the mask after '&' is not a number";
                return false;
            }
            lhs = Trim(lhs.substr(0, amp));
        }
        uint32_t value = 0;
        if (lhs.empty() || !ParseNumber(rhs, value)) {
            err = "a condition is <register or [address]> <op> <number>, e.g. d0 == $10";
            return false;
        }
        std::string operand;
        for (char c : lhs)
            if (!std::isspace(static_cast<unsigned char>(c)))
                operand.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        // Memory: [addr] or [addr].W -> M<8 hex>.<size>, as the console's BS .. IF takes it.
        if (operand.front() == '[') {
            const size_t close = operand.find(']');
            uint32_t addr = 0;
            if (close == std::string::npos || !ParseNumber(operand.substr(1, close - 1), addr)) {
                err = "a memory operand is [address] with an optional .B, .W or .L";
                return false;
            }
            char size = 'W';
            const std::string tail = operand.substr(close + 1);
            if (tail == ".B" || tail == ".W" || tail == ".L")
                size = tail[1];
            else if (!tail.empty()) {
                err = "a memory operand's size is .B, .W or .L";
                return false;
            }
            operand = fmt::format("M{:08X}.{}", addr, size);
        } else {
            static const std::array<const char*, 20> kRegs = {
                "D0", "D1", "D2", "D3", "D4", "D5", "D6", "D7", "A0", "A1",
                "A2", "A3", "A4", "A5", "A6", "A7", "SP", "PC", "SR", "USP"};
            if (std::find(kRegs.begin(), kRegs.end(), operand) == kRegs.end()) {
                err = "conditions compare a register (d0-d7, a0-a7, pc, sr) or memory "
                      "([address].w), not '" +
                      lhs + "'";
                return false;
            }
            if (operand == "SP")
                operand = "A7";
        }
        out.enabled = true;
        out.operand = operand;
        out.oper = op;
        out.value = value;
        out.mask = mask;
        return true;
    }
    err = "no comparison (==, !=, <, >, <=, >=) in the condition";
    return false;
}

json DapRequestHandler::ExceptionFilters()
{
    json arr = json::array();
    for (const auto& f : Filters())
        arr.push_back({{"filter", f.id}, {"label", f.label}, {"default", false}});
    return arr;
}

json DapRequestHandler::Response(const json& req, bool success, json body,
                                 const std::string& message) const
{
    // The client's own fields, read without throwing: a seq or command of another type answers
    // as 0 or "" rather than terminating Peekaboo (DBG-02). This also builds the catch's answer.
    json r = {{"type", "response"},
              {"request_seq", jsonread::ReadOr<int64_t>(req, "seq", 0)},
              {"command", jsonread::ReadOr(req, "command", "")},
              {"success", success}};
    if (!message.empty())
        r["message"] = message;
    if (!body.is_null() && !(body.is_object() && body.empty()))
        r["body"] = std::move(body);
    return r;
}

json DapRequestHandler::Event(const std::string& name, json body) const
{
    json e = {{"type", "event"}, {"event", name}};
    if (!body.is_null() && !(body.is_object() && body.empty()))
        e["body"] = std::move(body);
    return e;
}

json DapRequestHandler::Capabilities(const DapTargetOps& ops) const
{
    const bool reverse =
        ops.canReverse && ops.canReverse() && ops.reverseStep && ops.reverseContinue;
    return {{"supportsConfigurationDoneRequest", true},
            {"supportsFunctionBreakpoints", static_cast<bool>(ops.resolveLocation)},
            {"supportsConditionalBreakpoints", true},
            {"supportsHitConditionalBreakpoints", true},
            {"supportsEvaluateForHovers", true},
            {"exceptionBreakpointFilters", ExceptionFilters()},
            {"supportsStepBack", reverse},
            {"supportsSetVariable", static_cast<bool>(ops.writeReg)},
            {"supportsRestartFrame", false},
            {"supportsGotoTargetsRequest", false},
            {"supportsStepInTargetsRequest", false},
            {"supportsCompletionsRequest", false},
            {"supportsModulesRequest", false},
            {"supportsRestartRequest", false},
            {"supportsExceptionOptions", false},
            {"supportsValueFormattingOptions", true},
            {"supportsExceptionInfoRequest", false},
            {"supportTerminateDebuggee", false},
            {"supportSuspendDebuggee", true},
            {"supportsDelayedStackTraceLoading", true},
            {"supportsLoadedSourcesRequest", false},
            {"supportsLogPoints", false},
            {"supportsTerminateThreadsRequest", false},
            {"supportsSetExpression", false},
            {"supportsTerminateRequest", false},
            {"supportsDataBreakpoints", false},
            {"supportsReadMemoryRequest", static_cast<bool>(ops.readMem)},
            {"supportsWriteMemoryRequest", static_cast<bool>(ops.writeMem)},
            {"supportsDisassembleRequest", static_cast<bool>(ops.disassemble)},
            {"supportsCancelRequest", false},
            {"supportsBreakpointLocationsRequest", false},
            {"supportsClipboardContext", false},
            {"supportsSteppingGranularity", true},
            {"supportsInstructionBreakpoints", true},
            {"supportsExceptionFilterOptions", false},
            {"supportsSingleThreadExecutionRequests", false}};
}

json DapRequestHandler::StoppedEvent(const std::string& reason, const std::string& description,
                                     const std::vector<int>& hitIds) const
{
    json body = {{"reason", reason}, {"threadId", kThreadId}, {"allThreadsStopped", true}};
    if (!description.empty()) {
        body["description"] = description;
        body["text"] = description;
    }
    if (!hitIds.empty())
        body["hitBreakpointIds"] = hitIds;
    return Event("stopped", std::move(body));
}

json DapRequestHandler::SourceJson(const std::string& path) const
{
    return {{"name", BaseName(path)}, {"path", path}};
}

uint32_t DapRequestHandler::ToClientLine(uint32_t line) const
{
    return m_linesStartAt1 ? line : (line > 0 ? line - 1 : 0);
}

uint32_t DapRequestHandler::FromClientLine(uint32_t line) const
{
    return m_linesStartAt1 ? line : line + 1;
}

json DapRequestHandler::BreakpointJson(const Breakpoint& bp) const
{
    json j = {{"id", bp.id}, {"verified", bp.verified}};
    if (!bp.message.empty())
        j["message"] = bp.message;
    if (bp.kind == Breakpoint::Kind::Source) {
        j["source"] = SourceJson(bp.path);
        j["line"] = ToClientLine(bp.resolvedLine ? bp.resolvedLine : bp.line);
    }
    if (!bp.addresses.empty())
        j["instructionReference"] = MemRef(bp.addresses.front());
    return j;
}

bool DapRequestHandler::Halted(const DapTargetOps& ops) const
{
    return ops.isRunning && ops.isRunning() && ops.isHalted && ops.isHalted();
}

void DapRequestHandler::WentRunning(Pending why)
{
    m_knownRunning = true;
    m_pending = why;
    m_framesValid = false;
}

void DapRequestHandler::WentStopped()
{
    m_knownRunning = false;
    m_pending = Pending::None;
    m_framesValid = false;
}

// ---------------------------------------------------------------------------------------------
// Breakpoints
// ---------------------------------------------------------------------------------------------

bool DapRequestHandler::PrepareCondition(Breakpoint& bp)
{
    bp.cond = {};
    if (!bp.condition.empty()) {
        std::string err;
        if (!ParseCondition(bp.condition, bp.cond, err)) {
            bp.verified = false;
            bp.message = err;
            return false;
        }
    }
    if (!bp.hitCondition.empty()) {
        // UAE counts hits to skip: "stop on the Nth hit" skips N - 1. ">= N" means the same.
        std::string h = Trim(bp.hitCondition);
        if (h.rfind(">=", 0) == 0)
            h = Trim(h.substr(2));
        else if (h.rfind("==", 0) == 0)
            h = Trim(h.substr(2));
        uint32_t n = 0;
        if (!ParseNumber(h, n) || n == 0) {
            bp.verified = false;
            bp.message = "a hit count is a number of hits (stop on the Nth), e.g. 5 or >= 5";
            return false;
        }
        bp.cond.ignoreCount = static_cast<int>(n - 1);
    }
    return true;
}

void DapRequestHandler::Resolve(Breakpoint& bp, const DapTargetOps& ops)
{
    bp.addresses.clear();
    bp.resolvedLine = 0;
    bp.verified = false;
    bp.message.clear();
    if (bp.kind == Breakpoint::Kind::Instruction) {
        bp.addresses.push_back(bp.address);
        return;
    }
    if (!ops.resolveLocation) {
        bp.message = "this target has no line information";
        return;
    }
    const std::string spec =
        bp.kind == Breakpoint::Kind::Source ? fmt::format("{}:{}", bp.path, bp.line) : bp.name;
    CodeLocation loc = ops.resolveLocation(spec);
    if (!loc.ok) {
        bp.message = loc.error.empty() ? "the location did not resolve" : loc.error;
        return;
    }
    bp.addresses = loc.addresses;
    if (bp.kind == Breakpoint::Kind::Source && ops.lineAt && !bp.addresses.empty()) {
        // A line with no code moves forward to the next that has some: say where it landed.
        if (auto pos = ops.lineAt(bp.addresses.front()); pos && pos->line != 0)
            bp.resolvedLine = pos->line;
    }
    if (!loc.description.empty() && bp.kind == Breakpoint::Kind::Source && bp.resolvedLine != 0 &&
        bp.resolvedLine != bp.line)
        bp.message = loc.description;
}

void DapRequestHandler::Install(Breakpoint& bp, const DapTargetOps& ops)
{
    if (bp.addresses.empty())
        return; // unresolved: Resolve's message says why
    if (!PrepareCondition(bp))
        return;
    if (!ops.addBreakpoint) {
        bp.message = "this target cannot set breakpoints";
        return;
    }
    size_t placed = 0;
    std::string lastErr;
    for (uint32_t addr : bp.addresses) {
        if (m_owned.count(addr)) {
            // Ours already (another DAP breakpoint on the same instruction): share the node.
            ++m_owned[addr];
            ++placed;
            continue;
        }
        std::string err;
        switch (ops.addBreakpoint(addr, bp.cond, err)) {
            case DapBreakAdd::Added:
                m_owned[addr] = 1;
                ++placed;
                break;
            case DapBreakAdd::AlreadyThere:
                // Someone else's: it stops there, but it is not ours to remove or condition.
                m_borrowed.insert(addr);
                ++placed;
                if (bp.cond.enabled || bp.cond.ignoreCount > 0)
                    lastErr = "a breakpoint set elsewhere already sits here; its condition "
                              "and hit count apply, not this one's";
                break;
            case DapBreakAdd::Failed:
                lastErr = err.empty() ? "the breakpoint could not be placed" : err;
                break;
        }
    }
    bp.verified = placed > 0;
    if (!lastErr.empty())
        bp.message = lastErr;
}

void DapRequestHandler::Uninstall(Breakpoint& bp, const DapTargetOps& ops)
{
    for (uint32_t addr : bp.addresses) {
        auto it = m_owned.find(addr);
        if (it == m_owned.end())
            continue; // borrowed, or never placed
        if (--it->second > 0)
            continue;
        m_owned.erase(it);
        if (ops.removeBreakpoint)
            ops.removeBreakpoint(addr);
    }
}

void DapRequestHandler::RemoveAll(const DapTargetOps& ops)
{
    for (auto& [id, bp] : m_breakpoints)
        Uninstall(bp, ops);
    m_breakpoints.clear();
    m_bySource.clear();
    m_functionIds.clear();
    m_instructionIds.clear();
    m_owned.clear();
    m_borrowed.clear();
    if (m_ourExceptionMask != 0 && ops.exceptionMask && ops.setExceptionMask)
        ops.setExceptionMask(ops.exceptionMask() & ~m_ourExceptionMask);
    m_ourExceptionMask = 0;
}

std::vector<json> DapRequestHandler::ReresolvePending(const DapTargetOps& ops, bool all)
{
    std::vector<json> events;
    for (auto& [id, bp] : m_breakpoints) {
        if (bp.kind == Breakpoint::Kind::Instruction)
            continue;
        if (!all && bp.verified)
            continue;
        const std::vector<uint32_t> before = bp.addresses;
        const bool wasVerified = bp.verified;
        const std::string wasMessage = bp.message;
        Uninstall(bp, ops);
        Resolve(bp, ops);
        Install(bp, ops);
        if (bp.addresses != before || bp.verified != wasVerified || bp.message != wasMessage)
            events.push_back(
                Event("breakpoint", {{"reason", "changed"}, {"breakpoint", BreakpointJson(bp)}}));
    }
    return events;
}

std::vector<int> DapRequestHandler::BreakpointsAt(uint32_t pc) const
{
    std::vector<int> ids;
    for (const auto& [id, bp] : m_breakpoints)
        if (bp.verified &&
            std::find(bp.addresses.begin(), bp.addresses.end(), pc) != bp.addresses.end())
            ids.push_back(id);
    return ids;
}

// ---------------------------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------------------------

DapRequestHandler::Result DapRequestHandler::Handle(const json& request, const DapTargetOps& ops)
{
    Result r;
    // Read before the try below, so through JsonRead: value() throws on a key of another type.
    if (jsonread::ReadOr(request, "type", "") != "request") {
        return r; // not a request (or not an object): nothing to answer
    }
    const std::string cmd = jsonread::ReadOr(request, "command", "");
    if (cmd != "initialize" && !m_initialized) {
        r.messages.push_back(Response(request, false, {}, "initialize first"));
        return r;
    }
    try {
        if (cmd == "initialize")
            return Initialize(request, ops);
        if (cmd == "launch")
            return Launch(request, ops);
        if (cmd == "attach")
            return Attach(request, ops);
        if (cmd == "configurationDone")
            return ConfigurationDone(request, ops);
        if (cmd == "setBreakpoints")
            return SetBreakpoints(request, ops);
        if (cmd == "setFunctionBreakpoints")
            return SetFunctionBreakpoints(request, ops);
        if (cmd == "setInstructionBreakpoints")
            return SetInstructionBreakpoints(request, ops);
        if (cmd == "setExceptionBreakpoints")
            return SetExceptionBreakpoints(request, ops);
        if (cmd == "threads") {
            const std::string cpu = ops.cpuName ? ops.cpuName() : std::string("68000");
            r.messages.push_back(Response(
                request, true,
                {{"threads", json::array({{{"id", kThreadId}, {"name", "CPU (" + cpu + ")"}}})}}));
            return r;
        }
        if (cmd == "stackTrace")
            return StackTrace(request, ops);
        if (cmd == "scopes")
            return Scopes(request, ops);
        if (cmd == "variables")
            return Variables(request, ops);
        if (cmd == "setVariable")
            return SetVariable(request, ops);
        if (cmd == "continue")
            return Continue(request, ops);
        if (cmd == "pause")
            return Pause(request, ops);
        if (cmd == "next")
            return Step(request, ops, SourceStepKind::Over);
        if (cmd == "stepIn")
            return Step(request, ops, SourceStepKind::Into);
        if (cmd == "stepOut")
            return Step(request, ops, SourceStepKind::Out);
        if (cmd == "stepBack")
            return StepBack(request, ops, false);
        if (cmd == "reverseContinue")
            return StepBack(request, ops, true);
        if (cmd == "evaluate")
            return Evaluate(request, ops);
        if (cmd == "readMemory")
            return ReadMemory(request, ops);
        if (cmd == "writeMemory")
            return WriteMemory(request, ops);
        if (cmd == "disassemble")
            return Disassemble(request, ops);
        if (cmd == "disconnect")
            return Disconnect(request, ops);
        if (cmd == "cancel") {
            r.messages.push_back(Response(request, true));
            return r;
        }
    } catch (const std::exception& e) {
        r.messages.push_back(Response(request, false, {}, std::string("bad request: ") + e.what()));
        return r;
    }
    r.messages.push_back(Response(request, false, {}, "unsupported request: " + cmd));
    return r;
}

// ---------------------------------------------------------------------------------------------
// Session requests
// ---------------------------------------------------------------------------------------------

DapRequestHandler::Result DapRequestHandler::Initialize(const json& req, const DapTargetOps& ops)
{
    Result r;
    Reset();
    const json& args = Args(req);
    m_linesStartAt1 = args.value("linesStartAt1", true);
    m_initialized = true;
    // Output from here on only: the last 256 lines are history, not this session's.
    if (ops.outputLinesAfter) {
        std::vector<std::string> ignored;
        m_outputSeq = ops.outputLinesAfter(UINT64_MAX, ignored);
    }
    const json caps = Capabilities(ops);
    m_reverseAdvertised = caps.value("supportsStepBack", false);
    r.messages.push_back(Response(req, true, caps));
    r.messages.push_back(Event("initialized"));
    return r;
}

bool DapRequestHandler::StartLaunch(const DapTargetOps& ops, std::string& err)
{
    if (!ops.launch) {
        err = "this target cannot launch programs";
        return false;
    }
    if (!ops.launch(m_program, m_focus, err))
        return false;
    m_awaitingEntry = true;
    m_heldStop = false;
    m_sessionLive = false;
    m_notRunningPolls = 0;
    WentRunning(Pending::Continue);
    return true;
}

DapRequestHandler::Result DapRequestHandler::Launch(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    if (!args.contains("program") || !args["program"].is_string()) {
        r.messages.push_back(Response(req, false, {},
                                      "launch needs \"program\": the host path "
                                      "of the Amiga executable to run"));
        return r;
    }
    m_program = args["program"].get<std::string>();
    if (!IsAbsolutePath(m_program)) {
        r.messages.push_back(Response(req, false, {}, "program must be an absolute path"));
        return r;
    }
    if (ops.fileExists && !ops.fileExists(m_program)) {
        r.messages.push_back(Response(req, false, {}, "program does not exist: " + m_program));
        return r;
    }
    const size_t slash = m_program.find_last_of("/\\");
    m_programDir = slash == std::string::npos ? std::string() : m_program.substr(0, slash);
    m_sourceRoot = args.value("sourceRoot", std::string());
    m_stopOnEntry = args.value("stopOnEntry", false);
    m_focus = args.value("focus", true);
    m_launchRequested = true;
    m_attached = false;
    // The program starts once the client has sent its breakpoints (configurationDone), so a
    // breakpoint on the first lines of main is in place before main runs.
    if (m_configured) {
        std::string err;
        if (!StartLaunch(ops, err)) {
            r.messages.push_back(Response(req, false, {}, err));
            return r;
        }
    }
    r.messages.push_back(Response(req, true));
    return r;
}

DapRequestHandler::Result DapRequestHandler::Attach(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    m_sourceRoot = args.value("sourceRoot", std::string());
    if (args.contains("program") && args["program"].is_string()) {
        m_program = args["program"].get<std::string>();
        const size_t slash = m_program.find_last_of("/\\");
        m_programDir = slash == std::string::npos ? std::string() : m_program.substr(0, slash);
    }
    m_attached = true;
    m_launchRequested = false;
    m_sessionLive = ops.isRunning && ops.isRunning();
    m_knownRunning = m_sessionLive && !Halted(ops);
    r.messages.push_back(Response(req, true));
    if (m_configured && Halted(ops))
        r.messages.push_back(StoppedEvent("pause", "attached to a stopped machine"));
    return r;
}

DapRequestHandler::Result DapRequestHandler::ConfigurationDone(const json& req,
                                                               const DapTargetOps& ops)
{
    Result r;
    m_configured = true;
    if (m_launchRequested && !m_awaitingEntry && !m_sessionLive) {
        std::string err;
        if (!StartLaunch(ops, err)) {
            r.messages.push_back(Response(req, false, {}, err));
            r.messages.push_back(Event(
                "output", {{"category", "stderr"}, {"output", "Launch failed: " + err + "\n"}}));
            r.messages.push_back(Event("terminated"));
            m_terminatedSent = true;
            return r;
        }
        r.messages.push_back(Response(req, true));
        return r;
    }
    r.messages.push_back(Response(req, true));
    if (m_attached && Halted(ops)) {
        WentStopped();
        r.messages.push_back(StoppedEvent("pause", "attached to a stopped machine"));
    }
    return r;
}

DapRequestHandler::Result DapRequestHandler::Disconnect(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    RemoveAll(ops);
    // Leave the machine running unless the client asked to keep it suspended: a debugger going
    // away should not leave a demo frozen.
    const bool suspend = args.value("suspendDebuggee", false);
    if (!suspend && Halted(ops) && ops.cont)
        ops.cont();
    r.messages.push_back(Response(req, true));
    r.closeConnection = true;
    Reset();
    return r;
}

void DapRequestHandler::ClientGone(const DapTargetOps& ops)
{
    if (m_initialized)
        RemoveAll(ops);
    Reset();
}

void DapRequestHandler::Reset() { *this = DapRequestHandler(); }

// ---------------------------------------------------------------------------------------------
// Breakpoint requests
// ---------------------------------------------------------------------------------------------

DapRequestHandler::Result DapRequestHandler::SetBreakpoints(const json& req,
                                                            const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    const json source = args.value("source", json::object());
    std::string path = source.value("path", std::string());
    if (path.empty())
        path = source.value("name", std::string());
    if (path.empty()) {
        r.messages.push_back(Response(req, false, {}, "setBreakpoints needs source.path"));
        return r;
    }

    // Replace this source's breakpoints: out with the old, in with the new.
    for (int id : m_bySource[path]) {
        Uninstall(m_breakpoints[id], ops);
        m_breakpoints.erase(id);
    }
    m_bySource[path].clear();

    json list = json::array();
    std::vector<json> wanted;
    if (args.contains("breakpoints") && args["breakpoints"].is_array()) {
        for (const auto& b : args["breakpoints"])
            wanted.push_back(b);
    } else if (args.contains("lines") && args["lines"].is_array()) {
        for (const auto& l : args["lines"])
            wanted.push_back({{"line", l}});
    }
    for (const auto& w : wanted) {
        Breakpoint bp;
        bp.id = m_nextBreakpointId++;
        bp.kind = Breakpoint::Kind::Source;
        bp.path = path;
        bp.line = FromClientLine(static_cast<uint32_t>(w.value("line", 0)));
        bp.condition = w.value("condition", std::string());
        bp.hitCondition = w.value("hitCondition", std::string());
        Resolve(bp, ops);
        Install(bp, ops);
        list.push_back(BreakpointJson(bp));
        m_bySource[path].push_back(bp.id);
        m_breakpoints[bp.id] = std::move(bp);
    }
    r.messages.push_back(Response(req, true, {{"breakpoints", list}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::SetFunctionBreakpoints(const json& req,
                                                                    const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    for (int id : m_functionIds) {
        Uninstall(m_breakpoints[id], ops);
        m_breakpoints.erase(id);
    }
    m_functionIds.clear();
    json list = json::array();
    for (const auto& w : args.value("breakpoints", json::array())) {
        Breakpoint bp;
        bp.id = m_nextBreakpointId++;
        bp.kind = Breakpoint::Kind::Function;
        bp.name = Trim(w.value("name", std::string()));
        bp.condition = w.value("condition", std::string());
        bp.hitCondition = w.value("hitCondition", std::string());
        Resolve(bp, ops);
        Install(bp, ops);
        list.push_back(BreakpointJson(bp));
        m_functionIds.push_back(bp.id);
        m_breakpoints[bp.id] = std::move(bp);
    }
    r.messages.push_back(Response(req, true, {{"breakpoints", list}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::SetInstructionBreakpoints(const json& req,
                                                                       const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    for (int id : m_instructionIds) {
        Uninstall(m_breakpoints[id], ops);
        m_breakpoints.erase(id);
    }
    m_instructionIds.clear();
    json list = json::array();
    for (const auto& w : args.value("breakpoints", json::array())) {
        Breakpoint bp;
        bp.id = m_nextBreakpointId++;
        bp.kind = Breakpoint::Kind::Instruction;
        bp.condition = w.value("condition", std::string());
        bp.hitCondition = w.value("hitCondition", std::string());
        uint32_t base = 0;
        if (!ParseNumber(w.value("instructionReference", std::string()), base)) {
            bp.message = "instructionReference is not an address";
        } else {
            const int64_t offset = w.value("offset", int64_t{0});
            bp.address = static_cast<uint32_t>(static_cast<int64_t>(base) + offset);
            if (bp.address & 1) {
                bp.message = "an instruction address is even";
            } else {
                Resolve(bp, ops);
                Install(bp, ops);
            }
        }
        list.push_back(BreakpointJson(bp));
        m_instructionIds.push_back(bp.id);
        m_breakpoints[bp.id] = std::move(bp);
    }
    r.messages.push_back(Response(req, true, {{"breakpoints", list}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::SetExceptionBreakpoints(const json& req,
                                                                     const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    uint64_t want = 0;
    json list = json::array();
    for (const auto& f : args.value("filters", json::array())) {
        const std::string id = f.is_string() ? f.get<std::string>() : std::string();
        bool known = false;
        for (const auto& filter : Filters()) {
            if (id == filter.id) {
                want |= filter.mask;
                known = true;
            }
        }
        json one = {{"verified", known && static_cast<bool>(ops.setExceptionMask)}};
        if (!known)
            one["message"] = "unknown exception filter: " + id;
        list.push_back(one);
    }
    if (!ops.setExceptionMask || !ops.exceptionMask) {
        if (want != 0) {
            r.messages.push_back(
                Response(req, false, {}, "this target cannot break on exceptions"));
            return r;
        }
    } else {
        // Ours only: bits the console's EB set stay as they are.
        const uint64_t others = ops.exceptionMask() & ~m_ourExceptionMask;
        ops.setExceptionMask(others | want);
        m_ourExceptionMask = want & ~others;
    }
    r.messages.push_back(Response(req, true, {{"breakpoints", list}}));
    return r;
}

// ---------------------------------------------------------------------------------------------
// Stack, scopes and variables
// ---------------------------------------------------------------------------------------------

std::string DapRequestHandler::MapSourcePath(const std::string& file, const DapTargetOps& ops) const
{
    if (file.empty())
        return file;
    // An absolute path is the answer when it exists. One that does not was written by the
    // machine that built the program (another checkout, another user): map it like a relative
    // one, or VS Code shows "could not load source" for a file the user has open.
    const bool absolute = IsAbsolutePath(file);
    if (absolute && (!ops.fileExists || ops.fileExists(file)))
        return file;
    // A relative DWARF path ("../engine/foo.c"): the client's own path for the same file, when
    // it has set breakpoints in it, is the best answer - it is the file the user has open.
    int best = 0;
    std::string bestPath;
    for (const auto& [path, ids] : m_bySource) {
        const int n = SharedTail(file, path);
        if (n > best) {
            best = n;
            bestPath = path;
        }
    }
    if (!bestPath.empty())
        return bestPath;
    auto join = [](const std::string& dir, const std::string& rel) {
        if (dir.empty())
            return rel;
        const char last = dir.back();
        return (last == '/' || last == '\\') ? dir + rel : dir + "/" + rel;
    };
    // Its trailing components under the source root or the program's directory, longest
    // first: "<root>/src/engine/foo.c" before "<root>/foo.c".
    std::vector<std::string> parts;
    {
        std::string cur;
        for (char c : file) {
            if (c == '/' || c == '\\') {
                if (!cur.empty() && cur != "." && cur != "..")
                    parts.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty())
            parts.push_back(cur);
    }
    if (absolute && !parts.empty() && parts.front().size() == 2 && parts.front()[1] == ':')
        parts.erase(parts.begin()); // the drive
    for (const std::string& root : {m_sourceRoot, m_programDir}) {
        if (root.empty())
            continue;
        if (!absolute) {
            const std::string candidate = join(root, file);
            if (!ops.fileExists || ops.fileExists(candidate))
                return candidate;
        }
        if (!ops.fileExists)
            continue;
        for (size_t k = std::min<size_t>(parts.size(), 8); k >= 1; --k) {
            std::string tail;
            for (size_t i = parts.size() - k; i < parts.size(); ++i)
                tail += (tail.empty() ? "" : "/") + parts[i];
            const std::string candidate = join(root, tail);
            if (ops.fileExists(candidate))
                return candidate;
        }
    }
    return file;
}

std::vector<DapFrame> DapRequestHandler::Frames(const DapTargetOps& ops, std::string& why)
{
    if (m_framesValid)
        return m_frames;
    std::vector<DapFrame> frames;
    if (ops.callStack && ops.callStack(frames, why) && !frames.empty()) {
        m_frames = std::move(frames);
    } else {
        // No unwind (no CFI, or the pc is in the ROM): the one frame the registers give.
        m_frames.clear();
        GdbRegs regs;
        if (ops.readRegs && ops.readRegs(regs)) {
            DapFrame f;
            f.pc = regs.pc;
            f.sp = regs.a[7];
            if (ops.lineAt)
                if (auto pos = ops.lineAt(regs.pc)) {
                    f.file = pos->file;
                    f.line = pos->line;
                }
            m_frames.push_back(std::move(f));
        }
    }
    m_framesValid = true;
    return m_frames;
}

DapRequestHandler::Result DapRequestHandler::StackTrace(const json& req, const DapTargetOps& ops)
{
    Result r;
    if (!Halted(ops)) {
        r.messages.push_back(Response(req, false, {}, "the machine is running"));
        return r;
    }
    const json& args = Args(req);
    std::string why;
    const std::vector<DapFrame> frames = Frames(ops, why);
    const int64_t start = std::max<int64_t>(0, IntArg(args, "startFrame", 0));
    int64_t levels = IntArg(args, "levels", 0);
    if (levels <= 0)
        levels = static_cast<int64_t>(frames.size());
    json list = json::array();
    for (int64_t i = start; i < static_cast<int64_t>(frames.size()) && i < start + levels; ++i) {
        const DapFrame& f = frames[static_cast<size_t>(i)];
        std::string name = f.name;
        if (name.empty() && ops.symbolAt) {
            std::string sym;
            uint32_t off = 0;
            if (ops.symbolAt(f.pc, sym, off) && !sym.empty())
                name = off == 0 ? sym : fmt::format("{}+${:X}", sym, off);
        }
        if (name.empty())
            name = Hex8(f.pc);
        if (f.inlined)
            name += " [inlined]";
        json frame = {{"id", i},
                      {"name", name},
                      {"instructionPointerReference", MemRef(f.pc)},
                      {"line", 0},
                      {"column", 0}};
        if (!f.file.empty() && f.line != 0) {
            frame["source"] = SourceJson(MapSourcePath(f.file, ops));
            frame["line"] = ToClientLine(f.line);
            frame["column"] = m_linesStartAt1 ? 1 : 0;
        } else {
            frame["presentationHint"] = "subtle";
        }
        list.push_back(std::move(frame));
    }
    r.messages.push_back(Response(
        req, true, {{"stackFrames", list}, {"totalFrames", static_cast<int64_t>(frames.size())}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::Scopes(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    const int64_t frameId = IntArg(args, "frameId", 0);
    json scopes = json::array();
    std::string why;
    const std::vector<DapFrame> frames = Halted(ops) ? Frames(ops, why) : std::vector<DapFrame>{};
    // The innermost real frame, and inlined frames that share it, see the live registers.
    bool live = frameId == 0;
    if (!live && frameId > 0 && static_cast<size_t>(frameId) < frames.size() && !frames.empty()) {
        live = true;
        for (int64_t i = 0; i < frameId; ++i)
            if (!frames[static_cast<size_t>(i)].inlined)
                live = false;
    }
    if (live) {
        if (frameId == 0 && ops.locals)
            scopes.push_back({{"name", "Locals"},
                              {"presentationHint", "locals"},
                              {"variablesReference", kLocalsRef},
                              {"expensive", false}});
        scopes.push_back({{"name", "Registers"},
                          {"presentationHint", "registers"},
                          {"variablesReference", kRegistersRef},
                          {"expensive", false}});
    }
    r.messages.push_back(Response(req, true, {{"scopes", scopes}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::Variables(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    const int64_t ref = IntArg(args, "variablesReference", 0);
    const bool hex = args.value("format", json::object()).value("hex", false);
    json vars = json::array();

    if (ref == kRegistersRef || ref == kFlagsRef) {
        GdbRegs regs;
        if (!ops.readRegs || !ops.readRegs(regs)) {
            r.messages.push_back(Response(req, false, {}, "the registers cannot be read"));
            return r;
        }
        if (ref == kRegistersRef) {
            static const char* kNames[18] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "a0",
                                             "a1", "a2", "a3", "a4", "a5", "a6", "sp", "sr", "pc"};
            for (int i = 0; i < 18; ++i) {
                const uint32_t v = RegisterValue(regs, i);
                json var = {{"name", kNames[i]},
                            {"value", i == 16 ? fmt::format("${:04X}", v & 0xFFFF) : Hex8(v)},
                            {"evaluateName", kNames[i]},
                            {"variablesReference", i == 16 ? kFlagsRef : 0}};
                if (i >= 8 && i != 16)
                    var["memoryReference"] = MemRef(v);
                vars.push_back(std::move(var));
            }
        } else {
            for (const auto& f : kSrFlags) {
                const uint32_t v = (regs.sr >> f.shift) & f.mask;
                vars.push_back(
                    {{"name", f.name}, {"value", std::to_string(v)}, {"variablesReference", 0}});
            }
        }
        r.messages.push_back(Response(req, true, {{"variables", vars}}));
        return r;
    }

    if (ref == kLocalsRef) {
        if (!ops.locals) {
            r.messages.push_back(Response(req, true, {{"variables", vars}}));
            return r;
        }
        std::string function, err;
        std::vector<LocalVariable> locals;
        if (!ops.locals(function, locals, err)) {
            // Not an error to show as one: a pc outside the program simply has no locals.
            vars.push_back({{"name", "(none)"}, {"value", err}, {"variablesReference", 0}});
            r.messages.push_back(Response(req, true, {{"variables", vars}}));
            return r;
        }
        for (const LocalVariable& l : locals) {
            json var = {{"name", l.name},
                        {"type", l.type},
                        {"evaluateName", l.name},
                        {"variablesReference", 0}};
            if (!l.available) {
                var["value"] = "<optimized out>";
            } else if (ops.evaluate) {
                const VariableValue v =
                    ops.evaluate(l.name, hex ? ValueFormat::Hex : ValueFormat::Natural);
                var["value"] = v.ok ? v.value : "<" + v.error + ">";
                if (v.ok && v.address)
                    var["memoryReference"] = MemRef(*v.address);
            } else {
                var["value"] = "?";
            }
            if (l.parameter)
                var["presentationHint"] = {{"kind", "property"}};
            vars.push_back(std::move(var));
        }
        r.messages.push_back(Response(req, true, {{"variables", vars}}));
        return r;
    }

    r.messages.push_back(Response(req, true, {{"variables", vars}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::SetVariable(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    const int64_t ref = IntArg(args, "variablesReference", 0);
    const std::string name = args.value("name", std::string());
    const std::string valueText = args.value("value", std::string());
    if (!Halted(ops)) {
        r.messages.push_back(Response(req, false, {}, "pause the machine first"));
        return r;
    }
    uint32_t value = 0;
    if (!ParseNumber(valueText, value)) {
        r.messages.push_back(Response(req, false, {},
                                      "a register takes a number ($hex, 0xhex "
                                      "or decimal)"));
        return r;
    }
    if (!ops.writeReg || !ops.readRegs) {
        r.messages.push_back(Response(req, false, {}, "registers cannot be written"));
        return r;
    }
    if (ref == kRegistersRef) {
        const int idx = RegisterIndex(name);
        if (idx < 0 || !ops.writeReg(idx, idx == 16 ? (value & 0xFFFF) : value)) {
            r.messages.push_back(Response(req, false, {}, "could not write " + name));
            return r;
        }
        m_framesValid = false;
        GdbRegs regs;
        ops.readRegs(regs);
        const uint32_t now = RegisterValue(regs, idx);
        r.messages.push_back(Response(
            req, true, {{"value", idx == 16 ? fmt::format("${:04X}", now & 0xFFFF) : Hex8(now)}}));
        return r;
    }
    if (ref == kFlagsRef) {
        GdbRegs regs;
        if (!ops.readRegs(regs)) {
            r.messages.push_back(Response(req, false, {}, "the registers cannot be read"));
            return r;
        }
        for (const auto& f : kSrFlags) {
            if (name != f.name)
                continue;
            if (value > f.mask) {
                r.messages.push_back(Response(req, false, {}, "value out of range for " + name));
                return r;
            }
            const uint32_t sr = (regs.sr & ~(f.mask << f.shift)) | (value << f.shift);
            if (!ops.writeReg(16, sr & 0xFFFF)) {
                r.messages.push_back(Response(req, false, {}, "could not write sr"));
                return r;
            }
            r.messages.push_back(Response(req, true, {{"value", std::to_string(value)}}));
            return r;
        }
    }
    r.messages.push_back(Response(req, false, {}, "only registers can be set from here"));
    return r;
}

// ---------------------------------------------------------------------------------------------
// Run control
// ---------------------------------------------------------------------------------------------

DapRequestHandler::Result DapRequestHandler::Continue(const json& req, const DapTargetOps& ops)
{
    Result r;
    if (!ops.cont) {
        r.messages.push_back(Response(req, false, {}, "this target cannot resume"));
        return r;
    }
    if (Halted(ops))
        ops.cont();
    WentRunning(Pending::Continue);
    r.messages.push_back(Response(req, true, {{"allThreadsContinued", true}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::Pause(const json& req, const DapTargetOps& ops)
{
    Result r;
    if (!(ops.isRunning && ops.isRunning())) {
        r.messages.push_back(Response(req, false, {}, "no machine is running"));
        return r;
    }
    if (!Halted(ops) && ops.interrupt)
        ops.interrupt();
    r.messages.push_back(Response(req, true));
    WentStopped();
    r.messages.push_back(StoppedEvent("pause"));
    return r;
}

DapRequestHandler::Result DapRequestHandler::Step(const json& req, const DapTargetOps& ops,
                                                  SourceStepKind kind)
{
    Result r;
    if (!Halted(ops)) {
        r.messages.push_back(Response(req, false, {}, "pause the machine first"));
        return r;
    }
    const json& args = Args(req);
    const std::string granularity = args.value("granularity", std::string("statement"));
    const bool haveLines = ops.hasLineInfo && ops.hasLineInfo() && ops.sourceStep;
    // A source step where there are lines, an instruction step everywhere else: stepping in
    // Kickstart or in an assembler program with no line table still works.
    if (granularity != "instruction" && haveLines) {
        std::string err;
        if (ops.sourceStep(kind, err)) {
            WentRunning(Pending::Step);
            r.messages.push_back(Response(req, true));
            return r;
        }
        // The pc is outside the line table (the ROM, a library): an instruction step rather
        // than a refusal.
    }
    switch (kind) {
        case SourceStepKind::Into:
            if (!ops.stepInstruction) {
                r.messages.push_back(Response(req, false, {}, "this target cannot step"));
                return r;
            }
            ops.stepInstruction();
            r.messages.push_back(Response(req, true));
            WentStopped();
            r.messages.push_back(StoppedEvent("step"));
            return r;
        case SourceStepKind::Over:
            if (!ops.stepOverInstruction) {
                r.messages.push_back(Response(req, false, {}, "this target cannot step over"));
                return r;
            }
            if (ops.stepOverInstruction()) {
                WentRunning(Pending::Step); // running a call to its return: the stop comes later
                r.messages.push_back(Response(req, true));
                return r;
            }
            r.messages.push_back(Response(req, true));
            WentStopped();
            r.messages.push_back(StoppedEvent("step"));
            return r;
        case SourceStepKind::Out: {
            if (!ops.stepOutInstruction) {
                r.messages.push_back(Response(req, false, {}, "this target cannot step out"));
                return r;
            }
            const std::string err = ops.stepOutInstruction();
            if (!err.empty()) {
                r.messages.push_back(Response(req, false, {}, err));
                return r;
            }
            WentRunning(Pending::Step);
            r.messages.push_back(Response(req, true));
            return r;
        }
    }
    return r;
}

DapRequestHandler::Result DapRequestHandler::StepBack(const json& req, const DapTargetOps& ops,
                                                      bool toBreakpoint)
{
    Result r;
    if (!(ops.canReverse && ops.canReverse()) || !ops.reverseStep || !ops.reverseContinue) {
        r.messages.push_back(Response(req, false, {},
                                      "this machine cannot run backwards (it needs a 68000 or "
                                      "68010 and frame history recording)"));
        return r;
    }
    if (!Halted(ops)) {
        r.messages.push_back(Response(req, false, {}, "pause the machine first"));
        return r;
    }
    std::string err;
    const bool ok = toBreakpoint ? ops.reverseContinue(err) : ops.reverseStep(err);
    if (!ok) {
        r.messages.push_back(
            Response(req, false, {}, err.empty() ? std::string("could not go back") : err));
        return r;
    }
    r.messages.push_back(Response(req, true));
    WentStopped();
    GdbRegs regs;
    std::vector<int> ids;
    if (toBreakpoint && ops.readRegs && ops.readRegs(regs))
        ids = BreakpointsAt(regs.pc);
    r.messages.push_back(StoppedEvent(toBreakpoint ? "breakpoint" : "step", {}, ids));
    return r;
}

// ---------------------------------------------------------------------------------------------
// Evaluate, memory, disassembly
// ---------------------------------------------------------------------------------------------

std::optional<nlohmann::json> DapRequestHandler::EvaluateBuiltin(const std::string& exprIn,
                                                                 const DapTargetOps& ops, bool hex,
                                                                 std::string& err) const
{
    (void)hex;
    const std::string expr = Trim(exprIn);
    // A register.
    if (const int idx = RegisterIndex(expr); idx >= 0) {
        GdbRegs regs;
        if (!ops.readRegs || !ops.readRegs(regs)) {
            err = "the registers cannot be read";
            return std::nullopt;
        }
        const uint32_t v = RegisterValue(regs, idx);
        json j = {{"result", idx == 16 ? fmt::format("${:04X}", v & 0xFFFF) : Hex8(v)},
                  {"variablesReference", 0}};
        if (idx >= 8 && idx != 16)
            j["memoryReference"] = MemRef(v);
        return j;
    }
    // Memory: *addr, *addr.b / .w / .l (a long when unsized).
    if (!expr.empty() && expr[0] == '*') {
        std::string a = Trim(expr.substr(1));
        size_t width = 4;
        if (a.size() > 2 && a[a.size() - 2] == '.') {
            const char s = static_cast<char>(std::tolower(static_cast<unsigned char>(a.back())));
            width = s == 'b' ? 1 : (s == 'w' ? 2 : (s == 'l' ? 4 : 0));
            a = a.substr(0, a.size() - 2);
        }
        uint32_t addr = 0;
        GdbRegs regs;
        if (const int reg = RegisterIndex(a);
            width != 0 && reg >= 0 && ops.readRegs && ops.readRegs(regs)) {
            addr = RegisterValue(regs, reg); // *a0.w: what a register points at
        } else if (width == 0 || !ParseNumber(a, addr)) {
            if (width != 0 && ops.resolveLocation) {
                const CodeLocation loc = ops.resolveLocation(a);
                if (loc.ok && !loc.addresses.empty())
                    addr = loc.addresses.front();
                else {
                    err = "*<address, register or symbol>[.b|.w|.l]";
                    return std::nullopt;
                }
            } else {
                err = "*<address, register or symbol>[.b|.w|.l]";
                return std::nullopt;
            }
        }
        uint8_t b[4] = {};
        std::vector<bool> valid;
        if (!ops.readMem || ops.readMem(addr, b, width, &valid) != width ||
            std::find(valid.begin(), valid.end(), false) != valid.end()) {
            err = fmt::format("{} is not readable", Hex8(addr));
            return std::nullopt;
        }
        uint32_t v = 0;
        for (size_t i = 0; i < width; ++i)
            v = (v << 8) | b[i];
        const std::string text = width == 1   ? fmt::format("${:02X}", v)
                                 : width == 2 ? fmt::format("${:04X}", v)
                                              : Hex8(v);
        return json{{"result", text}, {"variablesReference", 0}, {"memoryReference", MemRef(addr)}};
    }
    // A number.
    if (uint32_t v = 0; ParseNumber(expr, v))
        return json{{"result", fmt::format("{} ({})", Hex8(v), v)},
                    {"variablesReference", 0},
                    {"memoryReference", MemRef(v)}};
    // A symbol: its address.
    if (ops.resolveLocation && LooksLikeCodeLocation(expr)) {
        const CodeLocation loc = ops.resolveLocation(expr);
        if (loc.ok && !loc.addresses.empty())
            return json{{"result", Hex8(loc.addresses.front())},
                        {"variablesReference", 0},
                        {"memoryReference", MemRef(loc.addresses.front())}};
        if (!loc.error.empty())
            err = loc.error;
    }
    if (err.empty())
        err = "cannot evaluate '" + expr + "'";
    return std::nullopt;
}

DapRequestHandler::Result DapRequestHandler::Evaluate(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    const std::string expr = args.value("expression", std::string());
    const std::string context = args.value("context", std::string("repl"));
    const bool hex = args.value("format", json::object()).value("hex", false);

    // The Debug Console: a line starting with '>' goes to Peekaboo's own console (the AR
    // monitor and its debugger commands), everything else is an expression.
    if (context == "repl" && !expr.empty() && expr[0] == '>') {
        if (!ops.consoleCommand) {
            r.messages.push_back(Response(req, false, {}, "no console on this target"));
            return r;
        }
        const std::string line = Trim(expr.substr(1));
        // DAP reaches the console with no token, so the commands that touch host files, ports
        // or the network stay with Peekaboo's own console and MCP (LocalListenerPolicy.h).
        if (const std::string host = listener::HostConsoleCommand(line); !host.empty()) {
            r.messages.push_back(Response(
                req, false, {},
                host + " reaches the host's files, ports or network, so it is not run over DAP: "
                       "type it in Peekaboo's console"));
            return r;
        }
        std::string out = ops.consoleCommand(line);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
            out.pop_back();
        m_framesValid = false; // a console command can do anything
        r.messages.push_back(Response(req, true, {{"result", out}, {"variablesReference", 0}}));
        return r;
    }

    std::string firstErr;
    if (ops.evaluate && Halted(ops)) {
        const VariableValue v = ops.evaluate(expr, hex ? ValueFormat::Hex : ValueFormat::Natural);
        if (v.ok) {
            json body = {{"result", v.value}, {"type", v.type}, {"variablesReference", 0}};
            if (v.address)
                body["memoryReference"] = MemRef(*v.address);
            r.messages.push_back(Response(req, true, body));
            return r;
        }
        firstErr = v.error;
    }
    std::string err;
    if (auto j = EvaluateBuiltin(expr, ops, hex, err)) {
        r.messages.push_back(Response(req, true, *j));
        return r;
    }
    // The C evaluator's reason is the more useful one when there was a frame to evaluate in.
    std::string message = !firstErr.empty() ? firstErr : err;
    if (context == "repl")
        message += " (a line starting with '>' runs a Peekaboo console command)";
    r.messages.push_back(Response(req, false, {}, message));
    return r;
}

DapRequestHandler::Result DapRequestHandler::ReadMemory(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    uint32_t base = 0;
    if (!ParseMemRef(args, base)) {
        r.messages.push_back(Response(req, false, {}, "memoryReference is not an address"));
        return r;
    }
    if (!ops.readMem) {
        r.messages.push_back(Response(req, false, {}, "memory cannot be read"));
        return r;
    }
    const uint32_t addr =
        static_cast<uint32_t>(static_cast<int64_t>(base) + IntArg(args, "offset", 0));
    const int64_t count64 = std::clamp<int64_t>(IntArg(args, "count", 0), 0, kMaxReadBytes);
    const size_t count = static_cast<size_t>(count64);
    std::vector<uint8_t> buf(count);
    std::vector<bool> valid;
    const size_t got = count ? ops.readMem(addr, buf.data(), count, &valid) : 0;
    // The leading readable run is the data; everything from the first unmapped byte on is
    // "unreadable" (DAP has no holes in the middle of an answer).
    size_t readable = 0;
    while (readable < got && (valid.empty() || valid[readable]))
        ++readable;
    json body = {{"address", MemRef(addr)}};
    if (readable == 0) {
        size_t bad = 0;
        while (bad < count && (bad >= valid.size() || !valid[bad]))
            ++bad;
        body["unreadableBytes"] = bad == 0 ? count : bad;
    } else {
        body["data"] = Base64Encode(buf.data(), readable);
        if (readable < count)
            body["unreadableBytes"] = count - readable;
    }
    r.messages.push_back(Response(req, true, body));
    return r;
}

DapRequestHandler::Result DapRequestHandler::WriteMemory(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    uint32_t base = 0;
    std::vector<uint8_t> data;
    if (!ParseMemRef(args, base)) {
        r.messages.push_back(Response(req, false, {}, "memoryReference is not an address"));
        return r;
    }
    if (!Base64Decode(args.value("data", std::string()), data)) {
        r.messages.push_back(Response(req, false, {}, "data is not base64"));
        return r;
    }
    if (!ops.writeMem) {
        r.messages.push_back(Response(req, false, {}, "memory cannot be written"));
        return r;
    }
    const int64_t offset = IntArg(args, "offset", 0);
    const uint32_t addr = static_cast<uint32_t>(static_cast<int64_t>(base) + offset);
    std::string err;
    if (!ops.writeMem(addr, data.data(), data.size(), err)) {
        r.messages.push_back(
            Response(req, false, {}, err.empty() ? std::string("the write failed") : err));
        return r;
    }
    m_framesValid = false;
    r.messages.push_back(Response(req, true, {{"offset", offset}, {"bytesWritten", data.size()}}));
    r.messages.push_back(Event(
        "memory", {{"memoryReference", MemRef(base)}, {"offset", offset}, {"count", data.size()}}));
    return r;
}

DapRequestHandler::Result DapRequestHandler::Disassemble(const json& req, const DapTargetOps& ops)
{
    Result r;
    const json& args = Args(req);
    uint32_t base = 0;
    if (!ParseMemRef(args, base)) {
        r.messages.push_back(Response(req, false, {}, "memoryReference is not an address"));
        return r;
    }
    if (!ops.disassemble) {
        r.messages.push_back(Response(req, false, {}, "this target cannot disassemble"));
        return r;
    }
    const int64_t want = std::clamp<int64_t>(IntArg(args, "instructionCount", 0), 0, 4096);
    int64_t instrOffset = IntArg(args, "instructionOffset", 0);
    uint32_t addr = static_cast<uint32_t>(static_cast<int64_t>(base) + IntArg(args, "offset", 0));
    addr &= ~1u;

    json list = json::array();
    auto invalid = [&](uint32_t a) {
        return json{{"address", MemRef(a)}, {"instruction", "??"}, {"presentationHint", "invalid"}};
    };

    // Instructions before the reference. 68k instructions are 2 to 22 bytes long and an
    // extension word can decode as an instruction of its own, so a walk started just before
    // the reference often lands on it from inside the previous instruction (the operand of a
    // LEA read as an ADD). Walks from further back fall into step with the real instruction
    // stream, so try the farthest starts first and keep the first that lands exactly.
    std::vector<std::pair<uint32_t, DapInstruction>> before;
    if (instrOffset < 0) {
        const uint32_t need = static_cast<uint32_t>(std::min<int64_t>(-instrOffset, 4096));
        auto walk = [&](uint32_t from, std::vector<std::pair<uint32_t, DapInstruction>>& run) {
            uint32_t a = from;
            while (a < addr) {
                DapInstruction ins;
                if (!ops.disassemble(a, ins) || ins.next <= a)
                    break;
                run.emplace_back(a, ins);
                a = ins.next;
            }
            return a == addr;
        };
        const uint32_t window = std::min<uint32_t>((need * 8 + 64) & ~1u, addr & ~1u);
        constexpr int kFarStarts = 16;
        for (int k = 0; k < kFarStarts && before.size() < need; ++k) {
            const uint32_t back = window - 2u * static_cast<uint32_t>(k);
            if (back < need * 2)
                break;
            std::vector<std::pair<uint32_t, DapInstruction>> run;
            if (walk(addr - back, run) && run.size() >= need)
                before.assign(run.end() - static_cast<std::ptrdiff_t>(need), run.end());
        }
        // Nothing far back lands (data, unmapped memory): the nearest starts that do.
        for (uint32_t back = need * 2; back <= window && before.size() < need; back += 2) {
            std::vector<std::pair<uint32_t, DapInstruction>> run;
            if (!walk(addr - back, run))
                continue;
            if (run.size() >= need)
                before.assign(run.end() - static_cast<std::ptrdiff_t>(need), run.end());
            else if (run.size() > before.size())
                before = run;
        }
        // Pad what could not be found with placeholders, so the count is what was asked for.
        const uint32_t earliest = before.empty() ? addr : before.front().first;
        const uint32_t pad = need - static_cast<uint32_t>(before.size());
        for (uint32_t k = 0; k < pad && static_cast<int64_t>(list.size()) < want; ++k)
            list.push_back(invalid(earliest - 2 * (pad - k)));
    }
    auto emit = [&](uint32_t a, const DapInstruction& ins) {
        json j = {
            {"address", MemRef(a)}, {"instructionBytes", ins.bytes}, {"instruction", ins.text}};
        std::string sym;
        uint32_t off = 0;
        if (ops.symbolAt && ops.symbolAt(a, sym, off) && !sym.empty())
            j["symbol"] = sym; // VS Code shows a label line where it changes
        if (ops.lineAt) {
            if (auto pos = ops.lineAt(a); pos && pos->line != 0) {
                j["location"] = SourceJson(MapSourcePath(pos->file, ops));
                j["line"] = ToClientLine(pos->line);
            }
        }
        list.push_back(std::move(j));
    };
    for (const auto& [a, ins] : before)
        if (static_cast<int64_t>(list.size()) < want)
            emit(a, ins);
    // Skip forward over a positive instruction offset.
    for (; instrOffset > 0; --instrOffset) {
        DapInstruction ins;
        if (!ops.disassemble(addr, ins) || ins.next <= addr)
            break;
        addr = ins.next;
    }
    while (static_cast<int64_t>(list.size()) < want) {
        DapInstruction ins;
        if (!ops.disassemble(addr, ins) || ins.next <= addr) {
            list.push_back(invalid(addr));
            addr += 2;
            continue;
        }
        emit(addr, ins);
        addr = ins.next;
    }
    r.messages.push_back(Response(req, true, {{"instructions", list}}));
    return r;
}

// ---------------------------------------------------------------------------------------------
// Asynchronous stops
// ---------------------------------------------------------------------------------------------

std::string DapRequestHandler::ExceptionAt(uint32_t pc, const DapTargetOps& ops) const
{
    if (!ops.exceptionMask)
        return {};
    const uint64_t mask = ops.exceptionMask();
    if (mask == 0)
        return {};
    // An exception break stops on the handler's first instruction: find the armed vector
    // whose handler that is.
    const uint32_t vbr = ops.vectorBase ? ops.vectorBase() : 0;
    for (int v = 2; v < 64; ++v) {
        if (!(mask & (uint64_t{1} << v)))
            continue;
        uint32_t handler = 0;
        if (!ReadLong(ops, vbr + static_cast<uint32_t>(v) * 4, handler) || handler != pc)
            continue;
        std::string text = VectorName(v);
        // The faulting PC is stacked two bytes above the SR the exception pushed.
        GdbRegs regs;
        uint32_t stacked = 0;
        if (v >= 4 && ops.readRegs && ops.readRegs(regs) && ReadLong(ops, regs.a[7] + 2, stacked))
            text += fmt::format(" (stacked PC {})", Hex8(stacked));
        return text;
    }
    return {};
}

DapRequestHandler::Result DapRequestHandler::OnStopped(StopCause cause, uint32_t addr,
                                                       const DapTargetOps& ops)
{
    Result r;
    if (!m_initialized || !m_configured)
        return r;
    if (m_awaitingEntry) {
        // The launch's own trap (or a stop on the way to the entry point): reported once the
        // entry handshake ends, one way or the other.
        m_heldStop = true;
        return r;
    }
    const Pending pending = m_pending;
    WentStopped();
    for (auto& e : ReresolvePending(ops, false))
        r.messages.push_back(std::move(e));

    GdbRegs regs;
    const uint32_t pc = (ops.readRegs && ops.readRegs(regs)) ? regs.pc : 0;
    switch (cause) {
        case StopCause::ReadWatch:
            r.messages.push_back(
                StoppedEvent("data breakpoint", fmt::format("Watchpoint: read of {}", Hex8(addr))));
            break;
        case StopCause::WriteWatch:
            r.messages.push_back(StoppedEvent("data breakpoint",
                                              fmt::format("Watchpoint: write to {}", Hex8(addr))));
            break;
        case StopCause::AccessWatch:
            r.messages.push_back(StoppedEvent("data breakpoint",
                                              fmt::format("Watchpoint: access to {}", Hex8(addr))));
            break;
        case StopCause::StepEnd:
            r.messages.push_back(StoppedEvent("step"));
            break;
        case StopCause::Break: {
            if (const std::string exc = ExceptionAt(pc, ops); !exc.empty()) {
                r.messages.push_back(StoppedEvent("exception", exc));
                break;
            }
            if (pending == Pending::Step) {
                r.messages.push_back(StoppedEvent("step"));
                break;
            }
            const std::vector<int> ids = BreakpointsAt(pc);
            if (!ids.empty()) {
                r.messages.push_back(StoppedEvent("breakpoint", {}, ids));
                break;
            }
            if (ops.isPcBreakpoint && ops.isPcBreakpoint(pc)) {
                r.messages.push_back(StoppedEvent("breakpoint", "Breakpoint set in Peekaboo"));
                break;
            }
            r.messages.push_back(StoppedEvent("pause"));
            break;
        }
    }
    // Reverse execution depends on the core (68020+ needs 1.129.0) and on history being
    // recorded.
    const bool reverse =
        ops.canReverse && ops.canReverse() && ops.reverseStep && ops.reverseContinue;
    if (!m_reverseAdvertised || *m_reverseAdvertised != reverse) {
        m_reverseAdvertised = reverse;
        r.messages.push_back(
            Event("capabilities", {{"capabilities", {{"supportsStepBack", reverse}}}}));
    }
    return r;
}

DapRequestHandler::Result DapRequestHandler::OnEntry(bool ok, uint32_t pc, const std::string& why,
                                                     const DapTargetOps& ops)
{
    Result r;
    if (!m_initialized)
        return r;
    const bool ours = m_awaitingEntry;
    m_awaitingEntry = false;
    m_sessionLive = true;
    m_heldStop = false;
    if (!ok) {
        r.messages.push_back(Event(
            "output",
            {{"category", "console"},
             {"output", "Peekaboo could not stop at the program's entry point: " + why + "\n"}}));
        if (Halted(ops)) {
            WentStopped();
            r.messages.push_back(StoppedEvent("pause"));
        } else {
            WentRunning(Pending::Continue);
        }
        return r;
    }
    // The program is placed now: every source and function breakpoint can find its addresses.
    for (auto& e : ReresolvePending(ops, true))
        r.messages.push_back(std::move(e));
    if (ours && !m_stopOnEntry && ops.cont) {
        ops.cont();
        WentRunning(Pending::Continue);
        return r;
    }
    WentStopped();
    r.messages.push_back(StoppedEvent("entry", fmt::format("Entry point {}", Hex8(pc))));
    return r;
}

DapRequestHandler::Result DapRequestHandler::Poll(const DapTargetOps& ops)
{
    Result r;
    if (!m_initialized)
        return r;

    if (ops.outputLinesAfter) {
        std::vector<std::string> lines;
        m_outputSeq = ops.outputLinesAfter(m_outputSeq, lines);
        for (const auto& line : lines)
            r.messages.push_back(
                Event("output", {{"category", "stdout"}, {"output", line + "\n"}}));
    }
    if (!m_configured || m_terminatedSent)
        return r;

    const bool running = ops.isRunning && ops.isRunning();
    if (running) {
        m_notRunningPolls = 0;
        if (m_attached)
            m_sessionLive = true; // a launch is live from its entry point (OnEntry)
    } else if (m_sessionLive && ++m_notRunningPolls >= kTerminatePolls) {
        // The machine went away (stopped from Peekaboo, another program booted over it).
        m_terminatedSent = true;
        r.messages.push_back(Event("terminated"));
        return r;
    }
    if (!running || m_awaitingEntry)
        return r;
    if (ops.stepActive && ops.stepActive())
        return r; // a source step pauses and resumes the machine as it goes

    const bool halted = ops.isHalted && ops.isHalted();
    if (halted && m_knownRunning) {
        // Paused from Peekaboo's toolbar or console: nothing else will say so.
        WentStopped();
        r.messages.push_back(StoppedEvent("pause", "Paused in Peekaboo"));
    } else if (!halted && !m_knownRunning) {
        WentRunning(Pending::Continue);
        r.messages.push_back(
            Event("continued", {{"threadId", kThreadId}, {"allThreadsContinued", true}}));
    }
    return r;
}

} // namespace adm::core
