#include "program.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace csopesy {
namespace {

constexpr Tick maxProgramLength = Tick{1} << 32;
constexpr std::size_t symbolTableBytes = 64;

[[noreturn]] void invalid() {
    throw std::invalid_argument("invalid command");
}

std::string trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

// Splits on `separator`, ignoring separators inside "strings" and [brackets].
std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> parts(1);
    bool quoted = false;
    int depth = 0;
    for (const char ch : text) {
        if (ch == '"') {
            quoted = !quoted;
        } else if (!quoted && ch == '[') {
            ++depth;
        } else if (!quoted && ch == ']') {
            --depth;
        }
        if (ch == separator && !quoted && depth == 0) {
            parts.emplace_back();
        } else {
            parts.back() += ch;
        }
    }
    if (quoted || depth != 0) {
        invalid();
    }
    return parts;
}

bool isName(const std::string& text) {
    if (text.empty() || (!std::isalpha(static_cast<unsigned char>(text[0])) && text[0] != '_')) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '_';
    });
}

// Decimal literal clamped to the uint16 range.
std::uint16_t literal(const std::string& text) {
    const bool negative = !text.empty() && text[0] == '-';
    const std::size_t start = negative ? 1 : 0;
    if (start == text.size()) {
        invalid();
    }
    std::uint32_t value = 0;
    for (std::size_t i = start; i < text.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(text[i]))) {
            invalid();
        }
        value = std::min<std::uint32_t>(value * 10 + (text[i] - '0'),
                                        std::numeric_limits<std::uint16_t>::max());
    }
    return negative ? 0 : static_cast<std::uint16_t>(value);
}

Operand operand(const std::string& text) {
    if (isName(text)) {
        return text;
    }
    return literal(text);
}

std::string variableName(const std::string& text) {
    if (!isName(text)) {
        invalid();
    }
    return text;
}

std::uint64_t address(const std::string& text) {
    const bool prefixed = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    const char* first = text.data() + (prefixed ? 2 : 0);
    const char* last = text.data() + text.size();
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(first, last, value, 16);
    if (first == last || parsed.ptr != last || parsed.ec != std::errc{}) {
        invalid();
    }
    return value;
}

Print parsePrint(const std::string& arguments) {
    Print print;
    if (trim(arguments).empty()) {
        return print;
    }
    for (const auto& raw : split(arguments, '+')) {
        const auto part = trim(raw);
        if (part.size() >= 2 && part.front() == '"' && part.back() == '"') {
            print.parts.push_back({part.substr(1, part.size() - 2), false});
        } else if (isName(part)) {
            print.parts.push_back({part, true});
        } else {
            print.parts.push_back({std::to_string(literal(part)), false});
        }
    }
    return print;
}

Program parseList(const std::string& text, unsigned depth);

Instruction parseInstruction(const std::string& text, unsigned depth) {
    std::size_t length = 0;
    while (length < text.size() && std::isalpha(static_cast<unsigned char>(text[length]))) {
        ++length;
    }
    std::string keyword = text.substr(0, length);
    std::transform(keyword.begin(), keyword.end(), keyword.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    std::string rest = trim(text.substr(length));

    if (keyword == "PRINT") {
        if (rest.size() < 2 || rest.front() != '(' || rest.back() != ')') {
            invalid();
        }
        return {parsePrint(rest.substr(1, rest.size() - 2))};
    }
    if (keyword == "FOR") {
        const auto open = rest.find('[');
        const auto close = rest.rfind(']');
        if (depth == 3 || open == std::string::npos || close == std::string::npos || close < open
            || rest.front() != '(' || rest.back() != ')' || !trim(rest.substr(1, open - 1)).empty()) {
            invalid();
        }
        auto count = trim(rest.substr(close + 1, rest.size() - close - 2));
        if (count.empty() || count.front() != ',') {
            invalid();
        }
        For loop{parseList(rest.substr(open + 1, close - open - 1), depth + 1),
                 literal(trim(count.substr(1)))};
        if (loop.body.empty()) {
            invalid();
        }
        return {std::move(loop)};
    }

    // The remaining instructions accept "OP a b" as well as "OP(a, b)".
    if (!rest.empty() && rest.front() == '(') {
        if (rest.back() != ')') {
            invalid();
        }
        rest = rest.substr(1, rest.size() - 2);
    }
    if (rest.find_first_of("()") != std::string::npos) {
        invalid();
    }
    std::vector<std::string> args;
    if (rest.find(',') != std::string::npos) {
        for (const auto& arg : split(rest, ',')) {
            args.push_back(trim(arg));
        }
    } else {
        std::istringstream words(rest);
        for (std::string word; words >> word;) {
            args.push_back(word);
        }
    }
    const auto expect = [&args](std::size_t count) {
        if (args.size() != count) {
            invalid();
        }
    };

    if (keyword == "DECLARE") {
        expect(2);
        return {Declare{variableName(args[0]), literal(args[1])}};
    }
    if (keyword == "ADD") {
        expect(3);
        return {Add{variableName(args[0]), operand(args[1]), operand(args[2])}};
    }
    if (keyword == "SUBTRACT") {
        expect(3);
        return {Subtract{variableName(args[0]), operand(args[1]), operand(args[2])}};
    }
    if (keyword == "SLEEP") {
        expect(1);
        return {Sleep{static_cast<std::uint8_t>(std::min<int>(literal(args[0]), 255))}};
    }
    if (keyword == "READ") {
        expect(2);
        return {Read{variableName(args[0]), address(args[1])}};
    }
    if (keyword == "WRITE") {
        expect(2);
        return {Write{address(args[0]), operand(args[1])}};
    }
    invalid();
}

Program parseList(const std::string& text, unsigned depth) {
    Program program;
    for (const auto& raw : split(text, ';')) {
        const auto instruction = trim(raw);
        if (!instruction.empty()) {
            program.push_back(parseInstruction(instruction, depth));
        }
    }
    return program;
}

} // namespace

Program parseProgram(const std::string& text) {
    // Quotes inside the outer "..." arrive escaped as \".
    std::string unescaped;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '"') {
            continue;
        }
        unescaped += text[i];
    }
    Program program = parseList(unescaped, 0);
    if (program.empty() || program.size() > maxUserInstructions
        || countInstructions(program) == 0) {
        invalid();
    }
    return program;
}

Tick countInstructions(const Program& program, unsigned depth) {
    Tick total = 0;
    for (const auto& instruction : program) {
        if (const auto* loop = std::get_if<For>(&instruction.operation)) {
            if (depth == 3) {
                throw std::invalid_argument("FOR supports up to three nested levels.");
            }
            const Tick body = countInstructions(loop->body, depth + 1);
            if (body != 0 && loop->repeats > (maxProgramLength - total) / body) {
                throw std::invalid_argument("Process has too many instructions.");
            }
            total += body * loop->repeats;
        } else {
            if (total == maxProgramLength) {
                throw std::invalid_argument("Process has too many instructions.");
            }
            ++total;
        }
    }
    return total;
}

std::optional<std::uint64_t> highestAddress(const Program& program) {
    std::optional<std::uint64_t> highest;
    const auto consider = [&highest](std::optional<std::uint64_t> value) {
        if (value && (!highest || *value > *highest)) {
            highest = value;
        }
    };
    for (const auto& instruction : program) {
        if (const auto* read = std::get_if<Read>(&instruction.operation)) {
            consider(read->address);
        } else if (const auto* write = std::get_if<Write>(&instruction.operation)) {
            consider(write->address);
        } else if (const auto* loop = std::get_if<For>(&instruction.operation)) {
            consider(highestAddress(loop->body));
        }
    }
    return highest;
}

Instruction generateInstruction(std::minstd_rand& random, const std::string& name,
                                std::size_t memory, Tick& budget, unsigned depth) {
    const auto pick = [&random](int low, int high) {
        return std::uniform_int_distribution<int>(low, high)(random);
    };
    const auto variable = [&pick] {
        return std::string(1, static_cast<char>('a' + pick(0, 25)));
    };
    const auto operandValue = [&pick, &variable]() -> Operand {
        if (pick(0, 1) == 0) {
            return variable();
        }
        return static_cast<std::uint16_t>(pick(0, 100));
    };
    // An even address in the data area after the symbol table, so generated processes
    // never overwrite their variables or leave their own memory.
    const auto dataAddress = [&pick, memory]() -> std::uint64_t {
        const std::size_t base = memory > symbolTableBytes ? symbolTableBytes : 0;
        return base + 2 * static_cast<std::size_t>(
            pick(0, static_cast<int>((memory - base) / 2) - 1));
    };

    // SLEEP is not generated: scheduler-start processes should keep competing for CPU and memory.
    const int operation = pick(0, depth < 3 && budget > 1 ? 6 : 5);
    if (operation == 6) {
        const auto repeats = static_cast<std::uint32_t>(
            pick(1, static_cast<int>(std::min<Tick>(3, budget))));
        const auto bodyTicks = static_cast<Tick>(
            pick(1, static_cast<int>(std::min<Tick>(3, budget / repeats))));
        For loop{{}, repeats};
        Tick remaining = bodyTicks;
        while (remaining != 0) {
            loop.body.push_back(generateInstruction(random, name, memory, remaining, depth + 1));
        }
        budget -= bodyTicks * repeats;
        return {std::move(loop)};
    }

    --budget;
    switch (operation) {
    case 0:
        return {Declare{variable(), static_cast<std::uint16_t>(pick(0, 100))}};
    case 1:
        return {Add{variable(), operandValue(), operandValue()}};
    case 2:
        return {Subtract{variable(), operandValue(), operandValue()}};
    case 3:
        return {Read{variable(), dataAddress()}};
    case 4:
        return {Write{dataAddress(), operandValue()}};
    default:
        return {Print{{{"Hello world from " + name + "!", false}}}};
    }
}

} // namespace csopesy
