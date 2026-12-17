#include "VcdWriter.h"

#include <algorithm>

namespace adm::core {

namespace {

constexpr size_t kFlushAt = 1u << 20;

uint64_t Mask(int width) { return width >= 64 ? ~0ull : ((1ull << width) - 1); }

} // namespace

VcdWriter::~VcdWriter()
{
    std::string ignored;
    if (m_out.is_open())
        Close(ignored);
}

std::string VcdWriter::IdentifierFor(int index)
{
    // '!' (33) to '~' (126): 94 printable characters, none of them whitespace.
    std::string id;
    unsigned n = static_cast<unsigned>(index);
    do {
        id.push_back(static_cast<char>(33 + n % 94));
        n /= 94;
    } while (n);
    return id;
}

void VcdWriter::PushScope(const std::string& name)
{
    if (m_scopes.empty()) {
        m_scopes.push_back({std::string(), -1});
        m_scopeStack.push_back(0);
    }
    m_scopes.push_back({name, m_scopeStack.back()});
    m_scopeStack.push_back(static_cast<int>(m_scopes.size()) - 1);
}

void VcdWriter::PopScope()
{
    if (m_scopeStack.size() > 1)
        m_scopeStack.pop_back();
}

int VcdWriter::AddWire(const std::string& name, int width)
{
    if (m_scopes.empty()) {
        m_scopes.push_back({std::string(), -1});
        m_scopeStack.push_back(0);
    }
    Var v;
    v.name = name;
    v.width = std::clamp(width, 1, 64);
    v.scope = m_scopeStack.back();
    v.id = IdentifierFor(static_cast<int>(m_vars.size()));
    m_vars.push_back(std::move(v));
    return static_cast<int>(m_vars.size()) - 1;
}

bool VcdWriter::Begin(const std::filesystem::path& path, const Header& header, std::string& error)
{
    if (m_scopes.empty()) {
        m_scopes.push_back({std::string(), -1});
        m_scopeStack.push_back(0);
    }
    m_scopes[0].name = header.topScope.empty() ? "top" : header.topScope;
    m_out.open(path, std::ios::binary | std::ios::trunc);
    if (!m_out) {
        error = "cannot write " + path.string();
        return false;
    }
    auto block = [this](const char* keyword, const std::string& text) {
        if (text.empty())
            return;
        m_buffer += keyword;
        m_buffer += '\n';
        size_t start = 0;
        while (start <= text.size()) {
            const size_t nl = text.find('\n', start);
            const std::string line =
                text.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
            m_buffer += '\t';
            m_buffer += line;
            m_buffer += '\n';
            if (nl == std::string::npos)
                break;
            start = nl + 1;
        }
        m_buffer += "$end\n";
    };
    block("$date", header.date);
    block("$version", header.version);
    block("$comment", header.comment);
    m_buffer += "$timescale " + (header.timescale.empty() ? "1ps" : header.timescale) + " $end\n";

    // Scopes in declaration order, each with its own variables and then its children.
    auto writeScope = [this](auto& self, int scope) -> void {
        m_buffer += "$scope module " + m_scopes[static_cast<size_t>(scope)].name + " $end\n";
        for (const auto& v : m_vars) {
            if (v.scope != scope)
                continue;
            m_buffer += "$var wire " + std::to_string(v.width) + " " + v.id + " " + v.name;
            if (v.width > 1)
                m_buffer += " [" + std::to_string(v.width - 1) + ":0]";
            m_buffer += " $end\n";
        }
        for (size_t s = 0; s < m_scopes.size(); ++s)
            if (m_scopes[s].parent == scope)
                self(self, static_cast<int>(s));
        m_buffer += "$upscope $end\n";
    };
    writeScope(writeScope, 0);
    m_buffer += "$enddefinitions $end\n";
    FlushBuffer();
    return !m_failed;
}

void VcdWriter::Stage(int var, uint64_t value, State state)
{
    if (var < 0 || static_cast<size_t>(var) >= m_vars.size())
        return;
    Var& v = m_vars[static_cast<size_t>(var)];
    v.staged = value & Mask(v.width);
    v.stagedState = state;
    if (!v.dirty) {
        v.dirty = true;
        m_dirty.push_back(var);
    }
}

void VcdWriter::Set(int var, uint64_t value) { Stage(var, value, State::Value); }

void VcdWriter::SetX(int var) { Stage(var, 0, State::X); }

void VcdWriter::SetZ(int var) { Stage(var, 0, State::Z); }

void VcdWriter::AppendValue(const Var& v)
{
    if (v.width == 1) {
        m_buffer += v.state == State::X ? 'x' : v.state == State::Z ? 'z' : (v.value ? '1' : '0');
    } else {
        m_buffer += 'b';
        if (v.state == State::X) {
            m_buffer += 'x';
        } else if (v.state == State::Z) {
            m_buffer += 'z';
        } else if (v.value == 0) {
            m_buffer += '0';
        } else {
            int top = 63;
            while (!((v.value >> top) & 1))
                --top;
            for (int b = top; b >= 0; --b)
                m_buffer += ((v.value >> b) & 1) ? '1' : '0';
        }
        m_buffer += ' ';
    }
    m_buffer += v.id;
    m_buffer += '\n';
}

void VcdWriter::Emit(uint64_t time, bool stamp)
{
    if (!m_out.is_open())
        return;
    if (m_dumpedVars && time < m_lastTime) {
        time = m_lastTime;
        ++m_clamped;
    }
    ++m_emits;

    if (!m_dumpedVars) {
        for (int i : m_dirty) {
            Var& v = m_vars[static_cast<size_t>(i)];
            v.value = v.staged;
            v.state = v.stagedState;
            v.dirty = false;
        }
        m_dirty.clear();
        m_buffer += '#' + std::to_string(time) + "\n$dumpvars\n";
        for (const auto& v : m_vars)
            AppendValue(v);
        m_buffer += "$end\n";
        m_dumpedVars = true;
        m_timeWritten = true;
        m_lastTime = time;
    } else {
        bool stamped = m_timeWritten && time == m_lastTime;
        for (int i : m_dirty) {
            Var& v = m_vars[static_cast<size_t>(i)];
            v.dirty = false;
            if (v.state == v.stagedState && (v.state != State::Value || v.value == v.staged))
                continue;
            v.value = v.staged;
            v.state = v.stagedState;
            if (!stamped) {
                m_buffer += '#' + std::to_string(time) + '\n';
                stamped = true;
                m_timeWritten = true;
                m_lastTime = time;
            }
            AppendValue(v);
        }
        m_dirty.clear();
        if (stamp && !stamped) {
            m_buffer += '#' + std::to_string(time) + '\n';
            m_timeWritten = true;
            m_lastTime = time;
        }
    }
    if (m_buffer.size() >= kFlushAt)
        FlushBuffer();
}

void VcdWriter::Comment(const std::string& text)
{
    if (!m_out.is_open())
        return;
    m_buffer += "$comment\n\t" + text + "\n$end\n";
}

void VcdWriter::FlushBuffer()
{
    if (m_buffer.empty() || !m_out.is_open())
        return;
    m_out.write(m_buffer.data(), static_cast<std::streamsize>(m_buffer.size()));
    if (!m_out)
        m_failed = true;
    m_bytes += m_buffer.size();
    m_buffer.clear();
}

bool VcdWriter::Close(std::string& error)
{
    if (!m_out.is_open())
        return !m_failed;
    FlushBuffer();
    m_out.flush();
    if (!m_out)
        m_failed = true;
    m_out.close();
    if (m_failed)
        error = "a write to the waveform file failed; it is incomplete";
    return !m_failed;
}

} // namespace adm::core
