#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "../src/core/Subprocess.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <cerrno>
#endif

using adm::core::Subprocess;

namespace {

// A child that starts a grandchild of its own, both running ~30 s; the grandchild inherits the
// output pipe, so Run reads until it, too, has gone
std::vector<std::string> ChildWithAGrandchild()
{
#ifdef _WIN32
    return {"cmd", "/c", "ping -n 30 127.0.0.1 >nul"}; // silent: stderr still holds the pipe
#else
    return {"sh", "-c", "sleep 30; true"};
#endif
}

} // namespace

TEST(SubprocessTest, RunsAndReturnsTheExitCode)
{
#ifdef _WIN32
    const std::vector<std::string> args = {"cmd", "/c", "echo hello& exit 3"};
#else
    const std::vector<std::string> args = {"sh", "-c", "echo hello; exit 3"};
#endif
    Subprocess p;
    std::string out;
    EXPECT_EQ(p.Run(args, [&](const std::string& l) { out += l; }), 3);
    EXPECT_NE(out.find("hello"), std::string::npos);
}

// A program that is not there is -1 on every platform. Off Windows it was the forked child's own
// exit code, 127, so a missing FFmpeg read as one that had failed.
TEST(SubprocessTest, AProgramThatIsNotThereIsMinusOne)
{
    Subprocess p;
    std::string out;
    const auto onLine = [&](const std::string& l) { out += l; };
    EXPECT_EQ(p.Run({"peekaboo-no-such-program"}, onLine), -1);

    const auto nowhere = std::filesystem::temp_directory_path() / "peekaboo-no-such-folder";
    EXPECT_EQ(p.Run({(nowhere / "program").string()}, onLine), -1);

    adm::core::SubprocessOptions options;
    options.workingDir = nowhere.string();
#ifdef _WIN32
    const std::vector<std::string> args = {"cmd", "/c", "exit 0"};
#else
    const std::vector<std::string> args = {"sh", "-c", "exit 0"};
#endif
    EXPECT_EQ(p.Run(args, onLine, options), -1);
    EXPECT_EQ(out, "");
    EXPECT_EQ(p.Run(args, onLine), 0) << "the same Subprocess runs the next program";
}

// 127 from a program that did run is that program's answer, not a failure to launch it.
TEST(SubprocessTest, AProgramsOwn127IsItsExitCode)
{
#ifdef _WIN32
    const std::vector<std::string> args = {"cmd", "/c", "exit 127"};
#else
    const std::vector<std::string> args = {"sh", "-c", "exit 127"};
#endif
    Subprocess p;
    EXPECT_EQ(p.Run(args, [](const std::string&) {}), 127);
}

#ifdef __linux__
// The child starts with its three standard descriptors and nothing of Run's own.
TEST(SubprocessTest, TheChildGetsOnlyTheStandardDescriptors)
{
    Subprocess p;
    std::string out;
    // ls lists the shell's; the shell's own glob would hold the folder open as one more
    EXPECT_EQ(
        p.Run({"sh", "-c", "ls /proc/$$/fd; true"}, [&](const std::string& l) { out += l + " "; }),
        0);
    EXPECT_EQ(out, "0 1 2 ");
}
#endif

// EXO-08: a cancel ends the child and what it started, so Run returns at once instead of
// waiting on a grandchild that holds the pipe
TEST(SubprocessTest, CancelEndsTheChildAndItsChildren)
{
    Subprocess p;
    std::thread canceller([&p] {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        p.Cancel();
    });
    const auto t0 = std::chrono::steady_clock::now();
    const int rc = p.Run(ChildWithAGrandchild(), [](const std::string&) {});
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    canceller.join();
    EXPECT_EQ(rc, 1);
    EXPECT_LT(seconds, 5.0);
}

// A JSON report on stdout must not be broken by a warning on stderr: with stderrFile set the two
// go their own ways
TEST(SubprocessTest, StderrFileKeepsStderrOutOfTheLines)
{
#ifdef _WIN32
    const std::vector<std::string> args = {"cmd", "/c", "echo out& echo err 1>&2"};
#else
    const std::vector<std::string> args = {"sh", "-c", "echo out; echo err 1>&2"};
#endif
    const auto errFile = std::filesystem::temp_directory_path() / "peekaboo-subprocess-err.txt";
    adm::core::SubprocessOptions options;
    options.stderrFile = errFile;
    Subprocess p;
    std::string out;
    EXPECT_EQ(p.Run(args, [&](const std::string& l) { out += l; }, options), 0);
    EXPECT_NE(out.find("out"), std::string::npos);
    EXPECT_EQ(out.find("err"), std::string::npos);
    std::ifstream in(errFile);
    std::string err((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    EXPECT_NE(err.find("err"), std::string::npos);
    std::error_code ec;
    std::filesystem::remove(errFile, ec);
}

// EMU-07: Run's child inherits its own pipe and nothing else. Another thread's open pipe at
// the moment Run starts a long child - a second Run's output, say - stands in here as a pipe
// the test holds. Before the fix the child took a copy of it, so closing ours gave no EOF
// until the child exited, and a short Run on another thread read on that long.
TEST(SubprocessTest, RunsChildDoesNotHoldAnotherPipeOpen)
{
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    ASSERT_TRUE(CreatePipe(&readEnd, &writeEnd, &sa, 0));
    const std::vector<std::string> longChild = {"cmd", "/c", "ping -n 4 127.0.0.1 >nul"};
#else
    int fds[2];
    ASSERT_EQ(pipe(fds), 0); // no close-on-exec: as inheritable as a descriptor gets
    const std::vector<std::string> longChild = {"sh", "-c", "sleep 3"};
#endif
    Subprocess p;
    std::thread runner([&] { p.Run(longChild, [](const std::string&) {}); });
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // the child is up

    // Close our write end: EOF at once, unless the child holds a copy.
    char c = 0;
#ifdef _WIN32
    CloseHandle(writeEnd);
    const auto t0 = std::chrono::steady_clock::now();
    DWORD n = 0;
    ReadFile(readEnd, &c, 1, &n, nullptr); // fails with ERROR_BROKEN_PIPE at EOF
    CloseHandle(readEnd);
#else
    close(fds[1]);
    const auto t0 = std::chrono::steady_clock::now();
    while (read(fds[0], &c, 1) < 0 && errno == EINTR) {
    }
    close(fds[0]);
#endif
    const double waited =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    p.Cancel();
    runner.join();
    EXPECT_LT(waited, 1.0) << "the child held the pipe until it exited";
}
