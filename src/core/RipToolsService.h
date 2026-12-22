#pragma once

#include "RipTools.h"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace adm::core {

// Runs xfdnative and prowiz (RipTools.h) off the UI thread. One worker thread takes jobs in
// order; each job's `done` callback runs later on the main thread, from Poll(). Finding the
// tools and asking their versions is a job like any other, so a job always sees the tools the
// latest Configure() named.
class RipToolsService
{
public:
    struct Status
    {
        bool located = false; // the first look for the tools has finished
        RipToolInfo xfd;
        RipToolInfo prowiz;
        uint32_t generation = 0; // goes up each time the tools or their settings change
    };

    RipToolsService();
    // Tools found already: GetStatus says `status` and `runner` does the jobs - a test's stand-in
    // for the programs. A Configure() replaces both, as it would the found ones.
    RipToolsService(Status status, std::unique_ptr<RipToolRunner> runner);
    ~RipToolsService(); // cancels what is running and joins the worker

    RipToolsService(const RipToolsService&) = delete;
    RipToolsService& operator=(const RipToolsService&) = delete;

    // Looks for the tools again with these settings (queued behind any running job).
    void Configure(const RipToolSettings& settings, const std::filesystem::path& exeDir);

    [[nodiscard]] Status GetStatus() const;
    [[nodiscard]] bool XfdUsable() const;
    [[nodiscard]] bool ProwizUsable() const;
    // "xfd-native 0.5.0 (bundled)" or why it cannot be used
    [[nodiscard]] static std::string Describe(const RipToolInfo& info);

    using Work = std::function<void(RipToolRunner& runner)>;
    using Done = std::function<void()>;
    // Queues `work` for the worker; `done` (optional) runs on the main thread once it has.
    void Post(Work work, Done done = {});
    // How many jobs are queued or running.
    [[nodiscard]] size_t Pending() const;

    // Main thread, once a frame: runs the `done` callbacks of finished jobs.
    void Poll();

private:
    void WorkerLoop();

    struct Job
    {
        Work work;
        Done done;
    };

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Job> m_queue;
    std::deque<Done> m_finished;
    size_t m_running = 0;
    bool m_stop = false;
    Status m_status;
    std::unique_ptr<RipToolRunner> m_runner; // the worker's; replaced by a Configure job
    RipToolRunner* m_activeRunner = nullptr; // for Cancel from the destructor
    std::thread m_thread;
};

} // namespace adm::core
