#include "scheduler.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

using namespace csopesy;
using namespace std::chrono_literals;

constexpr auto tickInterval = 5ms;

class Runtime {
public:
    explicit Runtime(Config config) : scheduler_(config), clock_([this] { run(); }) {}

    ~Runtime() {
        ++waiting_;
        {
            const std::lock_guard lock(mutex_);
            --waiting_;
            stopping_ = true;
        }
        wake_.notify_one();
        clock_.join();
    }

    template <typename Action>
    auto access(Action action) {
        ++waiting_;  // a draining clock steps aside for this (see run)
        const std::lock_guard lock(mutex_);
        --waiting_;
        return action(scheduler_);
    }

    void startBatch() {
        access([this](Scheduler& scheduler) {
            scheduler.startBatch();
            draining_ = false;
        });
    }

    // Stops arrivals. The processes already made then run without the pause between ticks,
    // so a stopped batch finishes as fast as this computer allows.
    void stopBatch() {
        access([this](Scheduler& scheduler) {
            if (scheduler.stopBatch()) {
                draining_ = scheduler.hasDrainableWork();
            }
        });
        wake_.notify_one();
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        try {
            while (!stopping_) {
                if (!draining_
                    && wake_.wait_for(lock, tickInterval, [this] { return stopping_ || draining_; })) {
                    continue;
                }
                scheduler_.step();
                if (draining_) {
                    draining_ = scheduler_.hasDrainableWork();
                    // Draining ticks have no pause, so hand the lock to any waiting command.
                    while (waiting_ != 0) {
                        lock.unlock();
                        std::this_thread::yield();
                        lock.lock();
                    }
                }
            }
        } catch (const std::exception& error) {
            std::cout << "\nThe CPU clock stopped: " << error.what() << '\n';
        }
    }

    Scheduler scheduler_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    bool draining_ = false;
    std::atomic<int> waiting_{0};
    std::thread clock_;
};

bool enableConsoleClear() {
#ifdef _WIN32
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    return GetConsoleMode(output, &mode)
        && SetConsoleMode(output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#else
    return isatty(STDOUT_FILENO) != 0;
#endif
}

void clearConsole(bool enabled) {
    if (enabled) {
        std::cout << "\x1b[2J\x1b[H";
    }
}

void printBanner() {
    std::cout << R"(  ____ ____   ___  ____  _____ ______   __
 / ___/ ___| / _ \|  _ \| ____/ ___\ \ / /
| |   \___ \| | | | |_) |  _| \___ \\ V /
| |___ ___) | |_| |  __/| |___ ___) || |
 \____|____/ \___/|_|   |_____|____/ |_|
-------------------------------------------
Welcome to CSOPESY Emulator!

Developers:
Aquino, Bon
Dela Cruz, Karl Matthew
Espinosa, Jose Miguel
Pineda, Dencel Angelo

Last updated: 12-05-2026
-------------------------------------------

)";
}

std::string formatTime(Time time, const char* format) {
    const std::time_t localTime = std::chrono::system_clock::to_time_t(time);
    std::ostringstream text;
    text << std::put_time(std::localtime(&localTime), format);
    return text.str();
}

std::string timestamp(Time time) {
    return formatTime(time, "%m/%d/%Y %I:%M:%S%p");
}

std::string violationMessage(const ProcessSummary& process) {
    std::ostringstream text;
    text << "Process " << process.name
         << " shut down due to memory access violation error that occurred at "
         << formatTime(process.violation->time, "%H:%M:%S") << ". 0x" << std::hex
         << std::uppercase << process.violation->address << " invalid.";
    return text.str();
}

std::string percent(std::uint64_t part, std::uint64_t whole) {
    std::ostringstream text;
    const std::uint64_t scaled = part * 100;
    if (scaled % whole == 0) {
        text << scaled / whole;
    } else {
        text << std::fixed << std::setprecision(2) << static_cast<double>(scaled) / whole;
    }
    text << '%';
    return text.str();
}

void showScreen(Runtime& runtime, ProcessId id) {
    const auto screen = runtime.access([id](Scheduler& scheduler) {
        return scheduler.screen(id);
    });
    const auto& process = screen.process;
    std::cout << "Process name: " << process.name << "\nID: " << process.id + 1
              << "\nMemory: " << process.memory << " bytes\nLogs:\n";
    for (const auto& entry : screen.logs) {
        std::cout << '(' << timestamp(entry.time) << ") Core:" << entry.core
                  << " \"" << entry.message << "\"\n";
    }
    if (process.state == State::terminated) {
        std::cout << '\n' << violationMessage(process) << "\n\n";
    } else if (process.state == State::finished) {
        std::cout << "\nFinished!\n\n";
    } else {
        std::cout << "\nCurrent instruction line: " << process.completed
                  << "\nLines of code: " << process.total << "\n\n";
    }
}

void writeUtilization(std::ostream& out, const Utilization& report) {
    out << "CPU utilization: " << percent(report.used, report.cores) << "\n"
        << "Cores used: " << report.used << "\n"
        << "Cores available: " << report.cores - report.used << "\n\n"
        << "-------------------------------------------\n"
        << "Running processes:\n";
    for (const auto& process : report.running) {
        out << process.name << " (" << timestamp(process.created) << ")\tCore: " << *process.core
            << "\t" << process.completed << " / " << process.total << '\n';
    }
    out << "\nFinished processes:\n";
    for (const auto& process : report.finished) {
        out << process.name << " (" << timestamp(process.created) << ")\t"
            << (process.state == State::terminated ? "Access violation" : "Finished")
            << "\t" << process.completed << " / " << process.total << '\n';
    }
    out << "-------------------------------------------\n";
}

void saveReport(const Utilization& report) {
    const auto path = std::filesystem::absolute("csopesy-log.txt");
    std::ofstream file(path);
    if (!file) {
        throw std::runtime_error("Could not open csopesy-log.txt for writing.");
    }
    writeUtilization(file, report);
    file.close();
    if (!file) {
        throw std::runtime_error("Could not save csopesy-log.txt.");
    }
    std::cout << "Report generated at " << path.string() << "!\n";
}

MemoryReport memoryReport(Runtime& runtime) {
    return runtime.access([](Scheduler& scheduler) { return scheduler.memoryReport(); });
}

void showProcessSmi(const MemoryReport& report) {
    const std::size_t used = report.memory.usedFrames * report.memory.frameBytes;
    std::cout << "\n-----------------------------------------------\n"
              << "| PROCESS-SMI V01.00    Driver Version: 01.00 |\n"
              << "-----------------------------------------------\n"
              << "CPU-Util: " << percent(report.usedCores, report.cores) << '\n'
              << "Memory Usage: " << used << "B / " << report.memory.totalBytes << "B\n"
              << "Memory Util: " << percent(used, report.memory.totalBytes) << "\n\n"
              << "===============================================\n"
              << "Running processes and memory usage:\n"
              << "-----------------------------------------------\n";
    for (const auto& process : report.processes) {
        std::cout << std::left << std::setw(20) << process.name << ' ' << process.resident
                  << "B in memory / " << process.allocated << "B allocated\n" << std::right;
    }
    std::cout << "-----------------------------------------------\n\n";
}

void showVmstat(const MemoryReport& report) {
    const auto& memory = report.memory;
    const auto row = [](std::uint64_t value, const char* label) {
        std::cout << std::setw(12) << value << ' ' << label << '\n';
    };
    std::cout << '\n';
    row(memory.totalBytes, "bytes total memory");
    row(memory.usedFrames * memory.frameBytes, "bytes used memory");
    row(memory.usedFrames * memory.frameBytes, "bytes active memory");
    row((memory.totalFrames - memory.usedFrames) * memory.frameBytes, "bytes free memory");
    row(memory.frameBytes, "bytes per frame");
    row(memory.totalFrames, "total frames");
    row(memory.usedFrames, "used frames");
    row(memory.totalFrames - memory.usedFrames, "free frames");
    row(report.onCpu, "active processes");
    row(report.waiting, "inactive processes");
    row(report.finished, "finished processes");
    row(report.terminated, "processes shut down by access violation");
    row(report.idleTicks, "idle cpu ticks");
    row(report.activeTicks, "active cpu ticks");
    row(report.totalTicks, "total cpu ticks");
    row(memory.pagedIn, "num paged in");
    row(memory.pagedOut, "num paged out");
    std::cout << '\n';
}

std::vector<std::string> tokens(const std::string& line) {
    std::istringstream input(line);
    std::vector<std::string> result;
    std::string word;
    while (input >> word) {
        result.push_back(word);
    }
    return result;
}

void showUtilization(Runtime& runtime) {
    const auto report = runtime.access([](Scheduler& scheduler) {
        return scheduler.utilization();
    });
    writeUtilization(std::cout, report);
    std::cout << '\n';
}

std::size_t memorySize(const std::string& text) {
    if (!text.empty() && text.size() <= 6
        && text.find_first_not_of("0123456789") == std::string::npos) {
        const auto value = std::stoul(text);
        if (isValidMemorySize(value)) {
            return value;
        }
    }
    throw std::invalid_argument("invalid memory allocation");
}

// screen -c <process_name> [<process_memory_size>] "<instructions>"
void createFromInstructions(const std::string& line, Runtime& runtime) {
    const auto open = line.find('"');
    const auto close = line.rfind('"');
    if (open == std::string::npos || close == open
        || line.find_first_not_of(" \t\r", close + 1) != std::string::npos) {
        throw std::invalid_argument("invalid command");
    }
    const auto head = tokens(line.substr(0, open));
    if (head.size() != 3 && head.size() != 4) {
        throw std::invalid_argument("invalid command");
    }
    std::optional<std::size_t> memory;
    if (head.size() == 4) {
        memory = memorySize(head[3]);
    }
    auto program = parseProgram(line.substr(open + 1, close - open - 1));
    const auto allocated = runtime.access([&](Scheduler& scheduler) {
        return scheduler.screen(scheduler.create(head[2], std::move(program), memory))
            .process.memory;
    });
    std::cout << "Process " << head[2] << " created with " << allocated << " bytes of memory.\n";
}

void screenCommand(const std::string& line, const std::vector<std::string>& command,
                   Runtime& runtime, std::optional<ProcessId>& current, bool clear) {
    const std::string option = command.size() > 1 ? command[1] : "";
    if (option == "-ls" && command.size() == 2) {
        showUtilization(runtime);
        return;
    }
    if (option == "-c") {
        createFromInstructions(line, runtime);
        return;
    }
    if (option == "-s" && command.size() == 4) {
        const std::size_t memory = memorySize(command[3]);
        current = runtime.access([&command, memory](Scheduler& scheduler) {
            return scheduler.create(command[2], memory);
        });
    } else if (option == "-r" && command.size() == 3) {
        const auto found = runtime.access(
            [&command](Scheduler& scheduler) -> std::optional<ProcessSummary> {
                const auto id = scheduler.find(command[2]);
                if (!id) {
                    return std::nullopt;
                }
                return scheduler.screen(*id).process;
            });
        if (found && found->state == State::terminated) {
            std::cout << violationMessage(*found) << '\n';
            return;
        }
        // Finished scheduler processes are gone; finished "screen -c" processes can still
        // be opened to read what their instructions printed.
        if (!found || (found->state == State::finished && !found->userDefined)) {
            std::cout << "Process " << command[2] << " not found.\n";
            return;
        }
        current = found->id;
    } else {
        std::cout << "Usage: screen -s <process name> <memory size>, "
                     "screen -c <process name> <memory size> \"<instructions>\", "
                     "screen -r <process name>, or screen -ls\n";
        return;
    }
    clearConsole(clear);
    showScreen(runtime, *current);
}

} // namespace

int main() {
    std::unique_ptr<Runtime> runtime;
    std::optional<ProcessId> current;
    const bool clear = enableConsoleClear();
    printBanner();

    std::string line;
    while (std::cout << "root:\\> " && std::getline(std::cin, line)) {
        const auto command = tokens(line);
        if (command.empty()) {
            continue;
        }
        const auto& name = command[0];
        const bool noArgs = command.size() == 1;
        try {
            if (current) {
                if (noArgs && name == "exit") {
                    current.reset();
                    clearConsole(clear);
                    printBanner();
                } else if (noArgs && name == "process-smi") {
                    std::cout << '\n';
                    showScreen(*runtime, *current);
                } else {
                    std::cout << "Available commands: process-smi, exit\n";
                }
            } else if (noArgs && name == "exit") {
                break;
            } else if (noArgs && name == "initialize") {
                if (runtime) {
                    std::cout << "The emulator is already initialized.\n";
                } else {
                    runtime = std::make_unique<Runtime>(readConfig("config.txt", std::cout));
                    std::cout << "Initialized.\n";
                }
            } else if (!runtime) {
                std::cout << "Run initialize first.\n";
            } else if (name == "screen") {
                screenCommand(line, command, *runtime, current, clear);
            } else if (noArgs && name == "screen-ls") {
                showUtilization(*runtime);
            } else if (noArgs && (name == "scheduler-start" || name == "scheduler-test")) {
                runtime->startBatch();
                std::cout << "Batch generation started.\n";
            } else if (noArgs && name == "scheduler-stop") {
                runtime->stopBatch();
                std::cout << "Batch generation stopped.\n";
            } else if (noArgs && name == "report-util") {
                saveReport(runtime->access([](Scheduler& scheduler) {
                    return scheduler.utilization();
                }));
            } else if (noArgs && name == "process-smi") {
                showProcessSmi(memoryReport(*runtime));
            } else if (noArgs && name == "vmstat") {
                showVmstat(memoryReport(*runtime));
            } else {
                std::cout << "Unknown command.\n";
            }
        } catch (const std::exception& error) {
            std::cout << error.what() << '\n';
        }
    }
}
