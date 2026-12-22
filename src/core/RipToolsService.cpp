#include "RipToolsService.h"

#include "Logger.h"

namespace adm::core {

RipToolsService::RipToolsService()
    : m_runner(std::make_unique<RipToolRunner>(RipToolInfo{RipToolKind::Xfd},
                                               RipToolInfo{RipToolKind::Prowiz}, RipToolSettings{}))
{
    m_thread = std::thread([this] { WorkerLoop(); });
}

RipToolsService::RipToolsService(Status status, std::unique_ptr<RipToolRunner> runner)
    : m_status(std::move(status)), m_runner(std::move(runner))
{
    m_thread = std::thread([this] { WorkerLoop(); });
}

RipToolsService::~RipToolsService()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        m_queue.clear();
        if (m_activeRunner)
            m_activeRunner->Cancel();
    }
    m_cv.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

void RipToolsService::Configure(const RipToolSettings& settings,
                                const std::filesystem::path& exeDir)
{
    // Not a Work: it replaces the runner itself, which only the worker touches.
    auto job = [this, settings, exeDir](RipToolRunner&) {
        // The destructor ends a look that is waiting on a tool's --version (APP-14)
        const auto stopping = [this] {
            std::lock_guard lock(m_mutex);
            return m_stop;
        };
        auto xfd = LocateRipTool(RipToolKind::Xfd, settings.xfdPath, exeDir, stopping);
        auto prowiz = LocateRipTool(RipToolKind::Prowiz, settings.prowizPath, exeDir, stopping);
        if (stopping())
            return; // closing: nobody is waiting for the answer
        for (const auto* info : {&xfd, &prowiz}) {
            if (info->Usable())
                Logger::Info("{}: {}", RipToolDisplayName(info->kind), Describe(*info));
            else
                Logger::Info("{}: {}", RipToolDisplayName(info->kind), info->problem);
        }
        auto runner = std::make_unique<RipToolRunner>(xfd, prowiz, settings);
        std::lock_guard lock(m_mutex);
        m_runner = std::move(runner);
        m_activeRunner = nullptr; // it named the runner just destroyed
        m_status.located = true;
        m_status.xfd = std::move(xfd);
        m_status.prowiz = std::move(prowiz);
        ++m_status.generation;
    };
    Post(job);
}

RipToolsService::Status RipToolsService::GetStatus() const
{
    std::lock_guard lock(m_mutex);
    return m_status;
}

bool RipToolsService::XfdUsable() const
{
    std::lock_guard lock(m_mutex);
    return m_status.xfd.Usable();
}

bool RipToolsService::ProwizUsable() const
{
    std::lock_guard lock(m_mutex);
    return m_status.prowiz.Usable();
}

std::string RipToolsService::Describe(const RipToolInfo& info)
{
    if (!info.Usable())
        return info.problem.empty() ? "not found" : info.problem;
    return std::string(RipToolDisplayName(info.kind)) + " " + info.version + " (" + info.source +
           ": " + info.path + ")";
}

void RipToolsService::Post(Work work, Done done)
{
    {
        std::lock_guard lock(m_mutex);
        if (m_stop)
            return;
        m_queue.push_back({std::move(work), std::move(done)});
    }
    m_cv.notify_one();
}

size_t RipToolsService::Pending() const
{
    std::lock_guard lock(m_mutex);
    return m_queue.size() + m_running;
}

void RipToolsService::Poll()
{
    std::deque<Done> finished;
    {
        std::lock_guard lock(m_mutex);
        finished.swap(m_finished);
    }
    for (auto& done : finished)
        if (done)
            done();
}

void RipToolsService::WorkerLoop()
{
    for (;;) {
        Job job;
        RipToolRunner* runner = nullptr;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [this] { return m_stop || !m_queue.empty(); });
            if (m_stop)
                return;
            job = std::move(m_queue.front());
            m_queue.pop_front();
            ++m_running;
            runner = m_runner.get();
            m_activeRunner = runner;
        }
        try {
            job.work(*runner);
        } catch (const std::exception& e) {
            Logger::Error("Rip tools job failed: {}", e.what());
        }
        std::lock_guard lock(m_mutex);
        // A Configure job may have replaced the runner: `runner` is gone, nothing may use it
        m_activeRunner = nullptr;
        --m_running;
        if (job.done)
            m_finished.push_back(std::move(job.done));
    }
}

} // namespace adm::core
