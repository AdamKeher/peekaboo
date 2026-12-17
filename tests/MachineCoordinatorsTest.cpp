#include "core/BlitProfiler.h"
#include "core/CompiledProgram.h"
#include "core/DebugSession.h"
#include "core/DiskProfiler.h"
#include "core/LogSnapshots.h"
#include "core/Machine.h"
#include "core/RegWriteProfiler.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

// The three coordinators that sit between the machine and the debugger's surfaces - the log
// snapshots, the compiled program and the debug session - with a machine that is not running.
// The log snapshots and the compiled program reach the machine's emulator through a function
// (main moved them into adm_core that way); the debug session holds the core::Machine.
namespace {

using adm::core::CompiledProgram;
using adm::core::DebugSession;
using adm::core::LogSnapshots;
using adm::core::Machine;

TEST(MachineCoordinators, LogSnapshotsWithNoMachineAreUnavailable)
{
    LogSnapshots logs;
    logs.Init(nullptr, nullptr, nullptr, nullptr);
    EXPECT_FALSE(logs.MakeAudioLogSnapshot().available);
    EXPECT_FALSE(logs.MakeBlitLogSnapshot(0).available);
    EXPECT_FALSE(logs.MakeRegLogSnapshot(0).available);
    EXPECT_FALSE(logs.MakeDiskLogSnapshot({}).available);
}

TEST(MachineCoordinators, LogSnapshotsOfAStoppedMachineAreUnavailable)
{
    auto machine = std::make_unique<Machine>();
    adm::core::BlitProfiler blits;
    adm::core::RegWriteProfiler regWrites;
    adm::core::DiskProfiler disk;
    LogSnapshots logs;
    logs.Init([&machine]() { return &machine->Emulator(); }, &blits, &regWrites, &disk);
    // The per-frame logs are a running machine's; the audio path's health is the emulator's.
    EXPECT_FALSE(logs.MakeBlitLogSnapshot(0).available);
    EXPECT_FALSE(logs.MakeRegLogSnapshot(0).available);
    EXPECT_FALSE(logs.MakeDiskLogSnapshot({}).available);
    EXPECT_TRUE(logs.MakeAudioLogSnapshot().available);
}

struct CompiledProgramFixture : ::testing::Test
{
    std::filesystem::path dir;
    void SetUp() override
    {
        dir = std::filesystem::temp_directory_path() /
              ("peekaboo_compiled_" +
               std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
    }
    void TearDown() override { std::filesystem::remove_all(dir); }

    std::string Write(const std::string& name, const std::vector<uint8_t>& bytes)
    {
        const auto path = dir / name;
        std::ofstream(path, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        return path.string();
    }
};

TEST_F(CompiledProgramFixture, ABuiltProgramIsHandedToTheHostToBoot)
{
    auto machine = std::make_unique<Machine>();
    std::vector<uint8_t> seenBytes;
    std::string seenName;
    CompiledProgram program;
    CompiledProgram::Ops ops;
    ops.emulator = [&machine]() { return &machine->Emulator(); };
    ops.isRunning = [&machine]() { return machine->IsRunning(); };
    ops.runExecutable = [&](const std::vector<uint8_t>& bytes, const std::string& name,
                            std::string&) {
        seenBytes = bytes;
        seenName = name;
        return true;
    };
    program.Init(std::move(ops), nullptr);

    const std::vector<uint8_t> hunk{0x00, 0x00, 0x03, 0xF3, 0x00, 0x00, 0x00, 0x00};
    std::string error;
    EXPECT_TRUE(program.RunViaBootableAdf(Write("game.exe", hunk), error)) << error;
    EXPECT_EQ(seenBytes, hunk);
    EXPECT_EQ(seenName, "game.exe");
}

TEST_F(CompiledProgramFixture, WhatIsNotAnAmigaExecutableNeverReachesTheHost)
{
    auto machine = std::make_unique<Machine>();
    bool asked = false;
    CompiledProgram program;
    CompiledProgram::Ops ops;
    ops.emulator = [&machine]() { return &machine->Emulator(); };
    ops.runExecutable = [&](const std::vector<uint8_t>&, const std::string&, std::string&) {
        asked = true;
        return true;
    };
    program.Init(std::move(ops), nullptr);

    std::string error;
    EXPECT_FALSE(program.RunViaBootableAdf(Write("notes.txt", {'h', 'e', 'l', 'l', 'o'}), error));
    EXPECT_NE(error.find("HUNK_HEADER"), std::string::npos) << error;
    EXPECT_FALSE(program.RunViaBootableAdf((dir / "missing.exe").string(), error));
    EXPECT_FALSE(asked);
}

TEST_F(CompiledProgramFixture, WithNoHostToBootItTheRunIsRefused)
{
    CompiledProgram program;
    program.Init({}, nullptr);
    std::string error;
    EXPECT_FALSE(
        program.RunViaBootableAdf(Write("game.exe", {0x00, 0x00, 0x03, 0xF3, 0x00, 0x00}), error));
    EXPECT_FALSE(error.empty());
}

TEST(MachineCoordinators, AnIdleDebugSessionSwallowsNoStops)
{
    auto machine = std::make_unique<Machine>();
    DebugSession session;
    session.Init(machine.get(), nullptr, nullptr, nullptr, nullptr, nullptr);
    // What the application installs as the machine's first break filter.
    const auto filter = machine->AddBreakFilter(Machine::BreakStage::BeforeBuiltin, [&session]() {
        return session.ConsumeStopOnEntryWatch();
    });
    EXPECT_FALSE(machine->Run().debugBreakFilter());
}

} // namespace
