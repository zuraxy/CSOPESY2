"""Replay the MO2 black-box test charters with Python 3.9+ (standard library)."""
import argparse
import asyncio
from datetime import datetime
from pathlib import Path
import random
import re
import sys
import time
import traceback

DEFAULTS = {
    "num-cpu": 1, "scheduler": '"fcfs"', "quantum-cycles": 1,
    "batch-process-freq": 3, "min-ins": 12, "max-ins": 12, "delay-per-exec": 0,
    "max-overall-mem": 64, "mem-per-frame": 64,
    "min-mem-per-proc": 256, "max-mem-per-proc": 256,
}
FAULTS = "processes shut down by access violation"


def check(condition, message):
    if not condition:
        raise AssertionError(message)


class Console:
    def __init__(self, folder, settings, transcript):
        self.folder = folder
        self.config = "".join(f"{k} {v}\n" for k, v in settings.items())
        self.transcript = transcript
        self.started = time.monotonic()

    async def response(self):
        data = await asyncio.wait_for(self.process.stdout.readuntil(b"root:\\> "), 6)
        text = data[:-len(b"root:\\> ")].decode(errors="replace").replace("\r", "")
        self.transcript.write(text)
        self.transcript.flush()
        check("The CPU clock stopped:" not in text, text)
        return text

    async def send(self, line, expected=None):
        self.transcript.write(f"\n[{time.monotonic() - self.started:.3f}s] > {line}\n")
        self.process.stdin.write((line + "\n").encode())
        await self.process.stdin.drain()
        reply = await self.response()
        if expected is not None:
            check(expected in reply, f"{line!r} expected {expected!r}, got {reply!r}")
        return reply

    async def create(self, name, size, program):
        script = "; ".join(program).replace('"', r'\"')
        await self.send(f'screen -c {name} {size} "{script}"', f"Process {name} created")

    async def stats(self):
        reply = await self.send("vmstat")
        m = {k: int(v) for v, k in re.findall(r"^\s*(\d+) ([^\n]+)$", reply, re.M)}
        check(m["bytes used memory"] + m["bytes free memory"] == m["bytes total memory"], m)
        check(m["used frames"] * m["bytes per frame"] == m["bytes used memory"], m)
        check(m["active cpu ticks"] + m["idle cpu ticks"] == m["total cpu ticks"], m)
        return m

    async def wait(self, description, predicate, seconds=30):
        deadline = time.monotonic() + seconds
        while True:
            metrics = await self.stats()
            if predicate(metrics):
                return metrics
            check(time.monotonic() < deadline, f"Timed out waiting for {description}: {metrics}")
            await asyncio.sleep(0.08)

    async def logs(self, name):
        reply = await self.send("screen -r " + name, "Finished!")
        await self.send("exit", "Welcome to CSOPESY")
        return re.findall(r'Core:\d+ "(.*)"$', reply, re.M)

    def backing(self):
        return (self.folder / "csopesy-backing-store.txt").read_text()

    def check_released(self, metrics):
        check(metrics["used frames"] == 0, metrics)
        check("[USED] process=" not in self.backing(), "Backing store still has live slots")


async def admission(c):
    await c.send("vmstat", "Run initialize first.")
    await c.send("exit", "Run initialize first.")
    # A failed initialization must allow repairing config.txt and retrying in the same CLI.
    path = c.folder / "config.txt"
    path.write_text(c.config.replace("mem-per-frame 64\n", ""))
    await c.send("initialize", "Missing mem-per-frame")
    await c.send("process-smi", "Run initialize first.")
    path.write_text(c.config)
    await c.send("initialize", "Initialized.")
    await c.send("initialize", "already initialized")
    for size in ("32", "63", "65", "65537", "-64", "64B"):
        await c.send(f"screen -s rejected {size}", "invalid memory allocation")
    for count in (0, 51):
        script = "; ".join(["ADD x x 1"] * count)
        await c.send(f'screen -c count 64 "{script}"', "invalid command")
    await c.create("count", 64, ["ADD x x 1"] * 49 + ['PRINT("Count: " + x)'])
    await c.send('screen -c count 64 "PRINT()"', "already exists")
    await c.wait("50 instructions to finish", lambda m: m["finished processes"] == 1)
    check(await c.logs("count") == ["Count: 49"], "50-instruction boundary or duplicate handling")
    await c.send("screen -r rejected", "not found")
    return "Invalid config recovered in place; 0 and 51 rejected; 50 ran exactly once."


async def syntax(c):
    for bad in ("WRITE(0x40,,42)", "READ(x,0x40", "WRITE 0x40 1)", "FOR(junk[PRINT()], 2)"):
        await c.send(f'screen -c retry 256 "{bad}"', "invalid command")
    await c.create("retry", 256, ["WRITE(0x40, 42)", "READ(x, 0x40)", 'PRINT("x;=" + x)'])
    await c.wait("valid retry", lambda m: m["finished processes"] == 1)
    check(await c.logs("retry") == ["x;=42"], "Valid punctuation or quoted semicolon rejected")
    return "Four malformed scripts rejected; valid retry produced x;=42."


async def bounds(c):
    await c.create("survivor", 65536, ["READ blank 0x8000", "WRITE 0xFFFE 99999",
        "READ high 0xFFFE", "WRITE 0x0040 -9", "READ low 0x0040",
        'PRINT("" + blank + "/" + high + "/" + low)'])
    for name, size, instruction in [("badwrite", 64, "WRITE 0x3F 1"),
                                    ("badread", 65536, "READ x 0x10000")]:
        await c.create(name, size, [instruction, 'PRINT("unreachable")'])
    m = await c.wait("one completion and two isolated failures",
                     lambda m: m[FAULTS] == 2 and m["finished processes"] == 1)
    for name, address in [("badwrite", "3F"), ("badread", "10000")]:
        reply = await c.send("screen -r " + name)
        check(re.fullmatch(rf"Process {name} shut down due to memory access violation error "
                           rf"that occurred at \d\d:\d\d:\d\d\. 0x{address} invalid\.\n", reply), reply)
    check(await c.logs("survivor") == ["0/65535/0"], "Valid boundary word or clamping failed")
    listing = await c.send("screen -ls")
    for name in ("badwrite", "badread"):
        check(re.search(rf"^{name} .*Access violation\s+0 / 2$", listing, re.M), listing)
    c.check_released(m)
    return "Last valid uint16 preserved; invalid READ/WRITE stopped only their respective processes."


async def isolation(c):
    for name, value in (("left", 513), ("right", 43981)):
        await c.create(name, 256, [f"DECLARE keep {value}", "WRITE 0x7F keep", "SLEEP 90",
            "READ got 0x7F", "READ zero 0xC0", 'PRINT("" + keep + "/" + got + "/" + zero)'])
    await c.wait("both processes sleeping after eviction",
                 lambda m: m["active processes"] == 0 and m["inactive processes"] == 2
                 and m["num paged out"] > 0)
    # A stalled worker also counts as inactive. Verify both reached the SLEEP instruction.
    for name in ("left", "right"):
        await c.send("screen -r " + name, "Process name:")
        deadline = time.monotonic() + 6
        while "Current instruction line: 3\n" not in await c.send("process-smi"):
            check(time.monotonic() < deadline, f"{name} did not reach the sleep checkpoint")
            await asyncio.sleep(0.04)
        await c.send("exit")
    swapped = c.backing()
    for name in ("left", "right"):
        check(f"[USED] process={name} " in swapped, f"No live swapped page for {name}")
    (c.folder / "backing-during-sleep.txt").write_text(swapped)
    m = await c.wait("both processes to wake and finish", lambda m: m["finished processes"] == 2)
    for name, value in (("left", 513), ("right", 43981)):
        check(await c.logs(name) == [f"{value}/{value}/0"], f"Private memory changed for {name}")
    c.check_released(m)
    return f"Same cross-page address retained both private values; {m['num paged out']} evictions."


async def dispatch(c):
    await c.create("holder", 64, ["FOR([ADD spin spin 1], 160)"])
    await c.create("queued", 65536, ["WRITE 0xFFFE 99", "READ x 0xFFFE", 'PRINT("" + x)'])
    m = await c.wait("FCFS holder on CPU with one queued job",
                     lambda m: m["active processes"] == m["inactive processes"] == 1)
    check(m["num paged in"] == 1 and m["num paged out"] == 0, m)
    await c.send("screen -r queued", "Current instruction line: 0")
    await c.send("exit")
    m = await c.wait("dispatch and release", lambda m: m["finished processes"] == 2)
    check(m["num paged out"] > 0 and await c.logs("queued") == ["99"], m)
    c.check_released(m)
    return "Queued 64 KiB process used no frames before dispatch; its last word read back as 99."


async def symbols(c):
    program = [f"DECLARE v{i} {i}" for i in range(32)]
    program += ["DECLARE extra 999", "WRITE 0x80 4567", "READ excess 0x80", "READ v31 0x80",
                "SUBTRACT v0 v0 1", "ADD v30 v30 65535",
                'PRINT("" + v0 + "/" + v30 + "/" + v31 + "/" + extra + "/" + excess)']
    await c.create("table", 256, program)
    await c.wait("symbol table pressure", lambda m: m["finished processes"] == 1)
    check(await c.logs("table") == ["0/65535/4567/0/0"], "Symbol overflow or saturation changed data")
    return "32 live slots survived eviction; extra declarations ignored; existing slots remained writable."


async def pressure_report(c):
    for i in range(4):
        await c.create(f"worker{i}", 64, ["FOR([ADD x x 1], 80)"])
    m = await c.wait("all four workers contending for one frame",
                     lambda m: m["num paged out"] >= 6 and m["finished processes"] == 0)
    check((m["active processes"], m["inactive processes"]) == (1, 3),
          f"One worker can execute, three are waiting for pages: {m}")
    await c.send("screen -ls", "CPU utilization: 25%")
    smi = await c.send("process-smi", "Memory Usage: 64B / 64B")
    residents = re.findall(r"^worker\d+\s+(\d+)B in memory / 64B allocated$", smi, re.M)
    check(len(residents) == 4 and sum(map(int, residents)) == 64, smi)
    m = await c.wait("all workers finishing", lambda m: m["finished processes"] == 4)
    c.check_released(m)
    return "One active worker, three waiting for frames, 25% CPU, all four finished."


def population(m):
    return m["active processes"] + m["inactive processes"] + m["finished processes"] + m[FAULTS]


async def drain(c):
    totals = []
    for threshold in (8, 5):
        previous = totals[-1] if totals else 0
        await c.send("scheduler-start", "started")
        await c.wait("new batch arrivals", lambda m: population(m) >= previous + threshold)
        await c.send("scheduler-stop", "stopped")
        stopped = await c.stats()
        total = population(stopped)
        check(stopped["finished processes"] < total, "No work was pending when paused")
        m = await c.wait("all accepted jobs to drain", lambda m: m["finished processes"] >= total)
        check(population(m) == total and m[FAULTS] == 0, m)
        c.check_released(m)
        await asyncio.sleep(0.15)
        check(population(await c.stats()) == total, "Generation continued after scheduler-stop")
        totals.append(total)
    await c.send("report-util", "Report generated")
    report = (c.folder / "csopesy-log.txt").read_text()
    check(len(re.findall(r"^p\d+ .*Finished\s+12 / 12$", report, re.M)) == totals[-1], report)
    return f"Two stop/drain cycles completed {totals} cumulative jobs; reports and empty frames agreed."


async def reference(c):
    # Each job gets its own independent flat byte array. Scheduling and paging cannot affect it.
    expected = {}
    for seed in range(6):
        rng = random.Random(seed)
        memory = bytearray(512)
        program, answers = [], []
        addresses = [64, 65, 126, 127, 128, 191, 255, 319, 383, 447, 510]
        for i in range(12):
            where = rng.choice(addresses)
            value = rng.randrange(65536)
            memory[where:where+2] = value.to_bytes(2, "little")
            program.append(f"WRITE {where:#x} {value}")
            probe = where if i % 3 == 0 else rng.choice(addresses)
            program.extend([f"READ x {probe:#x}", 'PRINT("" + x)'])
            answers.append(str(int.from_bytes(memory[probe:probe+2], "little")))
        name = f"seed{seed}"
        expected[name] = answers
        await c.create(name, 512, program)
    m = await c.wait("all reference programs to finish", lambda m: m["finished processes"] == 6)
    if m["total frames"] == 1:
        check(m["num paged out"] > 0, "Reference workload did not exercise eviction")
    else:
        check(m["num paged out"] == 0, "Reference workload evicted pages despite ample memory")
    for name, answers in expected.items():
        actual = await c.logs(name)
        check(actual == answers, f"{name}: expected {answers}, got {actual}")
    c.check_released(m)
    return f"72 reads equaled the independent byte model; {m['num paged out']} evictions."


async def oversubscribed(c):
    # One more process than cores; each one must recover its own value from a single frame.
    for i in range(129):
        await c.create(f"job{i}", 128, [f"DECLARE tag {1000 + i}", "WRITE 0x7E tag",
                                        "READ tag 0x7E", 'PRINT("" + tag)'])
    m = await c.wait("129 workers sharing one frame", lambda m: m["finished processes"] == 129,
                     seconds=60)
    check(m[FAULTS] == 0 and m["num paged out"] >= 129, m)
    for i in range(129):
        check(await c.logs(f"job{i}") == [str(1000 + i)], f"Wrong result for job{i}")
    c.check_released(m)
    return f"129/129 unique results on 128 cores and one frame; {m['num paged out']} evictions."


CASES = {
    "admission": (admission, {}), "syntax": (syntax, {}),
    "bounds": (bounds, {"num-cpu": 2}), "isolation": (isolation, {"num-cpu": 2}),
    "dispatch": (dispatch, {}), "symbols": (symbols, {}),
    "pressure-report": (pressure_report, {"num-cpu": 4}),
    "drain": (drain, {"scheduler": '"rr"', "num-cpu": 4, "max-overall-mem": 128}),
    "reference-fcfs": (reference, {"num-cpu": 2, "max-overall-mem": 4096}),
    "reference-rr": (reference, {"num-cpu": 4, "scheduler": '"rr"'}),
    "oversubscribed": (oversubscribed, {"num-cpu": 128, "scheduler": '"rr"'}),
}


async def run_case(exe, root, name):
    folder = root / name
    folder.mkdir()
    charter, overrides = CASES[name]
    with (folder / "transcript.txt").open("w", encoding="utf-8") as log:
        c = Console(folder, {**DEFAULTS, **overrides}, log)
        (folder / "config.txt").write_text(c.config)
        c.process = await asyncio.create_subprocess_exec(str(exe), cwd=folder,
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.STDOUT)
        try:
            await c.response()
            if charter != admission:
                await c.send("initialize", "Initialized.")
            outcome = await charter(c)
            c.process.stdin.write(b"exit\n")
            c.process.stdin.close()
            await asyncio.wait_for(c.process.wait(), 5)
            check(c.process.returncode == 0, f"exit code {c.process.returncode}")
            return f"PASS {name}: {outcome}"
        except Exception:
            log.write(traceback.format_exc())
            return f"FAIL {name}: {sys.exc_info()[1]} (see {folder / 'transcript.txt'})"
        finally:
            if c.process.returncode is None:
                c.process.kill()
                await c.process.wait()


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--output", type=Path, help="Parent directory for timestamped evidence")
    parser.add_argument("--case", choices=list(CASES), action="append")
    args = parser.parse_args()
    exe = args.executable.resolve(strict=True)
    root = (args.output or exe.parent / "charters") / datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    root.mkdir(parents=True)
    print("Evidence:", root, flush=True)
    results = await asyncio.gather(*(run_case(exe, root, name) for name in args.case or CASES))
    summary = "\n".join(results)
    (root / "results.txt").write_text(summary + "\n", encoding="utf-8")
    print(summary)
    return int(any(line.startswith("FAIL ") for line in results))


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
