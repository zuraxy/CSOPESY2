#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <variant>
#include <vector>

namespace csopesy {

using Tick = std::uint64_t;

// A literal uint16 value or the name of a variable.
using Operand = std::variant<std::uint16_t, std::string>;

struct PrintPart {
    std::string text;
    bool isVariable = false;
};
struct Print { std::vector<PrintPart> parts; };
struct Declare { std::string variable; std::uint16_t value; };
struct Add { std::string target; Operand left; Operand right; };
struct Subtract { std::string target; Operand left; Operand right; };
struct Sleep { std::uint8_t ticks; };
struct Read { std::string variable; std::uint64_t address; };
struct Write { std::uint64_t address; Operand value; };
struct Instruction;
struct For { std::vector<Instruction> body; std::uint32_t repeats; };
struct Instruction {
    std::variant<Print, Declare, Add, Subtract, Sleep, Read, Write, For> operation;
};
using Program = std::vector<Instruction>;

constexpr std::size_t maxUserInstructions = 50;

// Parses the semicolon-separated instructions of "screen -c".
// Throws std::invalid_argument("invalid command") on bad syntax or a count outside 1-50.
Program parseProgram(const std::string& text);

// Number of instructions executed, with FOR loops expanded.
Tick countInstructions(const Program& program, unsigned depth = 0);

// Highest address any READ/WRITE in the program refers to.
std::optional<std::uint64_t> highestAddress(const Program& program);

// One random instruction for a process of the given memory size. Consumes at most `budget`
// executed instructions from the budget (FOR loops consume several).
Instruction generateInstruction(std::minstd_rand& random, const std::string& name,
                                std::size_t memory, Tick& budget, unsigned depth = 0);

} // namespace csopesy
