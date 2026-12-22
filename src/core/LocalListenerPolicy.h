#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

namespace adm::core::listener {

// The one security contract of Peekaboo's local listeners: the GDB server (RSP), the DAP server,
// the MCP server and the HTTP API the browser extension talks to. Each reaches emulated memory,
// and some reach host files through the console, so a careless listener lets any web page the
// user visits act as the user: a page can make the browser connect to a loopback port and send
// an HTTP request whose body it chooses (a "simple" no-cors POST needs no preflight, and not
// every browser asks before a public page reaches localhost). Every listener, old or new:
//
// 1. Binds the loopback address only (kLoopbackAddress), never reachable off the machine.
// 2. Refuses browsers.
//    - A raw-TCP protocol (GDB, DAP) closes a connection that opens with an HTTP request line
//      (ClassifyPreamble): every request a browser sends starts with one, whatever the page asked
//      for, and neither protocol ever does. DAP also takes no header line but its own two
//      (DapServer::ParseHeaderBlock), so nothing HTTP-shaped passes for a DAP frame.
//    - An HTTP listener refuses an Origin it does not know (PeekabooHttpServer: only its own
//      extension's), or every request without the token (McpServer).
// 3. Checks a token, where it has one, with TokenMatches: constant time, and an empty expected
//    token fails closed (a token that was never configured is a mistake, not "no auth").
// 4. Keeps host files from a listener with no token. The console commands that read or write
//    host files, or hand the guest a host folder, a port or the network (HostConsoleCommand),
//    are refused over DAP, which reaches the console with no token. MCP has a token and runs
//    them; the GDB server's monitor commands never reach the console.

inline constexpr const char* kLoopbackAddress = "127.0.0.1";

enum class Preamble {
    NeedMore, // too few bytes to tell
    Http,     // an HTTP request line: close the connection
    Other,    // not HTTP; the protocol's own framing decides
};

/// How a raw-TCP connection's first bytes read. An HTTP request line opens with its method, an
/// upper-case token, and a space ("POST /x HTTP/1.1"). RSP opens with '+', '-', '$' or Ctrl-C,
/// DAP with "Content-Length:", so neither is ever mistaken for one.
inline Preamble ClassifyPreamble(std::string_view data)
{
    constexpr size_t kLongestMethod = 16;
    size_t i = 0;
    while (i < data.size() && i <= kLongestMethod && data[i] >= 'A' && data[i] <= 'Z')
        ++i;
    if (data.empty() || (i == data.size() && i <= kLongestMethod))
        return Preamble::NeedMore;
    if (i == 0 || i > kLongestMethod)
        return Preamble::Other;
    return data[i] == ' ' ? Preamble::Http : Preamble::Other;
}

/// True when `given` is the configured token. Takes the same time wherever the first difference
/// is; an empty `expected` never matches.
inline bool TokenMatches(std::string_view expected, std::string_view given)
{
    if (expected.empty())
        return false;
    unsigned diff = expected.size() == given.size() ? 0u : 1u;
    for (size_t i = 0; i < expected.size(); ++i) {
        const char g = i < given.size() ? given[i] : '\0';
        diff |= static_cast<unsigned char>(expected[i] ^ g);
    }
    return diff == 0;
}

namespace detail {

inline bool IsSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

inline std::string Upper(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    return out;
}

// The next argument token, upper-cased, read as ArCommandInterpreter::Tokenize reads it: white
// space separates, a double quote toggles quoting and is dropped, \" and \\ escape in quotes.
inline std::string NextArg(std::string_view s, size_t& i)
{
    while (i < s.size() && IsSpace(s[i]))
        ++i;
    std::string token;
    bool quoted = false;
    while (i < s.size()) {
        const char c = s[i++];
        if (c == '"') {
            quoted = !quoted;
            continue;
        }
        if (c == '\\' && quoted && i < s.size() && (s[i] == '"' || s[i] == '\\')) {
            token.push_back(s[i++]);
            continue;
        }
        if (!quoted && IsSpace(c))
            break;
        token.push_back(c);
    }
    return Upper(token);
}

inline bool OneOf(const std::string& word, std::initializer_list<const char*> words)
{
    for (const char* w : words)
        if (word == w)
            return true;
    return false;
}

} // namespace detail

/// The console command on this line reaches the host - its files, a folder or image the guest
/// is given, a port, the network - rather than only the emulated machine: its name as the
/// console knows it ("SM", "SCEN PLAY"), or empty. The line is read as ArCommandInterpreter
/// reads it: the verb is everything up to the first space or tab, upper-cased, and the sub-verb
/// is the first argument token. Where the two readings could differ this one refuses more, never
/// less. The list is pass C4's (code-review-2026-12, DBG-A1) with the host-file forms of SWAP,
/// SERIAL, XFD, RIP and EXO added; a new console command that touches the host belongs here too.
inline std::string HostConsoleCommand(std::string_view line)
{
    using detail::OneOf;
    size_t b = 0, e = line.size();
    while (b < e && detail::IsSpace(line[b]))
        ++b;
    while (e > b && detail::IsSpace(line[e - 1]))
        --e;
    const std::string_view text = line.substr(b, e - b);
    const size_t sp = text.find_first_of(" \t");
    const std::string verb = detail::Upper(text.substr(0, sp));
    const std::string_view args =
        sp == std::string_view::npos ? std::string_view() : text.substr(sp);
    size_t at = 0;
    const std::string sub = detail::NextArg(args, at);

    // A host file whatever the arguments.
    if (OneOf(verb, {"SM", "LM", "LOAD", "L", "WHD", "WHDLOAD"}))
        return verb;
    // Any argument but OFF: a real drive, a host port or device, the guest's network.
    if (OneOf(verb, {"LIVE", "FLOPPYBRIDGE", "NETWORK"}) && !sub.empty())
        return verb;
    if (OneOf(verb, {"SERIAL", "PARALLEL"}) && !sub.empty() && !OneOf(sub, {"OFF", "NONE"}))
        return verb;
    if (verb == "AUDREC" && !sub.empty() && sub != "STOP")
        return verb;
    // SWAP may name its drive first: SWAP DF1: ADD <disk>.
    if (verb == "SWAP") {
        const std::string word = sub.rfind("DF", 0) == 0 ? detail::NextArg(args, at) : sub;
        return OneOf(word, {"SET", "ADD", "INSERT"}) ? verb + " " + word : std::string();
    }
    // A host file for these sub-verbs only.
    const bool host =
        (OneOf(verb, {"SYM", "SYMBOLS"}) && sub == "LOAD") ||
        (OneOf(verb, {"SCEN", "SCENARIO"}) && OneOf(sub, {"REC", "RECORD", "PLAY"})) ||
        (verb == "HD" && OneOf(sub, {"INFO", "ROM", "MOUNT", "SET", "APPLY", "OPEN"})) ||
        (verb == "FMV" && sub == "ROM") || (verb == "CD" && sub == "INSERT") ||
        (OneOf(verb, {"PROFILE", "PROF"}) && sub == "EXPORT") ||
        (OneOf(verb, {"COV", "COVERAGE"}) && sub == "LCOV") || (verb == "TRACE" && sub == "SAVE") ||
        (OneOf(verb, {"WAVE", "WAVEFORM"}) && sub == "START") ||
        (OneOf(verb, {"PR", "PROTECT"}) && OneOf(sub, {"LOAD", "SAVE", "IMPORT"})) ||
        (verb == "PCMCIA" && OneOf(sub, {"SRAM", "CF"})) ||
        (verb == "XFD" && OneOf(sub, {"D", "U"})) || (verb == "RIP" && sub == "SAVE") ||
        (OneOf(verb, {"EXO", "EXOCET"}) && OneOf(sub, {"WRITE", "INJECT"}));
    return host ? verb + " " + sub : std::string();
}

} // namespace adm::core::listener
