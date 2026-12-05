#include "scheduler.hpp"

#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace csopesy;

namespace {

void expect(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

Config config(Algorithm algorithm, std::size_t cores = 1, Tick quantum = 2) {
    Config result;
    result.algorithm = algorithm;
    result.cores = cores;
    result.quantum = quantum;
    result.backingStore = "test-backing-store.txt";
    return result;
}

// The settings of a mockup quiz item.
Config quiz(std::size_t cores, Algorithm algorithm, Tick quantum, Tick instructions, Tick delay,
            std::size_t memory, std::size_t frame, std::size_t perProcess) {
    Config result = config(algorithm, cores, quantum);
    result.minInstructions = result.maxInstructions = instructions;
    result.executionDelay = delay;
    result.maxOverallMemory = memory;
    result.frameSize = frame;
    result.minProcessMemory = result.maxProcessMemory = perProcess;
    return result;
}

Instruction print(std::string text = "test") {
    return {Print{{{std::move(text), false}}}};
}

Instruction printVariable(std::string text, std::string variable) {
    return {Print{{{std::move(text), false}, {std::move(variable), true}}}};
}

std::vector<std::string> messages(const Scheduler& scheduler, ProcessId id) {
    std::vector<std::string> result;
    for (const auto& entry : scheduler.screen(id).logs) {
        result.push_back(entry.message);
    }
    return result;
}

void runUntilDone(Scheduler& scheduler, const std::string& name, int limit = 1000) {
    for (int i = 0; i < limit && scheduler.findLive(name); ++i) {
        scheduler.step();
    }
    expect(!scheduler.findLive(name), name + " did not finish");
}

void checkOrder(Algorithm algorithm, const std::string& expected) {
    Scheduler scheduler(config(algorithm), 1);
    const auto a = scheduler.create("A", Program(3, print()));
    const auto b = scheduler.create("B", Program(2, print()));
    Tick aProgress = 0;
    std::string actual;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        scheduler.step();
        const auto progress = scheduler.screen(a).process.completed;
        actual += progress > aProgress ? 'A' : 'B';
        aProgress = progress;
    }
    expect(actual == expected, "Unexpected schedule: " + actual);
    expect(scheduler.screen(b).process.completed == 2, "B did not finish");
    expect(scheduler.utilization().finished.size() == 2, "Missing completed processes");
}

void checkMulticore() {
    Scheduler scheduler(config(Algorithm::rr, 128, 1), 1);
    for (int i = 0; i < 129; ++i) {
        scheduler.create("job" + std::to_string(i), Program(2, print()));
    }
    scheduler.step();
    const auto report = scheduler.utilization();
    expect(report.used == 128 && report.running.size() == 128, "Cores not fully assigned");
    for (std::size_t core = 0; core < 128; ++core) {
        const auto screen = scheduler.screen(report.running[core].id);
        expect(screen.logs.size() == 1 && screen.logs[0].core == core,
               "Process did not run once on its assigned core");
    }
    expect(scheduler.screen(128).process.state == State::ready, "Overflow process not queued");
    scheduler.step();
    expect(scheduler.screen(128).process.completed == 1, "RR did not dispatch queued process");
}

void checkSleep() {
    Scheduler scheduler(config(Algorithm::fcfs), 1);
    const auto a = scheduler.create("A", Program{{Sleep{2}}, print()});
    const auto b = scheduler.create("B", Program(2, print()));
    scheduler.step();
    expect(scheduler.screen(a).process.state == State::sleeping, "SLEEP did not block");
    const auto report = scheduler.utilization();
    expect(report.used == 1 && report.running.front().id == b
               && report.running.front().completed == 0,
           "SLEEP did not free its core for B without executing twice in one tick");
    scheduler.step();
    scheduler.step();
    expect(scheduler.screen(a).process.state == State::sleeping, "A woke too soon");
    scheduler.step();
    expect(!scheduler.findLive("A") && scheduler.screen(a).logs.size() == 1,
           "A did not wake, finish, and retain its log");
}

void checkDelay() {
    auto settings = config(Algorithm::rr, 1, 2);
    settings.executionDelay = 3;  // one instruction every 3 ticks: 2 busy-wait ticks in between
    Scheduler scheduler(settings, 1);
    const auto a = scheduler.create("A", Program(2, print()));
    const auto b = scheduler.create("B", Program{print()});
    scheduler.step();
    scheduler.step();
    expect(scheduler.screen(a).process.completed == 1 && scheduler.utilization().used == 1,
           "Busy wait executed an instruction or released the core");
    scheduler.step();
    expect(scheduler.screen(b).process.completed == 1, "Busy wait did not count toward quantum");
    scheduler.step();
    expect(scheduler.screen(a).process.completed == 1, "Busy wait reset during preemption");
    scheduler.step();
    expect(scheduler.screen(a).process.completed == 2, "A did not resume after delay");
}

void checkInstructions() {
    Scheduler scheduler(config(Algorithm::rr, 1, 1), 1);
    const auto id = scheduler.create("loops", parseProgram(
        "DECLARE x 65530; FOR([FOR([ADD x x 4; PRINT(\"x=\" + x)], 2)], 2); "
        "SUBTRACT y undeclared 1; PRINT(\\\"y=\\\" + y)"));
    runUntilDone(scheduler, "loops");
    expect(messages(scheduler, id)
               == std::vector<std::string>{"x=65534", "x=65535", "x=65535", "x=65535", "y=0"},
           "Loop, variable or clamping behavior incorrect");
}

void checkGenerated() {
    auto settings = config(Algorithm::rr, 16);
    settings.minInstructions = 1;
    settings.maxInstructions = 64;
    settings.maxOverallMemory = 4096;  // every roll fits; a bigger process could never run
    settings.frameSize = 64;
    settings.minProcessMemory = 64;
    settings.maxProcessMemory = 4096;
    Scheduler scheduler(settings, 1);
    for (int i = 0; i < 128; ++i) {
        const auto process = scheduler.screen(scheduler.create("g" + std::to_string(i))).process;
        expect(process.total >= 1 && process.total <= 64, "Length outside the configured range");
        expect(isValidMemorySize(process.memory) && process.memory <= 4096, "Bad memory roll");
    }
    for (int i = 0; i < 100000 && scheduler.utilization().finished.size() < 128; ++i) {
        scheduler.step();
    }
    const auto report = scheduler.utilization();
    expect(report.finished.size() == 128, "Generated processes did not finish");
    for (const auto& process : report.finished) {
        expect(process.state == State::finished && process.completed == process.total,
               "A generated process failed");
    }
    expect(scheduler.memoryReport().memory.usedFrames == 0, "Frames leaked");
}

void checkBatch() {
    auto settings = config(Algorithm::rr);
    settings.batchFrequency = 2;
    settings.minInstructions = settings.maxInstructions = 1;
    Scheduler scheduler(settings, 1);
    scheduler.startBatch();
    scheduler.step();
    scheduler.startBatch();
    expect(!scheduler.findLive("p01"), "Batch generated before its scheduled tick");
    scheduler.step();
    const auto id = scheduler.findLive("p01");
    expect(id && scheduler.screen(*id).process.state == State::ready,
           "Batch arrival did not enter ready queue at end of tick");
    expect(scheduler.stopBatch() && scheduler.hasDrainableWork(),
           "Stopping generation should leave queued work available to drain");
    expect(!scheduler.stopBatch(), "Repeated stop reported that generation was still active");
    for (int i = 0; i < 20; ++i) {
        scheduler.step();
    }
    expect(scheduler.screen(*id).process.state == State::finished && !scheduler.findLive("p02"),
           "Batch stop did not preserve existing work or prevent new arrivals");
    expect(!scheduler.hasDrainableWork(), "A finished process kept the drain active");
}

void checkParser() {
    const auto rejected = [](const std::string& text) {
        try {
            parseProgram(text);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    expect(rejected(""), "Empty program accepted");
    expect(rejected("DANCE a"), "Unknown instruction accepted");
    expect(rejected("WRITE zz 1"), "Bad address accepted");
    std::string many;
    for (int i = 0; i < 50; ++i) {
        many += "DECLARE a 1;";
    }
    expect(parseProgram(many).size() == 50, "50 instructions rejected");
    expect(rejected(many + "DECLARE a 1"), "51 instructions accepted");
    expect(parseProgram("PRINT(\"a;b\")").size() == 1, "Semicolon in a string split it");
}

void checkMemoryAccess() {
    Scheduler scheduler(config(Algorithm::fcfs), 1);
    const auto good = scheduler.create("good", parseProgram(
        "READ a 0x1000; WRITE 0x2000 42; READ b 0x2000; WRITE 0x20FF 513; READ c 0x20FF; "
        "PRINT(\"\" + a + \" \" + b + \" \" + c)"), 16384);
    runUntilDone(scheduler, "good");
    expect(messages(scheduler, good) == std::vector<std::string>{"0 42 513"},
           "READ/WRITE incorrect, including a word straddling two pages");

    const auto bad = scheduler.create("bad", parseProgram("PRINT(\"a\"); WRITE 0x500 1; PRINT(\"b\")"),
                                      256);
    runUntilDone(scheduler, "bad");
    const auto screen = scheduler.screen(bad);
    expect(screen.process.state == State::terminated && screen.process.violation
               && screen.process.violation->address == 0x500 && screen.logs.size() == 1,
           "Access violation did not shut the process down");
    expect(scheduler.memoryReport().memory.usedFrames == 0, "Frames kept after shutdown");

    std::string declarations;
    for (int i = 0; i < 33; ++i) {
        declarations += "DECLARE v" + std::to_string(i) + " 7;";
    }
    const auto full = scheduler.create("full",
        parseProgram(declarations + "PRINT(\"\" + v31 + \" \" + v32)"));
    runUntilDone(scheduler, "full");
    expect(messages(scheduler, full) == std::vector<std::string>{"7 0"},
           "Symbol table is not limited to 32 variables");
}

void checkConfig() {
    std::ostringstream warnings;
    {
        std::ofstream file("test-config.txt");
        file << "num-cpu 2\nscheduler \"fcfs\"\nquantum-cycles 0\nbatch-process-freq 1\n"
                "min-ins 4000\nmax-ins 4000\ndelays-per-exec 0\nmax-overall-mem 512\n"
                "mem-per-frame 256\nmin-mem-per-proc 512\nmax-mem-per-proc 512\n";
    }
    const auto result = readConfig("test-config.txt", warnings);
    expect(result.quantum == 1 && result.frameSize == 256 && result.maxOverallMemory == 512,
           "Config not read correctly");
}

// Mockup Q3: only one process fits, yet both progress and pages move constantly.
void checkQuizThrashing() {
    Scheduler scheduler(quiz(2, Algorithm::fcfs, 1, 4000, 0, 512, 256, 512), 7);
    const auto a = scheduler.create("p1", 512);
    const auto b = scheduler.create("p2", 512);
    for (int i = 0; i < 1000; ++i) {
        scheduler.step();
    }
    const auto first = scheduler.screen(a).process.completed;
    const auto second = scheduler.screen(b).process.completed;
    const auto report = scheduler.memoryReport();
    expect(first > 100 && second > 100, "Both processes must progress");
    expect(report.memory.pagedIn > 200 && report.memory.pagedOut > 200, "Expected heavy paging");
    std::cout << "Q3: progress " << first << " / " << second << ", paged in "
              << report.memory.pagedIn << ", out " << report.memory.pagedOut << '\n';
}

// Mockup Q4: one frame for 16 CPUs.
void checkQuizOneFrame() {
    Scheduler scheduler(quiz(16, Algorithm::rr, 5, 1500, 1, 32768, 32768, 32768), 7);
    scheduler.startBatch();
    for (int i = 0; i < 1000; ++i) {
        scheduler.step();
    }
    const auto report = scheduler.memoryReport();
    const auto utilization = scheduler.utilization();
    expect(utilization.running.size() == 16 && utilization.used == 1,
           "Only one CPU should be able to work");
    expect(report.memory.usedFrames == 1 && report.memory.totalFrames == 1, "Memory not full");
    expect(report.activeTicks + report.idleTicks == report.totalTicks, "Tick accounting");
    std::cout << "Q4: cores used " << utilization.used << "/16, active ticks "
              << report.activeTicks << " of " << report.totalTicks << '\n';
}

// Mockup Q5: one 256-byte frame, and the memory size is left out of screen -c.
void checkQuizFaultyProcess() {
    Scheduler scheduler(quiz(1, Algorithm::rr, 10, 1000, 0, 256, 256, 256), 7);
    const auto id = scheduler.create("faulty_process", parseProgram(
        "DECLARE varA 10; DECLARE varB 5; ADD varA varA varB; WRITE 0x500 varA; "
        "READ varC 0x500; PRINT(\\\"Variable A: \\\" + varA); PRINT(\\\"Result: \\\" + varC)"));
    runUntilDone(scheduler, "faulty_process");
    expect(scheduler.screen(id).process.memory == 2048, "Memory was not fitted to the script");
    expect(messages(scheduler, id) == std::vector<std::string>{"Variable A: 15", "Result: 15"},
           "Q5 printed the wrong values");
    expect(scheduler.memoryReport().memory.pagedOut >= 2, "Q5 should have swapped pages");
}

// Mockup Q6: stress test.
void checkQuizStress() {
    Scheduler scheduler(quiz(32, Algorithm::fcfs, 5, 100, 0, 4096, 64, 512), 7);
    scheduler.startBatch();
    std::uint64_t paged = 0;
    std::size_t finished = 0;
    for (int sample = 0; sample < 10; ++sample) {
        for (int i = 0; i < 400; ++i) {
            scheduler.step();
        }
        const auto report = scheduler.memoryReport();
        expect(report.memory.pagedOut > paged && report.finished > finished,
               "Stress test stopped paging or finishing");
        expect(report.memory.usedFrames * 10 >= report.memory.totalFrames * 8,
               "Memory should stay nearly full");
        paged = report.memory.pagedOut;
        finished = report.finished;
    }
    std::cout << "Q6: finished " << finished << ", paged out " << paged << ", used frames "
              << scheduler.memoryReport().memory.usedFrames << "/64\n";
}

// 8-byte frames: the 64-byte symbol table spans 8 pages, all needed for each instruction.
void checkSmallFrames() {
    Scheduler scheduler(quiz(1, Algorithm::rr, 10, 10, 0, 64, 8, 64), 7);
    const auto id = scheduler.create("small", parseProgram(
        "DECLARE a 1; DECLARE b 2; DECLARE c 3; DECLARE d 4; DECLARE e 5; ADD f e d; "
        "WRITE 0x30 f; READ g 0x30; PRINT(\"\" + a + b + c + g)"), 64);
    runUntilDone(scheduler, "small");
    expect(messages(scheduler, id) == std::vector<std::string>{"1239"},
           "Variables spread over several pages were wrong");
}

// Quiz item 4: 8-byte processes in 32-byte frames, accepted as written.
void checkQuiz2SmallProcesses() {
    std::ostringstream warnings;
    {
        std::ofstream file("test-config.txt");
        file << "num-cpu 4\nscheduler \"rr\"\nquantum-cycles 4\nbatch-process-freq 1\n"
                "min-ins 1000\nmax-ins 2000\ndelay-per-exec 0\nmax-overall-mem 32768\n"
                "mem-per-frame 32\nmin-mem-per-proc 8\nmax-mem-per-proc 8\n";
    }
    auto settings = readConfig("test-config.txt", warnings);
    expect(warnings.str().empty() && settings.frameSize == 32 && settings.minProcessMemory == 8,
           "Small memory settings were not accepted as written");
    settings.backingStore = "test-backing-store.txt";
    Scheduler scheduler(settings, 7);
    scheduler.startBatch();
    std::size_t used = 0;
    for (int sample = 0; sample < 5; ++sample) {
        for (int i = 0; i < 200; ++i) {
            scheduler.step();
        }
        expect(scheduler.utilization().used == 4, "All 4 CPUs should be busy");
        const auto frames = scheduler.memoryReport().memory.usedFrames;
        expect(frames > used, "Used memory should grow as processes are brought in");
        used = frames;
    }
}

// Quiz item 5: only one 1024-byte process fits, so executing instructions keeps paging.
void checkQuiz2OneProcessFits() {
    Scheduler scheduler(quiz(8, Algorithm::rr, 1, 1000, 0, 1024, 256, 1024), 7);
    scheduler.startBatch();
    for (int i = 0; i < 2000; ++i) {
        scheduler.step();
    }
    const auto report = scheduler.memoryReport();
    expect(report.activeTicks > 0 && report.memory.pagedIn >= report.activeTicks,
           "Every executed instruction should page something in");
    std::cout << "Q2-5: paged in " << report.memory.pagedIn << " for " << report.activeTicks
              << " instructions\n";
}

// Quiz item 6: one CPU, a process every 60 ticks, delay 1: busy and idle stretches.
void checkQuiz2Idle() {
    auto settings = quiz(1, Algorithm::rr, 10, 30, 1, 4096, 64, 512);
    settings.maxInstructions = 45;
    settings.batchFrequency = 60;
    Scheduler scheduler(settings, 7);
    scheduler.startBatch();
    int busy = 0;
    int idle = 0;
    for (int i = 0; i < 3000; ++i) {
        scheduler.step();
        ++(scheduler.utilization().used != 0 ? busy : idle);
    }
    expect(busy > 1000 && idle > 500, "Expected both busy and idle stretches");
    std::cout << "Q2-6: busy " << busy << " ticks, idle " << idle << " ticks\n";
}

// Quiz item 7: 16 CPUs, long processes of 2 to 8 pages: utilization stays above 50%.
void checkQuiz2Busy() {
    auto settings = quiz(16, Algorithm::rr, 5, 5000, 4, 4096, 64, 128);
    settings.maxProcessMemory = 512;
    Scheduler scheduler(settings, 7);
    scheduler.startBatch();
    for (int i = 0; i < 2000; ++i) {
        scheduler.step();
        expect(i < 20 || scheduler.utilization().used > 8, "Utilization fell to 50% or below");
    }
    const auto report = scheduler.memoryReport();
    expect(report.memory.pagedIn > 0 && report.memory.pagedOut > 0, "Expected paging");
}

// Quiz item 8: 32768-byte processes cannot fit in 16384 bytes, so nothing ever runs.
void checkQuiz2Deadlock() {
    Scheduler scheduler(quiz(8, Algorithm::rr, 4, 10000, 0, 16384, 8, 32768), 7);
    scheduler.startBatch();
    for (int i = 0; i < 1000; ++i) {
        scheduler.step();
        expect(scheduler.utilization().used == 0, "A CPU did work");
    }
    const auto report = scheduler.memoryReport();
    expect(report.activeTicks == 0 && report.onCpu == 8, "Processes should be stuck on the CPUs");
    expect(report.memory.pagedIn > 1000 && report.memory.pagedOut > 0,
           "Stuck processes should keep paging");
    expect(!scheduler.hasDrainableWork(), "Stuck processes cannot drain");
}

} // namespace

int main() {
    try {
        checkOrder(Algorithm::fcfs, "AAABB");
        checkOrder(Algorithm::rr, "AABBA");
        checkMulticore();
        checkSleep();
        checkDelay();
        checkInstructions();
        checkGenerated();
        checkBatch();
        checkParser();
        checkMemoryAccess();
        checkConfig();
        checkQuizThrashing();
        checkQuizOneFrame();
        checkQuizFaultyProcess();
        checkQuizStress();
        checkSmallFrames();
        checkQuiz2SmallProcesses();
        checkQuiz2OneProcessFits();
        checkQuiz2Idle();
        checkQuiz2Busy();
        checkQuiz2Deadlock();
        std::cout << "All scheduler checks passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
