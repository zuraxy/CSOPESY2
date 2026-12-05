#pragma once

#include "memory.hpp"
#include "program.hpp"

#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <queue>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace csopesy {

using Time = std::chrono::system_clock::time_point;

enum class Algorithm { fcfs, rr };
enum class State { ready, running, sleeping, finished, terminated };

constexpr std::size_t minMemory = 64;
constexpr std::size_t maxMemory = 65536;
// config.txt may go below 64 bytes (the quiz uses 8-byte processes and frames).
constexpr std::size_t minConfigMemory = 2;
// The first 64 bytes of a process (all of it if smaller), 2 bytes per variable.
constexpr std::size_t symbolTableSize = 64;

// A power of two within [64, 65536]: the sizes screen -s and screen -c accept.
bool isValidMemorySize(std::uint64_t bytes);

struct Config {
    std::size_t cores = 4;
    Algorithm algorithm = Algorithm::rr;
    Tick quantum = 5;
    Tick batchFrequency = 1;
    Tick minInstructions = 1000;
    Tick maxInstructions = 2000;
    Tick executionDelay = 0;
    std::size_t maxOverallMemory = 65536;
    std::size_t frameSize = 256;
    std::size_t minProcessMemory = 256;
    std::size_t maxProcessMemory = 256;
    std::filesystem::path backingStore = "csopesy-backing-store.txt";
};

Config readConfig(const std::filesystem::path& file, std::ostream& warnings);

struct LogEntry {
    Time time;
    std::size_t core;
    std::string message;
};

struct Violation {
    Time time;
    std::uint64_t address;
};

struct ProcessSummary {
    ProcessId id;
    std::string name;
    Time created;
    State state;
    std::optional<std::size_t> core;
    Tick completed;
    Tick total;
    std::size_t memory;
    bool userDefined;
    std::optional<Violation> violation;
};

struct ProcessScreen {
    ProcessSummary process;
    std::vector<LogEntry> logs;
};

struct Utilization {
    std::size_t cores;
    std::size_t used;
    std::vector<ProcessSummary> running;
    std::vector<ProcessSummary> finished;
};

struct ProcessMemory {
    std::string name;
    std::size_t resident;
    std::size_t allocated;
};

struct MemoryReport {
    std::size_t cores;
    std::size_t usedCores;
    MemoryStats memory;
    std::uint64_t idleTicks;
    std::uint64_t activeTicks;
    std::uint64_t totalTicks;
    std::size_t onCpu;
    std::size_t waiting;
    std::size_t finished;
    std::size_t terminated;
    // Processes that are on a CPU or still hold frames.
    std::vector<ProcessMemory> processes;
};

// The caller serializes access when the scheduler is shared with the console.
class Scheduler {
public:
    explicit Scheduler(Config config, std::uint32_t seed = std::random_device{}());
    ~Scheduler();

    // Random instructions. Without a size, one is rolled from min/max-mem-per-proc.
    ProcessId create(std::string name, std::optional<std::size_t> memory = std::nullopt);
    // User-defined instructions. Without a size, the memory is fitted to the addresses used.
    ProcessId create(std::string name, Program program,
                     std::optional<std::size_t> memory = std::nullopt);
    std::optional<ProcessId> find(const std::string& name) const;
    std::optional<ProcessId> findLive(const std::string& name) const;
    ProcessScreen screen(ProcessId id) const;
    Utilization utilization() const;
    MemoryReport memoryReport() const;

    void startBatch();
    // Returns whether generation was running.
    bool stopBatch();
    // Whether a process can still make progress (a stopped batch is then run without pauses).
    bool hasDrainableWork() const;
    void step();

private:
    struct Process;
    struct Core {
        std::optional<ProcessId> process;
        Tick usedTicks = 0;
        // Waiting on a page fault that could not be served in the last tick.
        bool stalled = false;
    };
    enum class Outcome { completed, stalled, violated };
    using Wakeup = std::pair<Tick, ProcessId>;

    ProcessId add(std::string name, std::optional<Program> program, std::size_t memory,
                  bool fitted = false);
    std::size_t rollMemory();
    std::size_t fitMemory(const Program& program) const;
    void enqueue(Process& process);
    void retire(Process& process, State state);
    void dispatch();
    void runCores();
    void execute(Core& core);
    Outcome perform(Process& process);
    std::size_t symbolPages(const ProcessSummary& process) const;
    // Makes every page of the symbol table resident; false if a frame could not be had.
    bool requireSymbols(const ProcessSummary& process);
    void generateArrival();

    Config config_;
    std::mt19937 random_;
    MemoryManager memory_;
    Tick tick_ = 0;
    Tick batchNumber_ = 0;
    std::uint64_t activeTicks_ = 0;
    std::optional<Tick> nextArrival_;
    std::vector<Core> cores_;
    std::vector<Process> processes_;
    std::unordered_map<std::string, ProcessId> names_;
    std::deque<ProcessId> ready_;
    std::priority_queue<Wakeup, std::vector<Wakeup>, std::greater<Wakeup>> sleeping_;
};

} // namespace csopesy
