#include "Subprocess.h"

#include <algorithm>
#include <cstdio>

#ifdef _WIN32
#include <windows.h>
#include <map>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <cerrno>
#include <csignal>
#include <cstring>

extern char** environ; // not declared by every libc's unistd.h (macOS's is not)
#endif

namespace adm {
namespace core {

namespace {

// Split whatever has accumulated in `buffer` on '\n' and '\r' and dispatch each complete,
// non-empty line. The trailing partial line (after the last delimiter) is left in `buffer`.
void DispatchLines(std::string& buffer, const std::function<void(const std::string&)>& onLine)
{
    size_t pos;
    while ((pos = buffer.find_first_of("\r\n")) != std::string::npos) {
        std::string line = buffer.substr(0, pos);
        buffer.erase(0, pos + 1);
        if (!line.empty())
            onLine(line);
    }
}

#ifndef _WIN32
// A pipe whose ends close at exec. Atomic where the libc has pipe2: between pipe() and fcntl()
// another thread's fork could still take a copy.
bool OpenCloexecPipe(int fds[2])
{
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC) == 0;
#else
    if (pipe(fds) != 0)
        return false;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return true;
#endif
}
#endif

#ifdef _WIN32
// Quote a single argument per the CommandLineToArgvW parsing rules so that CreateProcess
// reconstructs argv exactly. See "Everyone quotes command line arguments the wrong way".
void AppendQuotedArg(std::string& cmdline, const std::string& arg)
{
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        cmdline += arg;
        return;
    }
    cmdline += '"';
    for (auto it = arg.begin();; ++it) {
        unsigned numBackslashes = 0;
        while (it != arg.end() && *it == '\\') {
            ++it;
            ++numBackslashes;
        }
        if (it == arg.end()) {
            // Escape all backslashes, but leave the terminating double quote unescaped.
            cmdline.append(numBackslashes * 2, '\\');
            break;
        } else if (*it == '"') {
            // Escape all backslashes and the following double quote.
            cmdline.append(numBackslashes * 2 + 1, '\\');
            cmdline += *it;
        } else {
            // Backslashes aren't special here.
            cmdline.append(numBackslashes, '\\');
            cmdline += *it;
        }
    }
    cmdline += '"';
}

// Arguments are UTF-8 throughout; the wide API is the only way a non-ASCII path reaches the child.
std::wstring WidenUtf8(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// The parent's environment with `changes` applied, as the sorted, double-NUL-terminated block
// CreateProcessW takes with CREATE_UNICODE_ENVIRONMENT. Names compare without case, as Windows'.
std::wstring
EnvironmentBlock(const std::vector<std::pair<std::string, std::optional<std::string>>>& changes)
{
    struct NoCase
    {
        bool operator()(const std::wstring& a, const std::wstring& b) const
        {
            return _wcsicmp(a.c_str(), b.c_str()) < 0;
        }
    };
    std::map<std::wstring, std::wstring, NoCase> vars;
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
            const std::wstring entry(p);
            const size_t eq = entry.find(L'=', 1); // "=C:=C:\..." entries start with '='
            if (eq != std::wstring::npos)
                vars[entry.substr(0, eq)] = entry.substr(eq + 1);
        }
        FreeEnvironmentStringsW(env);
    }
    for (const auto& [name, value] : changes) {
        if (value)
            vars[WidenUtf8(name)] = WidenUtf8(*value);
        else
            vars.erase(WidenUtf8(name));
    }
    std::wstring block;
    for (const auto& [name, value] : vars) {
        block += name + L"=" + value;
        block += L'\0';
    }
    block += L'\0';
    return block;
}
#endif

} // namespace

Subprocess::~Subprocess() { Cancel(); }

int Subprocess::Run(const std::vector<std::string>& args,
                    const std::function<void(const std::string&)>& onLine)
{
    return Run(args, onLine, SubprocessOptions{});
}

#ifdef _WIN32

int Subprocess::Run(const std::vector<std::string>& args,
                    const std::function<void(const std::string&)>& onLine,
                    const SubprocessOptions& options)
{
    if (args.empty())
        return -1;

    m_cancelled.store(false);

    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0))
        return -1;
    // The read end must not be inherited by the child.
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    // Build the command line (CreateProcess takes a single, mutable, properly-quoted string).
    std::string cmdline;
    for (const auto& a : args) {
        if (!cmdline.empty())
            cmdline += ' ';
        AppendQuotedArg(cmdline, a);
    }

    // stderr to its own file when asked, inherited like the pipe's write end
    HANDLE errFile = nullptr;
    if (!options.stderrFile.empty()) {
        errFile = CreateFileW(options.stderrFile.wstring().c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
        if (errFile == INVALID_HANDLE_VALUE) {
            CloseHandle(readPipe);
            CloseHandle(writePipe);
            return -1;
        }
    }

    // Only the handles the child needs (EMU-07). Without the list it inherits every inheritable
    // handle in the process - another thread's Run pipe among them, which then sees no EOF until
    // this child exits. PipeProcess::Start does the same. Our stdin goes along only if it can.
    HANDLE stdIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD stdInFlags = 0;
    if (stdIn == INVALID_HANDLE_VALUE || !stdIn || !GetHandleInformation(stdIn, &stdInFlags) ||
        !(stdInFlags & HANDLE_FLAG_INHERIT))
        stdIn = nullptr;
    HANDLE inherited[3] = {writePipe};
    DWORD inheritedCount = 1;
    if (errFile)
        inherited[inheritedCount++] = errFile;
    if (stdIn)
        inherited[inheritedCount++] = stdIn;
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<char> attrBuffer(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
    const bool haveList =
        InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                  inheritedCount * sizeof(HANDLE), nullptr, nullptr);

    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = stdIn;
    si.StartupInfo.hStdOutput = writePipe;
    si.StartupInfo.hStdError = errFile ? errFile : writePipe;
    si.lpAttributeList = haveList ? attrs : nullptr;

    std::wstring wideCmd = WidenUtf8(cmdline);
    std::wstring envBlock;
    // Suspended until it is in the job, so nothing it starts can escape it
    DWORD flags =
        CREATE_NO_WINDOW | CREATE_SUSPENDED | (haveList ? EXTENDED_STARTUPINFO_PRESENT : 0);
    if (!options.env.empty()) {
        envBlock = EnvironmentBlock(options.env);
        flags |= CREATE_UNICODE_ENVIRONMENT;
    }
    const std::wstring wideDir = WidenUtf8(options.workingDir);
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(nullptr, wideCmd.data(), nullptr, nullptr, TRUE, flags,
                             envBlock.empty() ? nullptr : envBlock.data(),
                             wideDir.empty() ? nullptr : wideDir.c_str(), &si.StartupInfo, &pi);
    if (haveList)
        DeleteProcThreadAttributeList(attrs);

    // Parent never writes to the pipe; close our copy so ReadFile sees EOF when the child exits.
    CloseHandle(writePipe);
    if (errFile)
        CloseHandle(errFile);

    if (!ok) {
        CloseHandle(readPipe);
        return -1;
    }

    // The child and its children in one job, killed together on a cancel and when the job's
    // handle closes. Without one (a parent job that forbids nesting), the child alone.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                     sizeof(limits)) ||
            !AssignProcessToJobObject(job, pi.hProcess)) {
            CloseHandle(job);
            job = nullptr;
        }
    }
    m_jobHandle.store(job);
    m_processHandle.store(pi.hProcess);
    ResumeThread(pi.hThread);
    // Honor a cancel that arrived between store() above and here.
    if (m_cancelled.load())
        Cancel();

    char buffer[256];
    std::string lineBuffer;
    DWORD bytesRead = 0;
    while (ReadFile(readPipe, buffer, sizeof(buffer), &bytesRead, nullptr) && bytesRead > 0) {
        if (m_cancelled.load()) {
            Cancel();
            break;
        }
        lineBuffer.append(buffer, bytesRead);
        DispatchLines(lineBuffer, onLine);
    }
    if (!lineBuffer.empty())
        onLine(lineBuffer);

    CloseHandle(readPipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    m_processHandle.store(nullptr);
    // KILL_ON_JOB_CLOSE: anything the child left running goes with the job
    if (HANDLE j = static_cast<HANDLE>(m_jobHandle.exchange(nullptr)))
        CloseHandle(j);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    return m_cancelled.load() ? 1 : static_cast<int>(exitCode);
}

void Subprocess::Cancel()
{
    m_cancelled.store(true);
    // the whole job when there is one: a grandchild holding the output pipe ends too
    if (HANDLE j = static_cast<HANDLE>(m_jobHandle.load()))
        TerminateJobObject(j, 1);
    HANDLE h = static_cast<HANDLE>(m_processHandle.load());
    if (h)
        TerminateProcess(h, 1);
}

PipeProcess::~PipeProcess()
{
    if (m_running)
        Kill();
}

bool PipeProcess::Start(const std::vector<std::string>& args, const std::filesystem::path& logFile,
                        std::string& outError)
{
    outError.clear();
    if (m_running) {
        outError = "already running";
        return false;
    }
    if (args.empty()) {
        outError = "nothing to run";
        return false;
    }

    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    // A large buffer lets the encoder fall a few frames behind without blocking the writer.
    if (!CreatePipe(&readEnd, &writeEnd, &sa, 8 * 1024 * 1024)) {
        outError = "could not create a pipe";
        return false;
    }
    SetHandleInformation(writeEnd, HANDLE_FLAG_INHERIT, 0);

    HANDLE log =
        CreateFileW(logFile.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) {
        CloseHandle(readEnd);
        CloseHandle(writeEnd);
        outError = "could not create the log file " + logFile.string();
        return false;
    }

    std::string cmdline;
    for (const auto& a : args) {
        if (!cmdline.empty())
            cmdline += ' ';
        AppendQuotedArg(cmdline, a);
    }
    std::wstring wideCmd = WidenUtf8(cmdline);

    // Only these two handles go to the child. Without the list it inherits every inheritable
    // handle in the process, including other children's pipes, which then never see EOF until
    // this one exits.
    HANDLE inherited[2] = {readEnd, log};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<char> attrBuffer(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
    const bool haveList = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                          UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                    inherited, sizeof(inherited), nullptr, nullptr);

    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = readEnd;
    si.StartupInfo.hStdOutput = log;
    si.StartupInfo.hStdError = log;
    si.lpAttributeList = haveList ? attrs : nullptr;

    PROCESS_INFORMATION pi = {};
    const DWORD flags = CREATE_NO_WINDOW | (haveList ? EXTENDED_STARTUPINFO_PRESENT : 0);
    const BOOL ok = CreateProcessW(nullptr, wideCmd.data(), nullptr, nullptr, TRUE, flags, nullptr,
                                   nullptr, &si.StartupInfo, &pi);
    const DWORD launchError = ok ? 0 : GetLastError();
    if (haveList)
        DeleteProcThreadAttributeList(attrs);
    CloseHandle(readEnd);
    CloseHandle(log);
    if (!ok) {
        CloseHandle(writeEnd);
        outError =
            "could not start " + args[0] + " (Windows error " + std::to_string(launchError) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    m_process = pi.hProcess;
    m_stdinWrite = writeEnd;
    m_running = true;
    return true;
}

bool PipeProcess::Write(const uint8_t* data, size_t size)
{
    if (!m_running || !m_stdinWrite)
        return false;
    while (size > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size, size_t{1} << 30));
        DWORD written = 0;
        if (!WriteFile(static_cast<HANDLE>(m_stdinWrite), data, chunk, &written, nullptr) ||
            written == 0)
            return false;
        data += written;
        size -= written;
    }
    return true;
}

int PipeProcess::Finish()
{
    if (!m_process)
        return -1;
    if (m_stdinWrite) {
        CloseHandle(static_cast<HANDLE>(m_stdinWrite)); // EOF: the child flushes and exits
        m_stdinWrite = nullptr;
    }
    WaitForSingleObject(static_cast<HANDLE>(m_process), INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(static_cast<HANDLE>(m_process), &exitCode);
    CloseHandle(static_cast<HANDLE>(m_process));
    m_process = nullptr;
    m_running = false;
    return static_cast<int>(exitCode);
}

void PipeProcess::Kill()
{
    if (m_process)
        TerminateProcess(static_cast<HANDLE>(m_process), 1);
    Finish();
}

#else // POSIX

int Subprocess::Run(const std::vector<std::string>& args,
                    const std::function<void(const std::string&)>& onLine,
                    const SubprocessOptions& options)
{
    if (args.empty())
        return -1;

    m_cancelled.store(false);

    // Close-on-exec (EMU-07): a child another thread starts must not keep this pipe open.
    int pipeFds[2];
    if (!OpenCloexecPipe(pipeFds))
        return -1;
    // How the child says that it could not start the program: a byte here, or nothing and the
    // pipe closes at exec. Its exit code cannot say it, since a program may exit with 127 too.
    int launchFds[2];
    if (!OpenCloexecPipe(launchFds)) {
        close(pipeFds[0]);
        close(pipeFds[1]);
        return -1;
    }
    // Where the child stops closing inherited descriptors, worked out before fork() like
    // everything else the child uses.
    long openMax = sysconf(_SC_OPEN_MAX);
    if (openMax < 0 || openMax > 65536)
        openMax = 65536;

    // Built BEFORE fork(): this process runs several threads (GDB/MCP/HTTP servers, download
    // workers), so the child may inherit a malloc lock held mid-allocation — anything between
    // fork() and exec must be async-signal-safe, which heap allocation is not.
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    // The child's environment, likewise before fork(): the parent's with the changes applied.
    std::vector<std::string> envStrings;
    std::vector<char*> envp;
    if (!options.env.empty()) {
        for (char** e = environ; *e; ++e) {
            const std::string entry(*e);
            const std::string name = entry.substr(0, entry.find('='));
            if (std::none_of(options.env.begin(), options.env.end(),
                             [&](const auto& c) { return c.first == name; }))
                envStrings.push_back(entry);
        }
        for (const auto& [name, value] : options.env)
            if (value)
                envStrings.push_back(name + "=" + *value);
        for (auto& e : envStrings)
            envp.push_back(e.data());
        envp.push_back(nullptr);
    }
    const char* dir = options.workingDir.empty() ? nullptr : options.workingDir.c_str();
    const std::string errPath = options.stderrFile.string();
    const char* errFile = errPath.empty() ? nullptr : errPath.c_str();

    pid_t pid = fork();
    if (pid < 0) {
        for (const int fd : {pipeFds[0], pipeFds[1], launchFds[0], launchFds[1]})
            close(fd);
        return -1;
    }

    if (pid == 0) {
        // Child: become our own process-group leader so the parent can kill the whole group,
        // redirect stdout+stderr into the pipe, then exec the target.
        int launchFd = launchFds[1];
        const auto fail = [&launchFd] {
            const char byte = 1;
            [[maybe_unused]] const ssize_t n = write(launchFd, &byte, 1);
            _exit(127);
        };
        setpgid(0, 0);
        if (dup2(pipeFds[1], STDOUT_FILENO) < 0)
            fail(); // no pipe = the parent would block forever on a silent child
        if (errFile) {
            // open() and dup2() are async-signal-safe, so this is allowed after fork()
            const int fd = open(errFile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
                fail();
            close(fd);
        } else if (dup2(pipeFds[1], STDERR_FILENO) < 0) {
            fail();
        }
        close(pipeFds[0]);
        close(pipeFds[1]);
        // The launch pipe moves to 3, which the closing below leaves alone; exec closes it.
        if ((launchFd != 3 && dup2(launchFd, 3) < 0) || fcntl(3, F_SETFD, FD_CLOEXEC) < 0)
            fail();
        launchFd = 3;
        // Nothing past stderr goes to the target (EMU-07): a descriptor some library opened
        // without close-on-exec would otherwise stay open for the child's whole life.
#if defined(__linux__) && defined(SYS_close_range)
        if (syscall(SYS_close_range, 4u, ~0u, 0u) != 0)
#endif
            for (long fd = 4; fd < openMax; ++fd)
                close(static_cast<int>(fd));
        if (dir && chdir(dir) != 0)
            fail();
        if (!envp.empty())
            environ = envp.data(); // execvp searches this environment's PATH

        execvp(argv[0], argv.data());
        fail();
    }

    // Parent.
    close(pipeFds[1]);
    close(launchFds[1]);
    // Mirror the child's setpgid to avoid a race where we signal the group before the child has
    // set it; harmless if the child already ran.
    setpgid(pid, pid);
    m_childPid.store(pid);
    // Honor a cancel that arrived between store() above and here.
    if (m_cancelled.load())
        kill(-pid, SIGTERM);

    char byte = 0;
    ssize_t launchFailed = 0;
    while ((launchFailed = read(launchFds[0], &byte, 1)) < 0 && errno == EINTR) {
    }
    close(launchFds[0]);
    if (launchFailed > 0) {
        close(pipeFds[0]);
        waitpid(pid, nullptr, 0);
        m_childPid.store(0);
        return -1;
    }

    FILE* pipe = fdopen(pipeFds[0], "r");
    if (!pipe) {
        close(pipeFds[0]);
        kill(-pid, SIGTERM);
        waitpid(pid, nullptr, 0);
        m_childPid.store(0);
        return -1;
    }

    char buffer[256];
    std::string lineBuffer;
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        if (m_cancelled.load()) {
            kill(-pid, SIGTERM);
            break;
        }
        lineBuffer += buffer;
        DispatchLines(lineBuffer, onLine);
    }
    if (!lineBuffer.empty())
        onLine(lineBuffer);

    fclose(pipe); // also closes pipeFds[0]

    int status = 0;
    waitpid(pid, &status, 0);
    m_childPid.store(0);

    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

void Subprocess::Cancel()
{
    m_cancelled.store(true);
    pid_t pid = m_childPid.load();
    if (pid > 0)
        kill(-pid, SIGTERM);
}

PipeProcess::~PipeProcess()
{
    if (m_running)
        Kill();
}

bool PipeProcess::Start(const std::vector<std::string>& args, const std::filesystem::path& logFile,
                        std::string& outError)
{
    outError.clear();
    if (m_running) {
        outError = "already running";
        return false;
    }
    if (args.empty()) {
        outError = "nothing to run";
        return false;
    }

    // Close-on-exec, so a child some other thread starts does not keep this pipe open.
    int fds[2];
    if (!OpenCloexecPipe(fds)) {
        outError = "could not create a pipe";
        return false;
    }

    const int logFd = open(logFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (logFd < 0) {
        close(fds[0]);
        close(fds[1]);
        outError = "could not create the log file " + logFile.string();
        return false;
    }

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    // posix_spawnp rather than fork/execvp: it reports a program that cannot be run (ENOENT,
    // EACCES) here, as CreateProcess does on Windows. With fork/execvp the fork succeeded, the
    // exec failed in the child, and the caller only found out when its first Write failed.
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    // dup2 clears close-on-exec on the new descriptors; the originals close at exec.
    posix_spawn_file_actions_adddup2(&actions, fds[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, logFd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, logFd, STDERR_FILENO);
    pid_t pid = 0;
    const int spawnError = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);

    close(fds[0]);
    close(logFd);
    if (spawnError != 0) {
        close(fds[1]);
        outError = "could not start " + args[0] + " (" + std::strerror(spawnError) + ")";
        return false;
    }
    m_pid = pid;
    m_stdinWrite = fds[1];
    m_running = true;
    return true;
}

bool PipeProcess::Write(const uint8_t* data, size_t size)
{
    if (!m_running || m_stdinWrite < 0)
        return false;
    while (size > 0) {
        const ssize_t n = ::write(m_stdinWrite, data, size);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false; // EPIPE once the child has gone
        }
        data += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

int PipeProcess::Finish()
{
    if (m_pid <= 0)
        return -1;
    if (m_stdinWrite >= 0) {
        close(m_stdinWrite);
        m_stdinWrite = -1;
    }
    int status = 0;
    while (waitpid(m_pid, &status, 0) < 0 && errno == EINTR) {
    }
    m_pid = 0;
    m_running = false;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

void PipeProcess::Kill()
{
    if (m_pid > 0)
        kill(m_pid, SIGTERM);
    Finish();
}

#endif

} // namespace core
} // namespace adm
