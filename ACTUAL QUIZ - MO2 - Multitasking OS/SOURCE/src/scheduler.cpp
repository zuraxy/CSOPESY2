#include "scheduler.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <limits>
#include <ostream>
#include <sstream>
#include <stdexcept>

namespace csopesy {
namespace {

constexpr Tick maxSetting = Tick{1} << 32;

Tick number(const std::string& value, const std::string& key, Tick low, Tick high,
            std::ostream& warnings) {
    Tick result = 0;
    const bool negative = !value.empty() && value.front() == '-';
    const bool signedValue = negative || (!value.empty() && value.front() == '+');
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data() + signedValue, end, result);
    const bool overflow = parsed.ec == std::errc::result_out_of_range;
    if (parsed.ptr != end || (parsed.ec != std::errc{} && !overflow)) {
        throw std::runtime_error("Invalid integer for " + key + ".");
    }
    if ((negative && (overflow || result != 0)) || result < low || result > high || overflow) {
        const Tick bound = negative || (!overflow && result < low) ? low : high;
        warnings << "Warning: " << key << " is out of range. Using " << bound << ".\n";
        return bound;
    }
    return result;
}

std::size_t powerOfTwoAtMost(std::size_t value) {
    std::size_t result = 1;
    while (result * 2 <= value) {
        result *= 2;
    }
    return result;
}

bool isPowerOfTwoWithin(std::uint64_t bytes, std::uint64_t low) {
    return bytes >= low && bytes <= maxMemory && (bytes & (bytes - 1)) == 0;
}

struct LoopFrame {
    const For* loop;
    std::size_t next = 0;
    std::uint32_t iteration = 0;
};

// Progress of the instruction being executed. It survives page faults and preemption,
// so values already fetched are not lost when a second page has to be brought in.
struct InFlight {
    enum class Stage { fetch, data, store };
    const Instruction* instruction = nullptr;
    Stage stage = Stage::fetch;
    std::size_t byte = 0;
    std::uint16_t value = 0;
};

struct Execution {
    Execution(std::optional<Program> program, std::uint32_t seed)
        : program(std::move(program)), random(seed) {}

    const Instruction& nextInstruction(Tick remaining, const std::string& name,
                                       std::size_t memory) {
        for (;;) {
            advanceLoops();
            const Instruction* instruction;
            if (!loops.empty()) {
                LoopFrame& frame = loops.back();
                instruction = &frame.loop->body[frame.next++];
            } else if (program) {
                instruction = &(*program)[nextRoot++];
            } else {
                Tick budget = remaining;
                generated = generateInstruction(random, name, memory, budget);
                instruction = &*generated;
            }
            const auto* loop = std::get_if<For>(&instruction->operation);
            if (!loop) {
                return *instruction;
            }
            if (loop->repeats != 0 && countInstructions(loop->body) != 0) {
                loops.push_back({loop});
            }
        }
    }

    void advanceLoops() {
        while (!loops.empty()) {
            LoopFrame& frame = loops.back();
            if (frame.next < frame.loop->body.size()) {
                return;
            }
            if (++frame.iteration < frame.loop->repeats) {
                frame.next = 0;
                return;
            }
            loops.pop_back();
        }
    }

    std::optional<Program> program;
    std::size_t nextRoot = 0;
    std::minstd_rand random;
    std::optional<Instruction> generated;
    std::vector<LoopFrame> loops;
    InFlight current;
    // Variable name -> byte offset in the symbol table segment. Values live in paged memory.
    std::unordered_map<std::string, std::size_t> symbols;
    Tick delayLeft = 0;
    Tick lastProgress = 0;
    // Next page an oversized process tries to bring in.
    std::size_t oversizedPage = 0;
};

// The symbol table segment (the first 64 bytes of the process) must be resident.
class Symbols {
public:
    Symbols(MemoryManager& memory, ProcessId id, Execution& execution, std::size_t capacity)
        : memory_(memory), id_(id), execution_(execution), capacity_(capacity) {}

    // Declares the variable with 0 on first use. Empty when all slots are taken
    // (32, or fewer in a process smaller than 64 bytes).
    std::optional<std::size_t> declare(const std::string& name) {
        const auto found = execution_.symbols.find(name);
        if (found != execution_.symbols.end()) {
            return found->second;
        }
        if (execution_.symbols.size() == capacity_) {
            return std::nullopt;
        }
        const std::size_t offset = execution_.symbols.size() * 2;
        execution_.symbols.emplace(name, offset);
        store(offset, 0);
        return offset;
    }

    std::uint16_t value(const std::string& name) const {
        const auto found = execution_.symbols.find(name);
        if (found == execution_.symbols.end()) {
            return 0;
        }
        return static_cast<std::uint16_t>(memory_.read(id_, found->second)
                                          | (memory_.read(id_, found->second + 1) << 8));
    }

    std::uint16_t evaluate(const Operand& operand) {
        if (const auto* literal = std::get_if<std::uint16_t>(&operand)) {
            return *literal;
        }
        const auto& name = std::get<std::string>(operand);
        declare(name);
        return value(name);
    }

    void store(std::size_t offset, int result) {
        const auto clamped = static_cast<unsigned>(
            std::clamp(result, 0, static_cast<int>(std::numeric_limits<std::uint16_t>::max())));
        memory_.write(id_, offset, static_cast<std::uint8_t>(clamped & 0xFF));
        memory_.write(id_, offset + 1, static_cast<std::uint8_t>(clamped >> 8));
    }

private:
    MemoryManager& memory_;
    ProcessId id_;
    Execution& execution_;
    std::size_t capacity_;
};

} // namespace

bool isValidMemorySize(std::uint64_t bytes) {
    return isPowerOfTwoWithin(bytes, minMemory);
}

Config readConfig(const std::filesystem::path& file, std::ostream& warnings) {
    std::ifstream input(file);
    if (!input) {
        throw std::runtime_error("Could not open " + file.string() + ".");
    }

    std::unordered_map<std::string, std::string> values;
    std::string line;
    bool first = true;
    while (std::getline(input, line)) {
        if (first && line.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            line.erase(0, 3);
        }
        first = false;
        std::istringstream row(line);
        std::string key, value, extra;
        if (!(row >> key)) {
            continue;
        }
        if (key == "delays-per-exec") {
            key = "delay-per-exec";
        }
        if (!(row >> value) || row >> extra || !values.emplace(key, value).second) {
            throw std::runtime_error("Expected one value for " + key + ".");
        }
    }
    if (input.bad()) {
        throw std::runtime_error("Could not read " + file.string() + ".");
    }

    const auto take = [&values](const std::string& key) {
        auto entry = values.extract(key);
        if (entry.empty()) {
            throw std::runtime_error("Missing " + key + " in config.txt.");
        }
        auto value = std::move(entry.mapped());
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            return value.substr(1, value.size() - 2);
        }
        return value;
    };
    const auto setting = [&take, &warnings](const std::string& key, Tick low, Tick high) {
        return number(take(key), key, low, high, warnings);
    };
    const auto memorySetting = [&setting, &warnings](const std::string& key) {
        const auto value = static_cast<std::size_t>(setting(key, minConfigMemory, maxMemory));
        const std::size_t rounded = powerOfTwoAtMost(value);
        if (rounded != value) {
            warnings << "Warning: " << key << " is not a power of 2. Using " << rounded << ".\n";
        }
        return rounded;
    };

    Config config;
    config.cores = static_cast<std::size_t>(setting("num-cpu", 1, 128));
    auto scheduler = take("scheduler");
    std::transform(scheduler.begin(), scheduler.end(), scheduler.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (scheduler == "fcfs") {
        config.algorithm = Algorithm::fcfs;
    } else if (scheduler == "rr") {
        config.algorithm = Algorithm::rr;
    } else {
        throw std::runtime_error("scheduler must be fcfs or rr.");
    }
    config.quantum = setting("quantum-cycles", 1, maxSetting);
    config.batchFrequency = setting("batch-process-freq", 1, maxSetting);
    config.minInstructions = setting("min-ins", 1, maxSetting);
    config.maxInstructions = setting("max-ins", 1, maxSetting);
    config.executionDelay = setting("delay-per-exec", 0, maxSetting);
    config.maxOverallMemory = memorySetting("max-overall-mem");
    config.frameSize = memorySetting("mem-per-frame");
    config.minProcessMemory = memorySetting("min-mem-per-proc");
    config.maxProcessMemory = memorySetting("max-mem-per-proc");
    if (config.minInstructions > config.maxInstructions) {
        throw std::runtime_error("min-ins must be less than or equal to max-ins.");
    }
    if (config.minProcessMemory > config.maxProcessMemory) {
        throw std::runtime_error("min-mem-per-proc must be less than or equal to max-mem-per-proc.");
    }
    if (config.frameSize > config.maxOverallMemory) {
        warnings << "Warning: mem-per-frame exceeds max-overall-mem. Using "
                 << config.maxOverallMemory << ".\n";
        config.frameSize = config.maxOverallMemory;
    }
    if (!values.empty()) {
        throw std::runtime_error("Unknown setting " + values.begin()->first + ".");
    }
    return config;
}

struct Scheduler::Process {
    ProcessSummary summary;
    std::unique_ptr<Execution> execution;
    std::vector<LogEntry> logs;
    // Bigger than all of physical memory, so it can never be brought in.
    bool oversized = false;
};

Scheduler::Scheduler(Config config, std::uint32_t seed)
    : config_(config),
      random_(seed),
      memory_(config.maxOverallMemory, config.frameSize, config.backingStore),
      cores_(config.cores) {}

Scheduler::~Scheduler() = default;

std::size_t Scheduler::rollMemory() {
    std::vector<std::size_t> sizes;
    for (std::size_t size = config_.minProcessMemory; size <= config_.maxProcessMemory; size *= 2) {
        sizes.push_back(size);
    }
    return sizes[std::uniform_int_distribution<std::size_t>(0, sizes.size() - 1)(random_)];
}

std::size_t Scheduler::fitMemory(const Program& program) const {
    std::size_t size = config_.minProcessMemory;
    if (const auto highest = highestAddress(program)) {
        // A uint16 at `highest` also occupies the next byte.
        while (size < maxMemory && *highest + 1 >= size) {
            size *= 2;
        }
    }
    return size;
}

ProcessId Scheduler::create(std::string name, std::optional<std::size_t> memory) {
    return add(std::move(name), std::nullopt, memory ? *memory : rollMemory());
}

ProcessId Scheduler::create(std::string name, Program program, std::optional<std::size_t> memory) {
    const std::size_t size = memory ? *memory : fitMemory(program);
    return add(std::move(name), std::optional<Program>{std::move(program)}, size, !memory);
}

ProcessId Scheduler::add(std::string name, std::optional<Program> program, std::size_t memory,
                         bool fitted) {
    if (names_.find(name) != names_.end()) {
        throw std::invalid_argument("Process " + name + " already exists.");
    }
    if (!isPowerOfTwoWithin(memory, minConfigMemory)) {
        throw std::invalid_argument("invalid memory allocation");
    }
    const ProcessId id = processes_.size();
    const bool userDefined = program.has_value();
    const Tick total = program
        ? countInstructions(*program)
        : std::uniform_int_distribution<Tick>(config_.minInstructions,
                                               config_.maxInstructions)(random_);
    if (total == 0) {
        throw std::invalid_argument("A process must have at least one instruction.");
    }
    auto execution = std::make_unique<Execution>(std::move(program), random_());
    execution->lastProgress = tick_;
    memory_.add(id, name, memory);
    // A "screen -c" process without a size only needs the pages its instructions touch.
    const bool oversized = memory > memory_.totalBytes() && !fitted;
    processes_.push_back({{id, std::move(name), std::chrono::system_clock::now(), State::ready,
                           std::nullopt, 0, total, memory, userDefined, std::nullopt},
                          std::move(execution), {}, oversized});
    names_.emplace(processes_.back().summary.name, id);
    enqueue(processes_.back());
    return id;
}

std::optional<ProcessId> Scheduler::find(const std::string& name) const {
    const auto it = names_.find(name);
    if (it == names_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<ProcessId> Scheduler::findLive(const std::string& name) const {
    const auto id = find(name);
    if (!id) {
        return std::nullopt;
    }
    const State state = processes_[*id].summary.state;
    if (state == State::finished || state == State::terminated) {
        return std::nullopt;
    }
    return id;
}

ProcessScreen Scheduler::screen(ProcessId id) const {
    const auto& process = processes_.at(id);
    return {process.summary, process.logs};
}

Utilization Scheduler::utilization() const {
    Utilization snapshot{cores_.size(), 0, {}, {}};
    for (const auto& core : cores_) {
        if (core.process) {
            snapshot.running.push_back(processes_[*core.process].summary);
            snapshot.used += core.stalled ? 0 : 1;
        }
    }
    for (const auto& process : processes_) {
        const State state = process.summary.state;
        if (state == State::finished || state == State::terminated) {
            snapshot.finished.push_back(process.summary);
        }
    }
    return snapshot;
}

MemoryReport Scheduler::memoryReport() const {
    const std::uint64_t total = tick_ * cores_.size();
    MemoryReport report{cores_.size(), 0, memory_.stats(), total - activeTicks_, activeTicks_,
                        total, 0, 0, 0, 0, {}};
    for (const auto& core : cores_) {
        if (core.process && !core.stalled) {
            ++report.usedCores;
        }
    }
    for (const auto& process : processes_) {
        const auto& summary = process.summary;
        switch (summary.state) {
        case State::running:
            ++report.onCpu;
            break;
        case State::finished:
            ++report.finished;
            continue;
        case State::terminated:
            ++report.terminated;
            continue;
        default:
            ++report.waiting;
        }
        // A process smaller than a frame still fills the frame, but only its own bytes count here.
        const std::size_t resident = std::min(memory_.residentBytes(summary.id), summary.memory);
        if (summary.state == State::running || resident != 0) {
            report.processes.push_back({summary.name, resident, summary.memory});
        }
    }
    return report;
}

void Scheduler::startBatch() {
    if (!nextArrival_) {
        nextArrival_ = tick_ + config_.batchFrequency;
    }
}

bool Scheduler::stopBatch() {
    const bool wasGenerating = nextArrival_.has_value();
    nextArrival_.reset();
    return wasGenerating;
}

bool Scheduler::hasDrainableWork() const {
    if (!sleeping_.empty()) {
        return true;
    }
    const auto canProgress = [this](ProcessId id) { return !processes_[id].oversized; };
    return std::any_of(cores_.begin(), cores_.end(),
                       [&canProgress](const Core& core) {
                           return core.process && canProgress(*core.process);
                       })
        || std::any_of(ready_.begin(), ready_.end(), canProgress);
}

void Scheduler::enqueue(Process& process) {
    process.summary.state = State::ready;
    process.summary.core.reset();
    ready_.push_back(process.summary.id);
}

void Scheduler::retire(Process& process, State state) {
    process.summary.state = state;
    process.summary.core.reset();
    process.execution.reset();
    memory_.remove(process.summary.id);
}

Scheduler::Outcome Scheduler::perform(Process& process) {
    auto& summary = process.summary;
    Execution& execution = *process.execution;
    InFlight& current = execution.current;
    if (!current.instruction) {
        current = {&execution.nextInstruction(summary.total - summary.completed, summary.name,
                                              summary.memory),
                   InFlight::Stage::fetch, 0, 0};
    }
    const auto& operation = current.instruction->operation;
    const auto* read = std::get_if<Read>(&operation);
    const auto* write = std::get_if<Write>(&operation);
    Symbols symbols(memory_, summary.id, execution, std::min(symbolTableSize, summary.memory) / 2);

    if (current.stage == InFlight::Stage::fetch) {
        if (!requireSymbols(summary)) {
            return Outcome::stalled;
        }
        if (read || write) {
            const std::uint64_t address = read ? read->address : write->address;
            if (address >= summary.memory - 1) {
                summary.violation = Violation{std::chrono::system_clock::now(), address};
                return Outcome::violated;
            }
            if (read && !symbols.declare(read->variable)) {
                return Outcome::completed;  // Symbol table full: the declaration is ignored.
            }
            if (write) {
                current.value = symbols.evaluate(write->value);
            }
            current.stage = InFlight::Stage::data;
            execution.lastProgress = tick_;
        } else if (const auto* print = std::get_if<Print>(&operation)) {
            std::string message;
            for (const auto& part : print->parts) {
                message += part.isVariable ? std::to_string(symbols.value(part.text)) : part.text;
            }
            if (print->parts.empty()) {
                message = "Hello world from " + summary.name + "!";
            }
            process.logs.push_back({std::chrono::system_clock::now(), *summary.core,
                                    std::move(message)});
        } else if (const auto* declare = std::get_if<Declare>(&operation)) {
            if (const auto offset = symbols.declare(declare->variable)) {
                symbols.store(*offset, declare->value);
            }
        } else if (const auto* add = std::get_if<Add>(&operation)) {
            const int left = symbols.evaluate(add->left);
            const int right = symbols.evaluate(add->right);
            if (const auto offset = symbols.declare(add->target)) {
                symbols.store(*offset, left + right);
            }
        } else if (const auto* subtract = std::get_if<Subtract>(&operation)) {
            const int left = symbols.evaluate(subtract->left);
            const int right = symbols.evaluate(subtract->right);
            if (const auto offset = symbols.declare(subtract->target)) {
                symbols.store(*offset, left - right);
            }
        }
    }

    if (current.stage == InFlight::Stage::data) {
        const std::size_t address = static_cast<std::size_t>(read ? read->address : write->address);
        for (; current.byte < 2; ++current.byte) {
            const std::size_t target = address + current.byte;
            if (!memory_.require(summary.id, target / memory_.frameBytes())) {
                return Outcome::stalled;
            }
            const unsigned shift = static_cast<unsigned>(current.byte) * 8;
            if (read) {
                current.value = static_cast<std::uint16_t>(
                    current.value | (memory_.read(summary.id, target) << shift));
            } else {
                memory_.write(summary.id, target,
                              static_cast<std::uint8_t>((current.value >> shift) & 0xFF));
            }
            execution.lastProgress = tick_;
        }
        if (read) {
            current.stage = InFlight::Stage::store;
        }
    }

    if (current.stage == InFlight::Stage::store) {
        if (!requireSymbols(summary)) {
            return Outcome::stalled;
        }
        symbols.store(*symbols.declare(read->variable), current.value);
    }
    return Outcome::completed;
}

std::size_t Scheduler::symbolPages(const ProcessSummary& process) const {
    const std::size_t bytes = std::min(symbolTableSize, process.memory);
    return (bytes + memory_.frameBytes() - 1) / memory_.frameBytes();
}

bool Scheduler::requireSymbols(const ProcessSummary& process) {
    for (std::size_t page = 0; page < symbolPages(process); ++page) {
        if (!memory_.require(process.id, page)) {
            return false;
        }
    }
    return true;
}

void Scheduler::execute(Core& core) {
    Process& process = processes_[*core.process];
    auto& summary = process.summary;
    Execution& execution = *process.execution;
    ++core.usedTicks;

    // It can never be brought in whole: it keeps paging its pages in and out, one per tick,
    // but never progresses (deadlock), so its CPU counts as idle. RR still rotates it.
    if (process.oversized) {
        const std::size_t pages = summary.memory / memory_.frameBytes();
        if (memory_.require(summary.id, execution.oversizedPage % pages)) {
            ++execution.oversizedPage;
        }
        core.stalled = true;
        return;
    }

    if (execution.delayLeft != 0) {
        // Busy waiting keeps the CPU, and a running process needs its symbol table.
        core.stalled = !requireSymbols(summary);
        if (!core.stalled) {
            --execution.delayLeft;
            execution.lastProgress = tick_;
            ++activeTicks_;
        }
        return;
    }

    const Outcome outcome = perform(process);
    core.stalled = outcome == Outcome::stalled;
    if (core.stalled) {
        return;
    }
    ++activeTicks_;
    execution.lastProgress = tick_;
    if (outcome == Outcome::violated) {
        retire(process, State::terminated);
        core = {};
        return;
    }

    const auto* sleep = std::get_if<Sleep>(&execution.current.instruction->operation);
    const std::optional<Tick> sleepTicks =
        sleep ? std::optional<Tick>{sleep->ticks} : std::nullopt;
    execution.current = {};
    ++summary.completed;
    // delay-per-exec X: one instruction every X ticks (0 and 1 both mean every tick).
    execution.delayLeft = config_.executionDelay > 1 ? config_.executionDelay - 1 : 0;
    if (sleepTicks) {
        summary.state = State::sleeping;
        summary.core.reset();
        sleeping_.emplace(tick_ + *sleepTicks + 1, summary.id);
        core = {};
    } else if (summary.completed == summary.total) {
        retire(process, State::finished);
        core = {};
    }
}

void Scheduler::runCores() {
    memory_.beginTick();
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < cores_.size(); ++i) {
        if (!cores_[i].process) {
            continue;
        }
        order.push_back(i);
        const ProcessId id = *cores_[i].process;
        if (processes_[id].execution->delayLeft != 0) {
            for (std::size_t page = 0; page < symbolPages(processes_[id].summary); ++page) {
                memory_.pinIfResident(id, page);
            }
        }
    }
    // The process that has waited longest for progress gets first claim on frames,
    // so no CPU starves when memory is smaller than the combined working sets.
    std::stable_sort(order.begin(), order.end(), [this](std::size_t a, std::size_t b) {
        return processes_[*cores_[a].process].execution->lastProgress
             < processes_[*cores_[b].process].execution->lastProgress;
    });
    for (const std::size_t i : order) {
        execute(cores_[i]);
    }
}

void Scheduler::generateArrival() {
    std::string name;
    do {
        const auto number = std::to_string(++batchNumber_);
        name = (batchNumber_ < 10 ? "p0" : "p") + number;
    } while (names_.find(name) != names_.end());
    create(std::move(name));
    *nextArrival_ += config_.batchFrequency;
}

void Scheduler::dispatch() {
    for (std::size_t i = 0; i < cores_.size() && !ready_.empty(); ++i) {
        auto& core = cores_[i];
        if (!core.process) {
            core = {ready_.front(), 0, false};
            ready_.pop_front();
            auto& summary = processes_[*core.process].summary;
            summary.state = State::running;
            summary.core = i;
        }
    }
}

void Scheduler::step() {
    ++tick_;
    while (!sleeping_.empty() && sleeping_.top().first <= tick_) {
        auto& process = processes_[sleeping_.top().second];
        sleeping_.pop();
        if (process.summary.completed == process.summary.total) {
            retire(process, State::finished);
        } else {
            enqueue(process);
        }
    }

    if (config_.algorithm == Algorithm::rr) {
        for (auto& core : cores_) {
            if (core.process && core.usedTicks >= config_.quantum) {
                enqueue(processes_[*core.process]);
                core = {};
            }
        }
    }

    dispatch();
    runCores();
    // A replacement can occupy a vacated core now but executes on the next tick.
    dispatch();

    if (nextArrival_ && tick_ == *nextArrival_) {
        generateArrival();
    }
    memory_.flush();
}

} // namespace csopesy
