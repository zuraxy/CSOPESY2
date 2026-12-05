======================================

ACTUAL QUIZ - MO2 - Multitasking OS

======================================

Authors:
- Karl Matthew Dela Cruz
- Jose Miguel Espinosa
- Bon Windel Aquino
- Dencel Angelo Pineda

======================================

Entry file:
src/main.cpp

Other source files:
src/scheduler.cpp   CPU scheduler, processes, instruction execution, config.txt
src/memory.cpp      demand paging allocator and backing store
src/program.cpp     instruction parser ("screen -c") and random generator

======================================

Requirements:
- Windows
- CMake 3.16 or newer
- A C++17 compiler with thread support, such as Visual Studio's MSVC or the
  MSYS2 UCRT64 (MinGW) toolchain. The old MinGW.org GCC 6 will not work.
- Visual Studio (for Option 1)

======================================

Option 1: Running via Visual Studio.
- Open Visual Studio and select Open a local folder, or File -> Open -> Folder.
- Choose this folder: \SOURCE
- Choose an x64 Debug configuration and select  csopesy.exe  as the startup target.
- Edit src\config.txt, then press Ctrl+F5 (it rebuilds and copies the config).

======================================

Option 2: Running via Command Line.

Build from the SOURCE folder:

  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
  cmake --build build

(Ninja is available in the "x64 Native Tools Command Prompt" of Visual Studio.)

Run from inside the build folder (it contains config.txt):

  cd build
  .\csopesy.exe

Tests (optional):

  ctest --test-dir build --output-on-failure

======================================

Configuration (src\config.txt):
- num-cpu, scheduler, quantum-cycles, batch-process-freq, min-ins, max-ins,
  delay-per-exec (delays-per-exec is accepted too)
- max-overall-mem, mem-per-frame, min-mem-per-proc, max-mem-per-proc
  (bytes, powers of 2 from 64 to 65536)
- Out-of-range values are adjusted with a warning.
- Edit src\config.txt BEFORE building. The program reads the config.txt in the
  folder it is launched in, which the build copies from src.

======================================

Commands:

  initialize                                  must be run first
  screen -s <name> <memory>                   new process with random instructions
  screen -c <name> [<memory>] "<instructions>"  new process with 1-50 instructions
  screen -r <name>                            open a process screen
  screen -ls                                  CPU utilization and process list
  scheduler-start / scheduler-test            generate processes
  scheduler-stop                              stop generating
  report-util                                 save csopesy-log.txt
  process-smi                                 memory summary
  vmstat                                      memory, CPU tick and paging counters
  exit

Inside a process screen: process-smi, exit

Process instructions:

  DECLARE var value        ADD target a b          SUBTRACT target a b
  SLEEP ticks              READ var 0xADDRESS      WRITE 0xADDRESS value
  PRINT("text" + var)      FOR([instructions], repeats)

Example:

  screen -c process2 2048 "DECLARE varA 10; DECLARE varB 5; ADD varA varA varB; WRITE 0x500 varA; READ varC 0x500; PRINT(\"Result: \" + varC)"

======================================

Behaviour notes:
- batch-process-freq is a count of simulated CPU ticks between arrivals.
  A value of 1 generates a process at the end of each tick.
- The runtime requests a 1 ms pause between ticks during normal operation.
  scheduler-stop stops arrivals and processes the remaining jobs without that
  pause while work can still finish. Normal pacing resumes when the queue
  drains, only permanently stalled processes remain, or a new batch starts.
  Instruction delays and scheduling still use simulated CPU ticks.
- A process made by screen -s or scheduler-start that is larger than
  max-overall-mem keeps paging but never progresses. "screen -c" processes are
  not limited this way.
- If "screen -c" is given without a memory size, the memory starts at
  min-mem-per-proc and doubles until every READ/WRITE address fits. A size that
  is typed in is enforced: addresses outside it cause an access violation.
- A READ/WRITE address is valid if both bytes of the uint16 are inside the
  process memory.
- "screen -r" on a finished process reports "Process <name> not found."
- A CPU waiting for a page frame counts as idle in screen -ls, process-smi and
  vmstat.
- scheduler-start processes use PRINT, DECLARE, ADD, SUBTRACT, SLEEP, FOR, READ
  and WRITE.
- Files written to the launch folder: csopesy-backing-store.txt (recreated on
  initialize) and csopesy-log.txt (from report-util).
