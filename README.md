# rtlquery

`rtlquery` (binary: `rtlq`) is a qualification and tournament harness for
**hardware trading agents**. Contestants submit a single self-contained
SystemVerilog file implementing a `trading_agent` module; `rtlq` puts each
submission through a pipeline of static and simulation-based gates, and can then
run qualified agents head-to-head in an "arena" and rank them.

It is the sandboxing/grading core of a competition: it decides which submissions
are *safe and legal* to run, whether they are *good enough* to qualify, and how
they *place* against one another — all driven by industry RTL tooling
(Verilator and Yosys) rather than a bespoke simulator.

> **Note on this public tree.** This repository is a read-only view of the
> harness. The proprietary simulator internals — the exchange/matching model and
> the Verilator test benches that `rtlq` compiles for each submission (the
> `sim/` directory) — are intentionally **not** included. As a result the static
> gates build and run, but the simulation-backed modes (`--queue-qualify`,
> `--match`, `--arena`) have nothing to simulate against here. The point of this
> tree is to show the harness, the gate logic, and the ranking code. See
> [Bringing your own simulator](#bringing-your-own-simulator) if you want to make
> the simulation modes runnable.

## The submission contract

A submission is one `.sv` file exposing a fixed-pin `trading_agent` module. See
[`blank_starter.sv`](blank_starter.sv) for the exact interface and the rules,
which include:

- **Registered outputs.** Every output must be driven from a register or tied to
  a constant; purely combinational input→output paths are rejected.
- **A small-FPGA resource budget.** Caps on flip-flop bits, memory bits,
  multiply/divide units, and total synthesized cells.
- **No simulation-only escapes.** No `$display`/`$write`/file I/O/`$random`, no
  `` `include ``, no DPI, and no lint-suppression pragmas — each violation is
  reported against the offending construct.

## The gate pipeline

For each file in a submission directory, `rtlq` runs these gates in order and
stops at the first failure (`src/main.cpp`, `run()`):

1. **Filename validation** — `validate_fname` (`src/fnameval.cpp`).
2. **Static source checks** — `run_static_checks` (`src/toolchecks.cpp`). A
   one-pass SystemVerilog lexer splits the file into code / code-without-strings
   / comments views, then a denylist of regexes rejects disallowed constructs.
   Matching the right *view* matters: `` `include `` is code, DPI markers live
   inside string literals, and Verilator `lint_off` pragmas live inside comments,
   so a naive "strip the comments and scan" would delete the very gate meant to
   catch them.
3. **Verilator lint** of the submission alone — `run_verilator`.
4. **Interface lint** against the DUT wrapper — `run_interface_lint`, which
   enforces exact pin/width conformance to the required interface.
5. **Yosys synthesis** — `run_yosys` synthesizes the design, checks the cell
   count against the complexity cap, and hands the netlist JSON to
   `check_netlist` (`src/netlist.cpp`) to enforce the resource budget and the
   registered-output rule.

Everything that touches an external tool runs under
[resource limits](src/process.cpp) (wall/CPU time, output size, address space)
so a hostile or runaway submission can't wedge the harness.

## Modes

```
rtlq <directory> [options]        # gate every file in a directory
rtlq <directory> --queue-qualify  # gate, then qualify survivors by simulation
rtlq --match <file.sv> [options]  # single-file development loop
rtlq --arena <qualified_dir>      # head-to-head ranking of 2–8 agents
```

- **Directory / qualify** (`src/qual.cpp`, `src/qualmatch.cpp`). Static-passing
  files are simulated over many seeds. A submission qualifies only if it clears
  the calibrated `qual-v1` thresholds — median PnL, median fills, median
  rejects, and a minimum number of profitable seeds (see `QualProfile` in
  `include/qual.hpp`). Official runs supply hidden seeds via `RTLQ_QUAL_SEEDS` or
  `--seeds-file`; otherwise published practice seeds are used. Each run's trade
  hash lets `--repeat` verify determinism.
- **Match** is a developer-facing single-file mode that prints per-seed metrics
  and a summary — handy while iterating on a strategy.
- **Arena** (`src/arena_match.cpp`) runs 2–8 qualified agents in one shared
  market per seed and ranks them by average normalized rank across seeds (with
  average-rank tie handling and a win-rate column). It refuses to rank on partial
  results: every requested seed must complete.

## Building

You need a C++23 compiler, CMake ≥ 3.20, and Ninja. For the simulation modes to
actually do anything you also need `verilator` and `yosys` on `PATH` (plus a
local `sim/` tree — see below).

```sh
cmake -G Ninja -S . -B build
cmake --build build
./build/rtlq --help
```

### With Nix

A flake is provided. `nix develop` drops you into a dev shell with the full
toolchain (CMake, Ninja, clang tooling, Verilator, Yosys); `nix build` produces
a `rtlq` wrapped so the runtime tools are on its `PATH`.

## Bringing your own simulator

`rtlq` locates its simulator sources at runtime via `resolve_sim_dir()`
(`src/simdir.cpp`): it checks `$RTLQUERY_SIM_DIR`, then `../share/rtlquery/sim`
relative to the binary, then a compiled-in dev path. A directory qualifies as a
sim tree when it contains at least `qualification_dut.sv`, `qual_sim_main.cpp`,
and `exchange.cpp`; the arena additionally compiles `arena_exchange.cpp`,
`arena_main.cpp`, and includes `arena_agent.hpp`.

If you drop a `sim/` directory implementing that contract at the repository root,
`CMakeLists.txt` automatically wires it up as the development sim path and
installs it next to the binary, making the qualify/match/arena modes runnable.

## Repository layout

```
include/   public headers for each subsystem
src/        harness implementation (gates, qualification, arena, ranking)
CMakeLists.txt   builds the rtlq binary
flake.nix        Nix dev shell + package
blank_starter.sv the submission template and interface contract
```

## License

[MIT](LICENSE).
