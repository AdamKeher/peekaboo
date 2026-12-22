#include "Machine.h"

#include <algorithm>
#include <exception>

#include "EmulatorMemoryAccess.h"
#include "Logger.h"

namespace adm::core {

// Who is registered. Entries are never moved while a callback is running: one that is taken off
// during a dispatch is blanked and swept out when the outermost dispatch ends, and one that is
// added lands at the end, where a dispatch already under way reaches it.
struct Machine::Registry
{
    struct Listener
    {
        uint64_t id = 0;
        MachineListener* listener = nullptr; // null once removed
    };
    struct Filter
    {
        uint64_t id = 0;
        BreakStage stage = BreakStage::BeforeBuiltin;
        std::function<bool()> fn; // empty once removed
    };
    struct Guard
    {
        uint64_t id = 0;
        std::function<bool()> fn; // empty once removed
    };
    struct Caveat
    {
        uint64_t id = 0;
        std::function<std::string()> fn; // empty once removed
    };

    std::vector<Listener> listeners;
    std::vector<Filter> filters;
    std::vector<Guard> guards;
    std::vector<Caveat> caveats;
    uint64_t nextId = 1;
    int depth = 0;
    bool dirty = false;

    struct Scope
    {
        explicit Scope(Registry& registry) : r(registry) { ++r.depth; }
        ~Scope()
        {
            if (--r.depth == 0 && r.dirty)
                r.Sweep();
        }
        Registry& r;
    };

    void Sweep()
    {
        std::erase_if(listeners, [](const Listener& e) { return !e.listener; });
        std::erase_if(filters, [](const Filter& e) { return !e.fn; });
        std::erase_if(guards, [](const Guard& e) { return !e.fn; });
        std::erase_if(caveats, [](const Caveat& e) { return !e.fn; });
        dirty = false;
    }

    void Remove(uint64_t id)
    {
        for (auto& e : listeners)
            if (e.id == id)
                e.listener = nullptr;
        for (auto& e : filters)
            if (e.id == id)
                e.fn = nullptr;
        for (auto& e : guards)
            if (e.id == id)
                e.fn = nullptr;
        for (auto& e : caveats)
            if (e.id == id)
                e.fn = nullptr;
        if (depth == 0)
            Sweep();
        else
            dirty = true;
    }

    template <typename Fn> void Notify(Fn&& fn)
    {
        Scope scope(*this);
        for (size_t i = 0; i < listeners.size(); ++i)
            if (MachineListener* listener = listeners[i].listener)
                fn(*listener);
    }

    bool AnyFilterSwallows(BreakStage stage)
    {
        Scope scope(*this);
        for (size_t i = 0; i < filters.size(); ++i) {
            if (filters[i].stage != stage || !filters[i].fn)
                continue;
            // A copy: the filter may take itself off, which blanks the entry it is called from.
            const auto fn = filters[i].fn;
            if (fn())
                return true;
        }
        return false;
    }

    bool EveryGuardAllows()
    {
        Scope scope(*this);
        for (size_t i = 0; i < guards.size(); ++i) {
            if (!guards[i].fn)
                continue;
            const auto fn = guards[i].fn;
            if (!fn())
                return false;
        }
        return true;
    }

    // Adds every caveat's sentence to `warning`, after whatever is there.
    void AppendSaveStateCaveats(std::string& warning)
    {
        Scope scope(*this);
        for (size_t i = 0; i < caveats.size(); ++i) {
            if (!caveats[i].fn)
                continue;
            const auto fn = caveats[i].fn;
            const std::string note = fn();
            if (note.empty())
                continue;
            if (!warning.empty())
                warning += warning.back() == '.' ? " " : "; ";
            warning += note;
        }
    }

    static Subscription MakeSubscription(const std::shared_ptr<Registry>& registry, uint64_t id)
    {
        return Subscription([weak = std::weak_ptr<Registry>(registry), id]() {
            if (auto r = weak.lock())
                r->Remove(id);
        });
    }
};

Machine::Machine(std::filesystem::path stateDirectory)
    : m_registry(std::make_shared<Registry>()), m_emulator(std::make_unique<adm::AmigaEmulator>()),
      m_run(m_emulator.get()), m_breakpoints(&m_run), m_states(std::move(stateDirectory))
{
    try {
        std::filesystem::path emuPath = std::filesystem::canonical("./emulation");
        m_emulator->SetSystemDirectory(emuPath.string());
    } catch (const std::exception& e) {
        Logger::Error("Emulator: Failed to resolve emulation directory: {}", e.what());
    }

    // The run control and the emulator each have one slot per event; everything registered
    // here hangs off them.
    Registry* registry = m_registry.get();
    m_run.onWillRun = [registry]() { registry->Notify([](auto& l) { l.OnWillRun(); }); };
    m_run.onPaused = [registry]() { registry->Notify([](auto& l) { l.OnPaused(); }); };
    m_run.onAdvanced = [registry]() { registry->Notify([](auto& l) { l.OnAdvanced(); }); };
    m_run.onMachineRan = [registry]() { registry->Notify([](auto& l) { l.OnMachineRan(); }); };
    m_run.canEnterTurbo = [registry]() { return registry->EveryGuardAllows(); };
    m_run.debugBreakFilter = [this]() { return FilterDebugBreak(); };
    m_run.onDebugBreak = [this]() {
        // First, so the hit is counted (and a one-shot gone) before anything reports the stop.
        m_breakpoints.OnDebugBreak();
        m_registry->Notify([](auto& l) { l.OnDebugBreak(); });
    };
    m_emulator->SetOnFrameComplete([this, registry](uint64_t frame) {
        // A new core image's first frame has built its machine: the breakpoints go back in now,
        // not at the next host frame, a catch-up batch later.
        m_breakpoints.RearmOnNewCoreImage();
        registry->Notify([frame](auto& l) { l.OnFrameComplete(frame); });
    });
    m_catches.Bind([this]() { return m_emulator.get(); }, &m_breakpoints);
}

Machine::~Machine()
{
    // The emulator outlives the registry's users by a moment; it must not call back into it.
    m_emulator->SetOnFrameComplete(nullptr);
}

Subscription Machine::Listen(MachineListener& listener)
{
    const uint64_t id = m_registry->nextId++;
    m_registry->listeners.push_back({id, &listener});
    return Registry::MakeSubscription(m_registry, id);
}

Subscription Machine::AddBreakFilter(BreakStage stage, std::function<bool()> swallow)
{
    if (!swallow)
        return {};
    const uint64_t id = m_registry->nextId++;
    m_registry->filters.push_back({id, stage, std::move(swallow)});
    return Registry::MakeSubscription(m_registry, id);
}

Subscription Machine::AddTurboGuard(std::function<bool()> allow)
{
    if (!allow)
        return {};
    const uint64_t id = m_registry->nextId++;
    m_registry->guards.push_back({id, std::move(allow)});
    return Registry::MakeSubscription(m_registry, id);
}

Subscription Machine::AddSaveStateCaveat(std::function<std::string()> caveat)
{
    if (!caveat)
        return {};
    const uint64_t id = m_registry->nextId++;
    m_registry->caveats.push_back({id, std::move(caveat)});
    return Registry::MakeSubscription(m_registry, id);
}

bool Machine::EnsureCoreLoaded(std::string& outError)
{
    if (m_emulator->IsCoreLoaded())
        return true;
    const std::string corePath = adm::AmigaEmulator::GetDefaultCorePath();
    // LoadCore only null-checks the libretro entry points; say which build this is rather
    // than crash on a missing adm_* export later.
    if (!adm::AmigaEmulator::VerifyCore(corePath, outError)) {
        Logger::Error("Emulator: {}", outError);
        return false;
    }
    if (!m_emulator->LoadCore(corePath)) {
        outError = "failed to load the bundled core";
        Logger::Error("Emulator: {}", outError);
        return false;
    }
    return true;
}

bool Machine::Boot(const BootRequest& request, std::string& outError)
{
    outError.clear(); // whatever the caller's string held is not this start's error
    if (request.kind == BootRequest::Kind::MountProfile && !request.profile) {
        outError = "no launch profile to start from";
        return false;
    }
    if (!EnsureCoreLoaded(outError))
        return false;

    bool ok = false;
    switch (request.kind) {
        case BootRequest::Kind::Empty:
            ok = m_emulator->StartEmpty();
            break;
        case BootRequest::Kind::Disk:
            ok = m_emulator->LoadADF(request.bytes, request.ext);
            break;
        case BootRequest::Kind::Executable:
            ok = m_emulator->RunExecutable(request.bytes, request.name);
            if (!ok)
                outError = "failed to create or boot the compatibility ADF";
            break;
        case BootRequest::Kind::HostExecutable:
            ok = m_emulator->RunHostExecutable(request.path, outError);
            break;
        case BootRequest::Kind::UaeConfig:
            ok = m_emulator->LoadUaeConfig(request.path);
            break;
        case BootRequest::Kind::ConfiguredMounts:
            ok = m_emulator->StartConfiguredHostMounts(outError, request.baseUaeConfig);
            if (!ok && !outError.empty())
                Logger::Error("Emulator: {}", outError);
            break;
        case BootRequest::Kind::MountProfile:
            ok = m_emulator->StartHostMountProfile(*request.profile, outError);
            break;
    }
    if (!ok)
        return false;

    if (request.freshRunState) {
        m_run.ClearPause();
        m_run.CancelRunUntilFrame();
        m_emulator->SetFrameStopTarget(0);
        m_run.ApplyTurbo();
    }
    NotifyNewMachine();
    return true;
}

void Machine::Stop()
{
    m_emulator->UnloadCore();
    m_run.ClearPause();
    m_run.CancelRunUntilFrame();
}

bool Machine::Reset()
{
    // Warm boot: frames have to keep running for the injected Ctrl+Amiga+Amiga to be released,
    // hence the unpause before anything else.
    m_run.ClearPause();
    const bool warm = m_emulator->Reset();
    NotifyNewMachine();
    return warm;
}

// The breakpoint nodes survive a reset but the CPU re-init stops them firing, so they are
// re-armed; DOS breakpoints are keyed to library bases that no longer exist, so they go; task
// addresses mean nothing on the new machine, so the task catches wait for AddTask again.
void Machine::NotifyNewMachine()
{
    const uint64_t image = m_emulator->GetCoreImageGeneration();
    m_lastNewMachine.coreImageGeneration = image;
    m_lastNewMachine.coreImageReplaced = image != m_notifiedCoreImage;
    m_notifiedCoreImage = image;
    m_breakpoints.NotifyEmulatorReset();
    m_dosBreakpoints.Clear();
    m_catches.OnEmulatorReset();
    m_registry->Notify([](auto& l) { l.OnNewMachine(); });
}

void Machine::BeginHostFrame()
{
    m_run.BeginHostFrame();
    // The emulator rebuilt the machine by itself (a restart inside it, not a Boot or Reset of
    // ours): a new machine all the same, and the same hook tells everyone.
    if (m_emulator->IsGameLoaded() && m_emulator->GetCoreImageGeneration() != m_notifiedCoreImage)
        NotifyNewMachine();
    m_breakpoints.Tick();
}

void Machine::SetDocumentPathSource(std::function<std::string()> source)
{
    m_documentPath = std::move(source);
}

StateOpResult Machine::SaveState(const std::string& name, bool persist)
{
    const std::string document = m_documentPath ? m_documentPath() : std::string{};
    StateOpResult r = SaveEmulatorState(*m_emulator, m_states, name, document, persist);
    if (r.ok)
        m_registry->AppendSaveStateCaveats(r.warning);
    return r;
}

StateOpResult Machine::LoadState(const std::string& name)
{
    const std::string document = m_documentPath ? m_documentPath() : std::string{};
    StateOpResult r = LoadEmulatorState(*m_emulator, m_states, name, document);
    if (!r.ok)
        return r;
    // The restore may have replaced the core's breakpoint and watchpoint tables.
    m_breakpoints.MarkNeedsRefresh();
    m_registry->Notify([](auto& l) { l.OnStateRestored(); });
    return r;
}

UssImportResult Machine::ImportUssState(const std::filesystem::path& file, const std::string& name)
{
    UssImportResult r = core::ImportUssState(*m_emulator, m_states, file, name);
    if (!r.ok)
        return r;
    m_breakpoints.MarkNeedsRefresh();
    m_registry->Notify([](auto& l) { l.OnStateRestored(); });
    return r;
}

bool Machine::FilterDebugBreak()
{
    if (m_registry->AnyFilterSwallows(BreakStage::BeforeBuiltin))
        return true;
    if (BuiltinBreakFilter()) {
        m_registry->Notify([](auto& l) { l.OnBreakSwallowed(); });
        return true;
    }
    return m_registry->AnyFilterSwallows(BreakStage::AfterBuiltin);
}

bool Machine::BuiltinBreakFilter()
{
    if (m_breakpoints.ConsumeLogModeBreak() || m_breakpoints.ConsumeIgnoredWatchBreak())
        return true;

    // A catch (Alert, a task switched in): an AddTask on the way resumes, a real one is reported.
    const auto caught = m_catches.OnBreak();
    if (caught.ours) {
        if (caught.resume)
            return true;
        if (!caught.banner.empty())
            m_registry->Notify([&caught](auto& l) { l.OnDosBreak(caught.banner); });
        return false;
    }

    // A DOS breakpoint whose predicate did not match the call resumes; one that did is a real
    // stop, reported with what the call carried.
    if (m_dosBreakpoints.Empty())
        return false;
    adm::AmigaEmulator::CpuState cpu{};
    if (!m_emulator->GetCpuState(cpu))
        return false;
    const auto decision =
        m_dosBreakpoints.OnBreak(cpu.pc, DosBreakpoints::CpuRegisterReader(cpu.d, cpu.a),
                                 MakeEmulatorExecReaders(m_emulator.get()));
    if (!decision.ours)
        return false;
    if (decision.resume)
        return true;
    const std::string banner = DosBreakpoints::StopBanner(decision);
    m_registry->Notify([&banner](auto& l) { l.OnDosBreak(banner); });
    return false;
}

} // namespace adm::core
