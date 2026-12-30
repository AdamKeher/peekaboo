#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../src/core/DapRequestHandler.h"
#include "../src/core/DapTargetOps.h"

using adm::core::CodeLocation;
using adm::core::DapBreakAdd;
using adm::core::DapBreakCondition;
using adm::core::DapFrame;
using adm::core::DapInstruction;
using adm::core::DapRequestHandler;
using adm::core::DapSourcePos;
using adm::core::DapTargetOps;
using adm::core::GdbRegs;
using adm::core::LocalVariable;
using adm::core::SourceStepKind;
using adm::core::ValueFormat;
using adm::core::VariableValue;
using json = nlohmann::json;

namespace {

// A fake machine: 64 KB of flat memory, a line table for one file, and a record of everything
// the handler asked it to do.
struct FakeTarget
{
    bool running = true;
    bool halted = true;
    bool placed = true; // the program's sections are relocated (line -> address resolves)
    bool lines = true;  // a line table is loaded
    GdbRegs regs;
    std::vector<uint8_t> mem = std::vector<uint8_t>(0x10000, 0);
    uint32_t mappedEnd = 0x10000;

    // main.c: line -> address, and the reverse.
    std::map<uint32_t, uint32_t> lineAddr = {{10, 0x1000}, {11, 0x1004}, {20, 0x1100}};
    std::map<std::string, uint32_t> functions = {{"main", 0x1000}, {"helper", 0x1100}};
    std::set<uint32_t> userBreakpoints; // set by someone other than DAP
    std::map<uint32_t, DapBreakCondition> breakpoints;
    std::vector<uint32_t> removed;
    uint64_t exceptionMask = 0;
    std::vector<DapFrame> frames;
    std::vector<std::string> output;
    uint64_t outputSeq = 0;

    int conts = 0, interrupts = 0, steps = 0, stepOvers = 0, launches = 0;
    bool stepOverAsync = false;
    std::vector<SourceStepKind> sourceSteps;
    std::string lastConsole;
    std::string launchedProgram;
    std::set<std::string> existing; // when set, the only files that exist
    bool reverse = false;
    int reverseSteps = 0;

    DapTargetOps Ops()
    {
        DapTargetOps ops;
        ops.isRunning = [this] { return running; };
        ops.isHalted = [this] { return halted; };
        ops.cpuName = [] { return std::string("68000"); };
        ops.readRegs = [this](GdbRegs& out) {
            out = regs;
            return true;
        };
        ops.writeReg = [this](int idx, uint32_t v) {
            if (idx < 8)
                regs.d[idx] = v;
            else if (idx < 16)
                regs.a[idx - 8] = v;
            else if (idx == 16)
                regs.sr = v;
            else
                regs.pc = v;
            return true;
        };
        ops.readMem = [this](uint32_t addr, uint8_t* out, size_t len, std::vector<bool>* valid) {
            if (valid)
                valid->assign(len, false);
            for (size_t i = 0; i < len; ++i) {
                const uint32_t a = addr + static_cast<uint32_t>(i);
                if (a < mappedEnd) {
                    out[i] = mem[a];
                    if (valid)
                        (*valid)[i] = true;
                }
            }
            return len;
        };
        ops.writeMem = [this](uint32_t addr, const uint8_t* data, size_t len, std::string& err) {
            if (addr + len > mappedEnd) {
                err = "unmapped";
                return false;
            }
            std::memcpy(mem.data() + addr, data, len);
            return true;
        };
        ops.vectorBase = [] { return 0u; };
        ops.addBreakpoint = [this](uint32_t addr, const DapBreakCondition& c, std::string&) {
            if (userBreakpoints.count(addr))
                return DapBreakAdd::AlreadyThere;
            breakpoints[addr] = c;
            return DapBreakAdd::Added;
        };
        ops.removeBreakpoint = [this](uint32_t addr) {
            removed.push_back(addr);
            return breakpoints.erase(addr) > 0;
        };
        ops.isPcBreakpoint = [this](uint32_t addr) {
            return userBreakpoints.count(addr) > 0 || breakpoints.count(addr) > 0;
        };
        ops.exceptionMask = [this] { return exceptionMask; };
        ops.setExceptionMask = [this](uint64_t m) { exceptionMask = m; };
        ops.resolveLocation = [this](const std::string& spec) {
            CodeLocation loc;
            const size_t colon = spec.rfind(':');
            if (colon != std::string::npos && colon > 1) {
                if (!lines) {
                    loc.error = "no line table";
                    return loc;
                }
                const std::string file = spec.substr(0, colon);
                if (file.find("main.c") == std::string::npos) {
                    loc.error = "no file matching";
                    return loc;
                }
                const uint32_t line = static_cast<uint32_t>(std::stoul(spec.substr(colon + 1)));
                auto it = lineAddr.lower_bound(line); // moves forward to a line with code
                if (it == lineAddr.end()) {
                    loc.error = "no code";
                    return loc;
                }
                if (!placed) {
                    loc.error = "the program is not placed in memory yet";
                    return loc;
                }
                loc.ok = true;
                loc.addresses = {it->second};
                loc.description = "main.c:" + std::to_string(it->first);
                return loc;
            }
            auto it = functions.find(spec);
            if (it == functions.end() || !placed) {
                loc.error = "no symbol " + spec;
                return loc;
            }
            loc.ok = true;
            loc.addresses = {it->second};
            return loc;
        };
        ops.lineAt = [this](uint32_t pc) -> std::optional<DapSourcePos> {
            for (const auto& [line, addr] : lineAddr)
                if (addr == pc)
                    return DapSourcePos{"C:/proj/src/main.c", line};
            return std::nullopt;
        };
        ops.callStack = [this](std::vector<DapFrame>& out, std::string& why) {
            if (frames.empty()) {
                why = "no CFI";
                return false;
            }
            out = frames;
            return true;
        };
        ops.locals = [](std::string& fn, std::vector<LocalVariable>& out, std::string&) {
            fn = "main";
            LocalVariable a;
            a.name = "count";
            a.type = "int";
            LocalVariable b;
            b.name = "gone";
            b.type = "int";
            b.available = false;
            out = {a, b};
            return true;
        };
        ops.evaluate = [](const std::string& expr, ValueFormat fmt) {
            VariableValue v;
            if (expr == "count") {
                v.ok = true;
                v.type = "int";
                v.value = fmt == ValueFormat::Hex ? "0x2a" : "42";
                v.address = 0x2000;
            } else {
                v.error = "no symbol \"" + expr + "\" in current context";
            }
            return v;
        };
        ops.disassemble = [this](uint32_t addr, DapInstruction& out) {
            if (addr >= mappedEnd)
                return false;
            // 4-byte instructions at 0x1000..0x1010, 2 bytes elsewhere.
            const uint32_t len = (addr >= 0x1000 && addr < 0x1010) ? 4 : 2;
            out.text = len == 4 ? "MOVE.W #1,D0" : "NOP";
            out.bytes = len == 4 ? "303C0001" : "4E71";
            out.next = addr + len;
            return true;
        };
        ops.symbolAt = [this](uint32_t addr, std::string& name, uint32_t& offset) {
            const std::pair<const std::string, uint32_t>* best = nullptr;
            for (const auto& f : functions)
                if (f.second <= addr && (!best || f.second > best->second))
                    best = &f;
            if (!best || addr - best->second > 0x100)
                return false;
            name = best->first;
            offset = addr - best->second;
            return true;
        };
        ops.consoleCommand = [this](const std::string& cmd) {
            lastConsole = cmd;
            return std::string("console said ") + cmd + "\n";
        };
        ops.outputLinesAfter = [this](uint64_t after, std::vector<std::string>& out) {
            for (size_t i = 0; i < output.size(); ++i)
                if (i + 1 > after)
                    out.push_back(output[i]);
            return static_cast<uint64_t>(output.size());
        };
        ops.cont = [this] {
            ++conts;
            halted = false;
        };
        ops.interrupt = [this] {
            ++interrupts;
            halted = true;
        };
        ops.stepInstruction = [this] { ++steps; };
        ops.stepOverInstruction = [this] {
            ++stepOvers;
            if (stepOverAsync)
                halted = false;
            return stepOverAsync;
        };
        ops.stepOutInstruction = [this] {
            halted = false;
            return std::string();
        };
        ops.sourceStep = [this](SourceStepKind k, std::string&) {
            sourceSteps.push_back(k);
            halted = false;
            return true;
        };
        ops.stepActive = [] { return false; };
        ops.hasLineInfo = [this] { return lines; };
        ops.canReverse = [this] { return reverse; };
        ops.reverseStep = [this](std::string&) {
            ++reverseSteps;
            return true;
        };
        ops.reverseContinue = [](std::string&) { return true; };
        ops.launch = [this](const std::string& program, bool, std::string&) {
            ++launches;
            launchedProgram = program;
            halted = false;
            return true;
        };
        ops.fileExists = [this](const std::string& p) {
            if (!existing.empty())
                return existing.count(p) > 0;
            return p.find("missing") == std::string::npos;
        };
        return ops;
    }
};

class DapHandlerTest : public ::testing::Test
{
protected:
    FakeTarget target;
    DapTargetOps ops;
    DapRequestHandler handler;
    int seq = 1;

    void SetUp() override { ops = target.Ops(); }

    DapRequestHandler::Result Send(const std::string& command, json args = json::object())
    {
        json req = {{"seq", seq++}, {"type", "request"}, {"command", command}};
        if (!args.empty())
            req["arguments"] = std::move(args);
        return handler.Handle(req, ops);
    }

    static const json* Find(const DapRequestHandler::Result& r, const std::string& type,
                            const std::string& name)
    {
        for (const auto& m : r.messages) {
            if (m.value("type", "") != type)
                continue;
            if (type == "event" && m.value("event", "") == name)
                return &m;
            if (type == "response" && m.value("command", "") == name)
                return &m;
        }
        return nullptr;
    }

    static json ResponseOf(const DapRequestHandler::Result& r)
    {
        for (const auto& m : r.messages)
            if (m.value("type", "") == "response")
                return m;
        return json();
    }

    // initialize + configurationDone, attached to whatever runs.
    void Attach()
    {
        Send("initialize", {{"adapterID", "peekaboo"}});
        Send("attach");
        Send("configurationDone");
    }
};

TEST_F(DapHandlerTest, RequestsBeforeInitializeAreRefused)
{
    auto r = Send("threads");
    ASSERT_EQ(r.messages.size(), 1u);
    EXPECT_FALSE(r.messages[0]["success"].get<bool>());
}

TEST_F(DapHandlerTest, WronglyTypedEnvelopeFieldsAreAnsweredNotThrown)
{
    // DBG-02: value() throws when the key holds another type. type and command were read before
    // Handle's try, and seq and command in every answer, the catch's included.
    auto check = [&](const char* text) {
        const json request = json::parse(text);
        DapRequestHandler::Result r;
        EXPECT_NO_THROW(r = handler.Handle(request, ops)) << text;
        for (const auto& m : r.messages) {
            if (m.value("type", "") != "response")
                continue;
            EXPECT_TRUE(m["request_seq"].is_number_integer()) << text;
            EXPECT_TRUE(m["command"].is_string()) << text;
        }
        return r;
    };
    check(R"({"seq":"1","type":"request","command":"threads"})");
    check(R"({"type":5})");
    check(R"({"seq":1,"type":["request"],"command":"threads"})");
    check(R"({"seq":1,"type":"request","command":5})");
    check(R"([1,2,3])");
    check(R"("request")");
    check(R"(null)");
    // A null seq on a good request: answered, numbered 0.
    const auto init = check(R"({"seq":null,"type":"request","command":"initialize"})");
    ASSERT_FALSE(init.messages.empty());
    EXPECT_EQ(init.messages[0]["request_seq"], 0);
    EXPECT_TRUE(init.messages[0]["success"].get<bool>());
    // Inside the try: a bad argument is a failed response that still names its request.
    const auto bad =
        check(R"({"seq":"x","type":"request","command":"evaluate","arguments":{"expression":5}})");
    ASSERT_EQ(bad.messages.size(), 1u);
    EXPECT_FALSE(bad.messages[0]["success"].get<bool>());
    EXPECT_EQ(bad.messages[0]["command"], "evaluate");
    const auto seqText = check(R"({"seq":"2","type":"request","command":"threads"})");
    ASSERT_EQ(seqText.messages.size(), 1u);
    EXPECT_TRUE(seqText.messages[0]["success"].get<bool>());
    EXPECT_EQ(seqText.messages[0]["request_seq"], 0);
}

TEST_F(DapHandlerTest, InitializeAnswersCapabilitiesThenTheInitializedEvent)
{
    auto r = Send("initialize", {{"adapterID", "peekaboo"}});
    ASSERT_EQ(r.messages.size(), 2u);
    EXPECT_EQ(r.messages[0]["type"], "response");
    EXPECT_TRUE(r.messages[0]["success"].get<bool>());
    const json& caps = r.messages[0]["body"];
    EXPECT_TRUE(caps["supportsConfigurationDoneRequest"].get<bool>());
    EXPECT_TRUE(caps["supportsDisassembleRequest"].get<bool>());
    EXPECT_TRUE(caps["supportsInstructionBreakpoints"].get<bool>());
    EXPECT_FALSE(caps["supportsStepBack"].get<bool>()); // the fake has no history
    EXPECT_FALSE(caps["exceptionBreakpointFilters"].empty());
    EXPECT_EQ(r.messages[1]["event"], "initialized");
    // Responses carry no seq of their own: the server numbers them.
    EXPECT_FALSE(r.messages[0].contains("seq"));
    EXPECT_EQ(r.messages[0]["request_seq"], 1);
}

TEST_F(DapHandlerTest, StepBackIsAdvertisedOnlyWhenTheMachineCanReverse)
{
    target.reverse = true;
    auto r = Send("initialize");
    EXPECT_TRUE(r.messages[0]["body"]["supportsStepBack"].get<bool>());
}

TEST_F(DapHandlerTest, ThreadsNamesTheCpu)
{
    Attach();
    const json resp = ResponseOf(Send("threads"));
    ASSERT_EQ(resp["body"]["threads"].size(), 1u);
    EXPECT_EQ(resp["body"]["threads"][0]["id"], DapRequestHandler::kThreadId);
    EXPECT_EQ(resp["body"]["threads"][0]["name"], "CPU (68000)");
}

TEST_F(DapHandlerTest, SourceBreakpointsResolveAndReplaceTheirFile)
{
    Attach();
    json args = {{"source", {{"path", "C:\\proj\\src\\main.c"}}},
                 {"breakpoints", json::array({{{"line", 10}}, {{"line", 15}}})}};
    json resp = ResponseOf(Send("setBreakpoints", args));
    ASSERT_TRUE(resp["success"].get<bool>());
    const json& bps = resp["body"]["breakpoints"];
    ASSERT_EQ(bps.size(), 2u);
    EXPECT_TRUE(bps[0]["verified"].get<bool>());
    EXPECT_EQ(bps[0]["line"], 10);
    EXPECT_EQ(bps[0]["instructionReference"], "0x00001000");
    // Line 15 has no code: it moves forward to line 20, and says so.
    EXPECT_TRUE(bps[1]["verified"].get<bool>());
    EXPECT_EQ(bps[1]["line"], 20);
    EXPECT_TRUE(target.breakpoints.count(0x1000));
    EXPECT_TRUE(target.breakpoints.count(0x1100));

    // Setting the file again replaces its breakpoints.
    args["breakpoints"] = json::array({{{"line", 11}}});
    resp = ResponseOf(Send("setBreakpoints", args));
    EXPECT_EQ(resp["body"]["breakpoints"].size(), 1u);
    EXPECT_FALSE(target.breakpoints.count(0x1000));
    EXPECT_FALSE(target.breakpoints.count(0x1100));
    EXPECT_TRUE(target.breakpoints.count(0x1004));

    // And an empty list clears it.
    args["breakpoints"] = json::array();
    Send("setBreakpoints", args);
    EXPECT_TRUE(target.breakpoints.empty());
}

TEST_F(DapHandlerTest, ABreakpointSomeoneElseSetIsNeverRemoved)
{
    Attach();
    target.userBreakpoints.insert(0x1000);
    json args = {{"source", {{"path", "C:/proj/src/main.c"}}},
                 {"breakpoints", json::array({{{"line", 10}}})}};
    json resp = ResponseOf(Send("setBreakpoints", args));
    EXPECT_TRUE(resp["body"]["breakpoints"][0]["verified"].get<bool>());
    args["breakpoints"] = json::array();
    Send("setBreakpoints", args);
    EXPECT_TRUE(std::find(target.removed.begin(), target.removed.end(), 0x1000u) ==
                target.removed.end());
}

TEST_F(DapHandlerTest, TwoBreakpointsOnOneInstructionShareItsNode)
{
    Attach();
    Send("setBreakpoints", {{"source", {{"path", "C:/proj/src/main.c"}}},
                            {"breakpoints", json::array({{{"line", 10}}})}});
    Send("setFunctionBreakpoints", {{"breakpoints", json::array({{{"name", "main"}}})}});
    // Clearing the function breakpoint leaves the line's breakpoint in place.
    Send("setFunctionBreakpoints", {{"breakpoints", json::array()}});
    EXPECT_TRUE(target.breakpoints.count(0x1000));
    Send("setBreakpoints",
         {{"source", {{"path", "C:/proj/src/main.c"}}}, {"breakpoints", json::array()}});
    EXPECT_FALSE(target.breakpoints.count(0x1000));
}

TEST_F(DapHandlerTest, ConditionsAndHitCountsBecomeBpnodeTerms)
{
    Attach();
    json resp = ResponseOf(
        Send("setBreakpoints",
             {{"source", {{"path", "C:/proj/src/main.c"}}},
              {"breakpoints", json::array({{{"line", 10}, {"condition", "d0 == $10"}},
                                           {{"line", 20}, {"hitCondition", "5"}},
                                           {{"line", 11}, {"condition", "count > 3"}}})}}));
    const json& bps = resp["body"]["breakpoints"];
    ASSERT_EQ(bps.size(), 3u);
    EXPECT_TRUE(bps[0]["verified"].get<bool>());
    EXPECT_TRUE(target.breakpoints[0x1000].enabled);
    EXPECT_EQ(target.breakpoints[0x1000].operand, "D0");
    EXPECT_EQ(target.breakpoints[0x1000].value, 0x10u);
    EXPECT_EQ(target.breakpoints[0x1100].ignoreCount, 4); // stop on the 5th hit
    // A C-variable condition cannot be a bpnode: refused, with a reason, not placed.
    EXPECT_FALSE(bps[2]["verified"].get<bool>());
    EXPECT_TRUE(bps[2].contains("message"));
    EXPECT_FALSE(target.breakpoints.count(0x1004));
}

TEST(DapConditionTest, ParsesRegistersMemoryAndMasks)
{
    DapBreakCondition c;
    std::string err;
    ASSERT_TRUE(DapRequestHandler::ParseCondition("a7 != 0x1000", c, err)) << err;
    EXPECT_EQ(c.operand, "A7");
    EXPECT_EQ(c.oper, "!=");
    EXPECT_EQ(c.value, 0x1000u);
    ASSERT_TRUE(DapRequestHandler::ParseCondition("[$dff006].w >= 44", c, err)) << err;
    EXPECT_EQ(c.operand, "M00DFF006.W");
    EXPECT_EQ(c.oper, ">=");
    EXPECT_EQ(c.value, 44u);
    ASSERT_TRUE(DapRequestHandler::ParseCondition("(d1 & $ff) == 3", c, err)) << err;
    EXPECT_EQ(c.operand, "D1");
    EXPECT_EQ(c.mask, 0xFFu);
    ASSERT_TRUE(DapRequestHandler::ParseCondition("sp<=$7FFFE", c, err)) << err;
    EXPECT_EQ(c.operand, "A7");
    EXPECT_EQ(c.oper, "<=");
    EXPECT_FALSE(DapRequestHandler::ParseCondition("x == 1", c, err));
    EXPECT_FALSE(DapRequestHandler::ParseCondition("d0", c, err));
}

TEST_F(DapHandlerTest, LaunchWaitsForConfigurationDoneAndResolvesAtTheEntryPoint)
{
    target.placed = false; // nothing is in memory before the program runs
    target.halted = false;
    Send("initialize");
    json resp =
        ResponseOf(Send("launch", {{"program", "C:/proj/out/a.exe"}, {"stopOnEntry", true}}));
    EXPECT_TRUE(resp["success"].get<bool>());
    EXPECT_EQ(target.launches, 0) << "the program must not start before its breakpoints are in";

    resp = ResponseOf(Send("setBreakpoints", {{"source", {{"path", "C:/proj/src/main.c"}}},
                                              {"breakpoints", json::array({{{"line", 10}}})}}));
    EXPECT_FALSE(resp["body"]["breakpoints"][0]["verified"].get<bool>());
    const int id = resp["body"]["breakpoints"][0]["id"];

    Send("configurationDone");
    EXPECT_EQ(target.launches, 1);
    EXPECT_EQ(target.launchedProgram, "C:/proj/out/a.exe");

    // The launch's own trap is held, not reported as a pause.
    target.halted = true;
    EXPECT_TRUE(handler.OnStopped(DapRequestHandler::StopCause::Break, 0, ops).messages.empty());

    // At the entry point the program is placed: the breakpoint verifies, then the stop.
    target.placed = true;
    target.regs.pc = 0x0F00;
    auto r = handler.OnEntry(true, 0x0F00, {}, ops);
    const json* changed = Find(r, "event", "breakpoint");
    ASSERT_NE(changed, nullptr);
    EXPECT_EQ((*changed)["body"]["breakpoint"]["id"], id);
    EXPECT_TRUE((*changed)["body"]["breakpoint"]["verified"].get<bool>());
    const json* stopped = Find(r, "event", "stopped");
    ASSERT_NE(stopped, nullptr);
    EXPECT_EQ((*stopped)["body"]["reason"], "entry");
}

TEST_F(DapHandlerTest, LaunchWithoutStopOnEntryRunsOnFromTheEntryPoint)
{
    target.placed = false;
    Send("initialize");
    Send("launch", {{"program", "C:/proj/out/a.exe"}});
    Send("configurationDone");
    target.placed = true;
    target.halted = true;
    const int before = target.conts;
    auto r = handler.OnEntry(true, 0x0F00, {}, ops);
    EXPECT_EQ(Find(r, "event", "stopped"), nullptr);
    EXPECT_EQ(target.conts, before + 1);
    EXPECT_TRUE(handler.TargetRunning());
}

TEST_F(DapHandlerTest, LaunchRefusesAMissingOrRelativeProgram)
{
    Send("initialize");
    EXPECT_FALSE(
        ResponseOf(Send("launch", {{"program", "C:/missing.exe"}}))["success"].get<bool>());
    EXPECT_FALSE(ResponseOf(Send("launch", {{"program", "a.exe"}}))["success"].get<bool>());
    EXPECT_FALSE(ResponseOf(Send("launch"))["success"].get<bool>());
}

TEST_F(DapHandlerTest, StopsAreClassified)
{
    Attach();
    Send("setBreakpoints", {{"source", {{"path", "C:/proj/src/main.c"}}},
                            {"breakpoints", json::array({{{"line", 10}}})}});
    Send("continue");

    // At one of ours: a breakpoint stop naming it.
    target.halted = true;
    target.regs.pc = 0x1000;
    auto r = handler.OnStopped(DapRequestHandler::StopCause::Break, 0, ops);
    const json* s = Find(r, "event", "stopped");
    ASSERT_NE(s, nullptr);
    EXPECT_EQ((*s)["body"]["reason"], "breakpoint");
    EXPECT_EQ((*s)["body"]["hitBreakpointIds"].size(), 1u);

    // A watchpoint.
    Send("continue");
    r = handler.OnStopped(DapRequestHandler::StopCause::WriteWatch, 0x2000, ops);
    s = Find(r, "event", "stopped");
    EXPECT_EQ((*s)["body"]["reason"], "data breakpoint");
    EXPECT_NE((*s)["body"]["description"].get<std::string>().find("$00002000"), std::string::npos);

    // An armed exception: the pc is the vector's handler.
    Send("setExceptionBreakpoints", {{"filters", json::array({"illegal"})}});
    EXPECT_EQ(target.exceptionMask, uint64_t{1} << 4);
    target.mem[0x10] = 0x00;
    target.mem[0x11] = 0x00;
    target.mem[0x12] = 0x30;
    target.mem[0x13] = 0x00; // vector 4 -> $3000
    Send("continue");
    target.regs.pc = 0x3000;
    r = handler.OnStopped(DapRequestHandler::StopCause::Break, 0, ops);
    s = Find(r, "event", "stopped");
    EXPECT_EQ((*s)["body"]["reason"], "exception");
    EXPECT_NE((*s)["body"]["description"].get<std::string>().find("Illegal"), std::string::npos);

    // Nothing of ours: a pause.
    Send("continue");
    target.regs.pc = 0x4000;
    r = handler.OnStopped(DapRequestHandler::StopCause::Break, 0, ops);
    s = Find(r, "event", "stopped");
    EXPECT_EQ((*s)["body"]["reason"], "pause");
}

TEST_F(DapHandlerTest, ExceptionFiltersLeaveTheConsolesBitsAlone)
{
    Attach();
    target.exceptionMask = uint64_t{1} << 3; // EB 3 from the console
    Send("setExceptionBreakpoints", {{"filters", json::array({"illegal", "zerodiv"})}});
    EXPECT_EQ(target.exceptionMask, (uint64_t{1} << 3) | (uint64_t{1} << 4) | (uint64_t{1} << 5));
    Send("setExceptionBreakpoints", {{"filters", json::array()}});
    EXPECT_EQ(target.exceptionMask, uint64_t{1} << 3);
}

TEST_F(DapHandlerTest, StackTraceMapsRelativePathsToTheClientsFile)
{
    Attach();
    Send("setBreakpoints", {{"source", {{"path", "C:\\proj\\src\\engine\\copper.c"}}},
                            {"breakpoints", json::array()}});
    DapFrame inner;
    inner.pc = 0x1004;
    inner.name = "copper_init";
    inner.file = "../src/engine/copper.c";
    inner.line = 33;
    DapFrame outer;
    outer.pc = 0x1100;
    outer.name = "main";
    outer.file = "/abs/main.c";
    outer.line = 7;
    DapFrame rom;
    rom.pc = 0xFC0000;
    target.frames = {inner, outer, rom};
    const json resp = ResponseOf(Send("stackTrace", {{"threadId", 1}}));
    const json& frames = resp["body"]["stackFrames"];
    ASSERT_EQ(frames.size(), 3u);
    EXPECT_EQ(frames[0]["name"], "copper_init");
    EXPECT_EQ(frames[0]["source"]["path"], "C:\\proj\\src\\engine\\copper.c");
    EXPECT_EQ(frames[0]["line"], 33);
    EXPECT_EQ(frames[0]["instructionPointerReference"], "0x00001004");
    EXPECT_EQ(frames[1]["source"]["path"], "/abs/main.c");
    EXPECT_FALSE(frames[2].contains("source"));
    EXPECT_EQ(frames[2]["name"], "$00FC0000");
    EXPECT_EQ(resp["body"]["totalFrames"], 3);

    // Paging.
    const json page = ResponseOf(Send("stackTrace", {{"startFrame", 1}, {"levels", 1}}));
    ASSERT_EQ(page["body"]["stackFrames"].size(), 1u);
    EXPECT_EQ(page["body"]["stackFrames"][0]["id"], 1);
}

TEST_F(DapHandlerTest, StackTraceFallsBackToThePcWithoutCallFrameInfo)
{
    Attach();
    target.regs.pc = 0x1100;
    const json resp = ResponseOf(Send("stackTrace", {{"threadId", 1}}));
    ASSERT_EQ(resp["body"]["stackFrames"].size(), 1u);
    EXPECT_EQ(resp["body"]["stackFrames"][0]["line"], 20);
}

TEST_F(DapHandlerTest, StackTraceRefusesWhileRunning)
{
    Attach();
    target.halted = false;
    EXPECT_FALSE(ResponseOf(Send("stackTrace"))["success"].get<bool>());
}

TEST_F(DapHandlerTest, RegistersLocalsAndFlags)
{
    Attach();
    target.regs.d[0] = 0x12345678;
    target.regs.a[7] = 0x7FFF0;
    target.regs.sr = 0x2704;
    json scopes = ResponseOf(Send("scopes", {{"frameId", 0}}))["body"]["scopes"];
    ASSERT_EQ(scopes.size(), 2u);
    EXPECT_EQ(scopes[0]["name"], "Locals");
    EXPECT_EQ(scopes[1]["name"], "Registers");

    json regs = ResponseOf(
        Send("variables",
             {{"variablesReference", scopes[1]["variablesReference"]}}))["body"]["variables"];
    ASSERT_EQ(regs.size(), 18u);
    EXPECT_EQ(regs[0]["name"], "d0");
    EXPECT_EQ(regs[0]["value"], "$12345678");
    EXPECT_EQ(regs[15]["name"], "sp");
    EXPECT_EQ(regs[15]["memoryReference"], "0x0007FFF0");
    EXPECT_EQ(regs[16]["value"], "$2704");
    json flags = ResponseOf(
        Send("variables",
             {{"variablesReference", regs[16]["variablesReference"]}}))["body"]["variables"];
    auto flag = [&](const std::string& n) {
        for (const auto& f : flags)
            if (f["name"] == n)
                return f["value"].get<std::string>();
        return std::string("?");
    };
    EXPECT_EQ(flag("S"), "1");
    EXPECT_EQ(flag("I"), "7");
    EXPECT_EQ(flag("Z"), "1");
    EXPECT_EQ(flag("C"), "0");

    json locals = ResponseOf(
        Send("variables",
             {{"variablesReference", scopes[0]["variablesReference"]}}))["body"]["variables"];
    ASSERT_EQ(locals.size(), 2u);
    EXPECT_EQ(locals[0]["value"], "42");
    EXPECT_EQ(locals[0]["memoryReference"], "0x00002000");
    EXPECT_EQ(locals[1]["value"], "<optimized out>");

    // An outer frame has no live registers.
    DapFrame a, b;
    a.pc = 0x1000;
    b.pc = 0x1100;
    target.frames = {a, b};
    Send("continue"); // invalidate the frame cache
    target.halted = true;
    handler.OnStopped(DapRequestHandler::StopCause::Break, 0, ops);
    EXPECT_TRUE(ResponseOf(Send("scopes", {{"frameId", 1}}))["body"]["scopes"].empty());
}

TEST_F(DapHandlerTest, SetVariableWritesRegistersAndFlags)
{
    Attach();
    json r = ResponseOf(
        Send("setVariable", {{"variablesReference", 1}, {"name", "d3"}, {"value", "$CAFE"}}));
    EXPECT_TRUE(r["success"].get<bool>());
    EXPECT_EQ(target.regs.d[3], 0xCAFEu);
    EXPECT_EQ(r["body"]["value"], "$0000CAFE");
    target.regs.sr = 0x2700;
    r = ResponseOf(Send("setVariable", {{"variablesReference", 2}, {"name", "Z"}, {"value", "1"}}));
    EXPECT_TRUE(r["success"].get<bool>());
    EXPECT_EQ(target.regs.sr, 0x2704u);
    r = ResponseOf(
        Send("setVariable", {{"variablesReference", 3}, {"name", "count"}, {"value", "1"}}));
    EXPECT_FALSE(r["success"].get<bool>());
}

TEST_F(DapHandlerTest, EvaluateTriesCThenRegistersMemoryAndSymbols)
{
    Attach();
    target.regs.a[0] = 0x00C00000;
    target.mem[0x100] = 0xBE;
    target.mem[0x101] = 0xEF;
    EXPECT_EQ(ResponseOf(Send("evaluate", {{"expression", "count"}}))["body"]["result"], "42");
    EXPECT_EQ(ResponseOf(Send("evaluate", {{"expression", "count"},
                                           {"format", {{"hex", true}}}}))["body"]["result"],
              "0x2a");
    EXPECT_EQ(ResponseOf(Send("evaluate", {{"expression", "a0"}}))["body"]["result"], "$00C00000");
    EXPECT_EQ(ResponseOf(Send("evaluate", {{"expression", "*$100.w"}}))["body"]["result"], "$BEEF");
    target.regs.a[1] = 0x100; // what a register points at
    EXPECT_EQ(ResponseOf(Send("evaluate", {{"expression", "*a1.b"}}))["body"]["result"], "$BE");
    EXPECT_EQ(ResponseOf(Send("evaluate", {{"expression", "helper"}}))["body"]["result"],
              "$00001100");
    const json bad = ResponseOf(Send("evaluate", {{"expression", "nosuch"}}));
    EXPECT_FALSE(bad["success"].get<bool>());
    // The C evaluator's reason, not the fallback's.
    EXPECT_NE(bad["message"].get<std::string>().find("no symbol"), std::string::npos);
}

TEST_F(DapHandlerTest, EvaluateRunsConsoleCommandsAfterAChevron)
{
    Attach();
    const json r =
        ResponseOf(Send("evaluate", {{"expression", "> d $c00000"}, {"context", "repl"}}));
    EXPECT_TRUE(r["success"].get<bool>());
    EXPECT_EQ(target.lastConsole, "d $c00000");
    EXPECT_EQ(r["body"]["result"], "console said d $c00000");
}

TEST_F(DapHandlerTest, ConsoleCommandsThatReachHostFilesAreNotRunOverDap)
{
    // DAP has no token: SM/LM and the other host-file commands stay with Peekaboo's own
    // console and MCP (DBG-A1).
    Attach();
    for (const char* line : {">SM C:/x.bin,0 FFFF", "> lm C:/x.bin,0", ">SCEN PLAY x.pkscn",
                             ">HD MOUNT DH0 C:/", ">  swap df1: add b.adf"}) {
        const json r = ResponseOf(Send("evaluate", {{"expression", line}, {"context", "repl"}}));
        EXPECT_FALSE(r["success"].get<bool>()) << line;
        EXPECT_NE(r["message"].get<std::string>().find("not run over DAP"), std::string::npos)
            << line;
    }
    EXPECT_EQ(target.lastConsole, "");
    // The machine's own commands still run.
    const json ok = ResponseOf(Send("evaluate", {{"expression", ">m 0"}, {"context", "repl"}}));
    EXPECT_TRUE(ok["success"].get<bool>());
    EXPECT_EQ(target.lastConsole, "m 0");
}

TEST_F(DapHandlerTest, ReadMemoryStopsAtTheFirstUnmappedByte)
{
    Attach();
    target.mappedEnd = 0x104;
    target.mem[0x100] = 1;
    target.mem[0x101] = 2;
    target.mem[0x102] = 3;
    target.mem[0x103] = 4;
    json r = ResponseOf(Send("readMemory", {{"memoryReference", "0x00000100"}, {"count", 8}}));
    EXPECT_EQ(r["body"]["address"], "0x00000100");
    EXPECT_EQ(r["body"]["data"], DapRequestHandler::Base64Encode(target.mem.data() + 0x100, 4));
    EXPECT_EQ(r["body"]["unreadableBytes"], 4);
    r = ResponseOf(Send("readMemory", {{"memoryReference", "$200"}, {"count", 8}}));
    EXPECT_FALSE(r["body"].contains("data"));
    EXPECT_EQ(r["body"]["unreadableBytes"], 8);
}

TEST_F(DapHandlerTest, WriteMemoryDecodesBase64)
{
    Attach();
    const uint8_t bytes[3] = {0xDE, 0xAD, 0x42};
    const json r =
        ResponseOf(Send("writeMemory", {{"memoryReference", "0x300"},
                                        {"offset", 1},
                                        {"data", DapRequestHandler::Base64Encode(bytes, 3)}}));
    EXPECT_TRUE(r["success"].get<bool>());
    EXPECT_EQ(r["body"]["bytesWritten"], 3);
    EXPECT_EQ(target.mem[0x301], 0xDE);
    EXPECT_EQ(target.mem[0x303], 0x42);
}

TEST(DapBase64Test, RoundTrips)
{
    for (size_t n = 0; n < 9; ++n) {
        std::vector<uint8_t> in(n);
        for (size_t i = 0; i < n; ++i)
            in[i] = static_cast<uint8_t>(i * 37 + 200);
        std::vector<uint8_t> out;
        ASSERT_TRUE(
            DapRequestHandler::Base64Decode(DapRequestHandler::Base64Encode(in.data(), n), out));
        EXPECT_EQ(in, out);
    }
    EXPECT_EQ(DapRequestHandler::Base64Encode(reinterpret_cast<const uint8_t*>("Man"), 3), "TWFu");
}

TEST_F(DapHandlerTest, DisassembleWalksBackToTheReference)
{
    Attach();
    // 4-byte instructions from $1000: asking for two before $1008 lands on $1000 and $1004.
    json r = ResponseOf(
        Send("disassemble",
             {{"memoryReference", "0x1008"}, {"instructionOffset", -2}, {"instructionCount", 4}}));
    const json& list = r["body"]["instructions"];
    ASSERT_EQ(list.size(), 4u);
    EXPECT_EQ(list[0]["address"], "0x00001000");
    EXPECT_EQ(list[1]["address"], "0x00001004");
    EXPECT_EQ(list[2]["address"], "0x00001008");
    EXPECT_EQ(list[3]["address"], "0x0000100C");
    EXPECT_EQ(list[0]["instruction"], "MOVE.W #1,D0");
    EXPECT_EQ(list[0]["line"], 10);
    EXPECT_EQ(list[1]["line"], 11);
}

TEST_F(DapHandlerTest, InstructionStepsStopAfterTheirResponse)
{
    Attach();
    auto r = Send("stepIn", {{"threadId", 1}, {"granularity", "instruction"}});
    ASSERT_EQ(r.messages.size(), 2u);
    EXPECT_EQ(r.messages[0]["type"], "response");
    EXPECT_EQ(r.messages[1]["event"], "stopped");
    EXPECT_EQ(r.messages[1]["body"]["reason"], "step");
    EXPECT_EQ(target.steps, 1);

    // A step over a call runs: the stop comes later, and is a step.
    target.stepOverAsync = true;
    r = Send("next", {{"threadId", 1}, {"granularity", "instruction"}});
    EXPECT_EQ(Find(r, "event", "stopped"), nullptr);
    target.halted = true;
    target.regs.pc = 0x1000; // even on a breakpoint address
    r = handler.OnStopped(DapRequestHandler::StopCause::Break, 0, ops);
    EXPECT_EQ((*Find(r, "event", "stopped"))["body"]["reason"], "step");
}

TEST_F(DapHandlerTest, SourceStepsEndWithTheHostsReport)
{
    Attach();
    auto r = Send("next", {{"threadId", 1}});
    EXPECT_EQ(Find(r, "event", "stopped"), nullptr);
    ASSERT_EQ(target.sourceSteps.size(), 1u);
    EXPECT_EQ(target.sourceSteps[0], SourceStepKind::Over);
    target.halted = true;
    r = handler.OnStopped(DapRequestHandler::StopCause::StepEnd, 0, ops);
    EXPECT_EQ((*Find(r, "event", "stopped"))["body"]["reason"], "step");

    // With no line table a statement step is an instruction step.
    target.lines = false;
    r = Send("stepIn", {{"threadId", 1}});
    EXPECT_EQ(target.sourceSteps.size(), 1u);
    EXPECT_EQ(target.steps, 1);
    EXPECT_NE(Find(r, "event", "stopped"), nullptr);
}

TEST_F(DapHandlerTest, StepBackNeedsHistory)
{
    Attach();
    EXPECT_FALSE(ResponseOf(Send("stepBack", {{"threadId", 1}}))["success"].get<bool>());
    target.reverse = true;
    auto r = Send("stepBack", {{"threadId", 1}});
    EXPECT_TRUE(ResponseOf(r)["success"].get<bool>());
    EXPECT_EQ(target.reverseSteps, 1);
    EXPECT_EQ((*Find(r, "event", "stopped"))["body"]["reason"], "step");
}

TEST_F(DapHandlerTest, PollReportsOutputAndStateChangesMadeInPeekaboo)
{
    target.output = {"old line"}; // history from before the session
    Attach();
    target.output.push_back("hello from KPrintF");
    auto r = handler.Poll(ops);
    const json* out = Find(r, "event", "output");
    ASSERT_NE(out, nullptr);
    EXPECT_EQ((*out)["body"]["output"], "hello from KPrintF\n");
    EXPECT_EQ(r.messages.size(), 1u);

    // Resumed from Peekaboo's toolbar: continued. Paused there: stopped (pause).
    target.halted = false;
    r = handler.Poll(ops);
    EXPECT_NE(Find(r, "event", "continued"), nullptr);
    target.halted = true;
    r = handler.Poll(ops);
    const json* s = Find(r, "event", "stopped");
    ASSERT_NE(s, nullptr);
    EXPECT_EQ((*s)["body"]["reason"], "pause");
    EXPECT_TRUE(handler.Poll(ops).messages.empty());

    // The machine going away ends the session, once.
    target.running = false;
    bool terminated = false;
    for (int i = 0; i < 40; ++i)
        if (Find(handler.Poll(ops), "event", "terminated"))
            terminated = true;
    EXPECT_TRUE(terminated);
}

TEST_F(DapHandlerTest, PauseStopsARunningMachine)
{
    Attach();
    Send("continue");
    EXPECT_EQ(target.conts, 1);
    auto r = Send("pause", {{"threadId", 1}});
    EXPECT_EQ(target.interrupts, 1);
    EXPECT_EQ((*Find(r, "event", "stopped"))["body"]["reason"], "pause");
}

TEST_F(DapHandlerTest, DisconnectTakesOutOurBreakpointsAndResumes)
{
    Attach();
    Send("setBreakpoints", {{"source", {{"path", "C:/proj/src/main.c"}}},
                            {"breakpoints", json::array({{{"line", 10}}, {{"line", 20}}})}});
    Send("setExceptionBreakpoints", {{"filters", json::array({"trap"})}});
    const auto r = Send("disconnect");
    EXPECT_TRUE(r.closeConnection);
    EXPECT_TRUE(target.breakpoints.empty());
    EXPECT_EQ(target.exceptionMask, 0u);
    EXPECT_EQ(target.conts, 1);
    EXPECT_FALSE(handler.Initialized());
}

TEST_F(DapHandlerTest, ClientGoneCleansUpWithoutResuming)
{
    Attach();
    Send("setFunctionBreakpoints", {{"breakpoints", json::array({{{"name", "helper"}}})}});
    EXPECT_TRUE(target.breakpoints.count(0x1100));
    handler.ClientGone(ops);
    EXPECT_TRUE(target.breakpoints.empty());
    EXPECT_EQ(target.conts, 0);
}

TEST_F(DapHandlerTest, InstructionBreakpointsTakeAReferenceAndOffset)
{
    Attach();
    const json r = ResponseOf(
        Send("setInstructionBreakpoints",
             {{"breakpoints", json::array({{{"instructionReference", "0x00001000"}, {"offset", 4}},
                                           {{"instructionReference", "0x00001001"}}})}}));
    EXPECT_TRUE(r["body"]["breakpoints"][0]["verified"].get<bool>());
    EXPECT_TRUE(target.breakpoints.count(0x1004));
    EXPECT_FALSE(r["body"]["breakpoints"][1]["verified"].get<bool>()); // odd address
}

TEST_F(DapHandlerTest, UnknownRequestsAreRefusedNotIgnored)
{
    Attach();
    const json r = ResponseOf(Send("gotoTargets"));
    EXPECT_FALSE(r["success"].get<bool>());
    EXPECT_NE(r["message"].get<std::string>().find("unsupported"), std::string::npos);
}

TEST_F(DapHandlerTest, AnAbsolutePathFromAnotherMachineIsMappedToThisOne)
{
    // The ELF was built in another checkout: its absolute path is not on this disk.
    DapFrame f;
    f.pc = 0x1000;
    f.file = "C:\\old\\clone\\tests\\target\\validation.s";
    f.line = 46;
    target.frames = {f};
    target.existing = {"C:/work/repo/tests/target/validation.s"};
    Send("initialize");
    Send("attach", {{"sourceRoot", "C:/work/repo"}});
    Send("configurationDone");
    json frames = ResponseOf(Send("stackTrace"))["body"]["stackFrames"];
    EXPECT_EQ(frames[0]["source"]["path"], "C:/work/repo/tests/target/validation.s");

    // A breakpoint in the same file from the client names the path it has open: that wins.
    Send("setBreakpoints", {{"source", {{"path", "D:\\mine\\target\\validation.s"}}},
                            {"breakpoints", json::array()}});
    Send("continue");
    target.halted = true;
    handler.OnStopped(DapRequestHandler::StopCause::Break, 0, ops);
    frames = ResponseOf(Send("stackTrace"))["body"]["stackFrames"];
    EXPECT_EQ(frames[0]["source"]["path"], "D:\\mine\\target\\validation.s");
}

TEST_F(DapHandlerTest, FramesWithoutDebugInfoAreNamedFromTheSymbolTable)
{
    Attach();
    DapFrame a, b;
    a.pc = 0x1104; // helper+4, no DWARF name
    b.pc = 0x1000; // main
    target.frames = {a, b};
    const json frames = ResponseOf(Send("stackTrace"))["body"]["stackFrames"];
    EXPECT_EQ(frames[0]["name"], "helper+$4");
    EXPECT_EQ(frames[1]["name"], "main");
}

TEST_F(DapHandlerTest, DisassemblyBackwardsDoesNotStartInsideAnInstruction)
{
    Attach();
    // $2000: a 6-byte LEA whose last word decodes as a 2-byte ADD from $2004, then a 6-byte MOVE
    // at $2006. A walk started at $2004 lands on $200C as well, one instruction short of the
    // truth; only a walk from before $2000 sees the LEA.
    ops.disassemble = [](uint32_t addr, DapInstruction& out) {
        uint32_t len = 2;
        out.text = "NOP";
        if (addr == 0x2000) {
            len = 6;
            out.text = "LEA $15060,A5";
        } else if (addr == 0x2002) {
            len = 4;
            out.text = "ORI.B #0,D1";
        } else if (addr == 0x2004) {
            out.text = "ADD.W #8,-(A0)";
        } else if (addr == 0x2006) {
            len = 6;
            out.text = "MOVE.W #1,26(A5)";
        }
        out.bytes = "0000";
        out.next = addr + len;
        return true;
    };
    const json r = ResponseOf(
        Send("disassemble",
             {{"memoryReference", "0x200C"}, {"instructionOffset", -2}, {"instructionCount", 3}}));
    const json& list = r["body"]["instructions"];
    ASSERT_EQ(list.size(), 3u);
    EXPECT_EQ(list[0]["address"], "0x00002000");
    EXPECT_EQ(list[0]["instruction"], "LEA $15060,A5");
    EXPECT_EQ(list[1]["address"], "0x00002006");
    EXPECT_EQ(list[2]["address"], "0x0000200C");
}

} // namespace
