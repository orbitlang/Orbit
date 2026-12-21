# AGENTS.md

Operational guide for AI coding agents working on Orbit. It follows the
[agents.md](https://agents.md) convention and is read by Claude Code, Cursor,
and other agent tooling. Human contributors should read
[`CONTRIBUTING.md`](CONTRIBUTING.md); the two overlap intentionally.

Orbit uses AI agents for documentation, bug finding and regression tests, as the
README's [AI usage disclosure](README.md#ai-usage-disclosure) states.
Agents must follow the directives in this file scrupulously, and a human must
review the work before any pull request is opened. The rules below encode
hard-won gotchas, not bureaucracy.

## The 30-second orientation

Orbit is a programming language implemented in C++17. Main components:

- **Liftoff** (`orbit/liftoff/`): the compiler (scanner → parser → IR →
  register allocation → bytecode).
- **Orbiter** (`orbit/orbiter/`): the runtime, with the register VM (`vm.cpp`),
  instruction set (`opcode.h`), GC (`memory/`), fibers, object model
  (`datatype/`), FFI (`native/`).
- **Gyro**: the asynchronous I/O event loop the VM parks fibers on
  (`orbit/orbiter/evloop.*` is the bridge). It lives in a **separate
  repository** ([`orbitlang/gyro`](https://github.com/orbitlang/gyro)); CMake
  uses an installed package, else a sibling checkout at `../gyro`, else
  fetches it. **Do not edit it from this repository unless explicitly asked.**
- **Stratum** (`lib/stratum/`): vendored memory allocator. **Do not edit
  unless explicitly asked**; it is an upstream dependency.

The grammar of the language is the source of truth for syntax:
[`orbit/liftoff/grammar.ebnf`](orbit/liftoff/grammar.ebnf).

## Build & run

Standard path:

```sh
cmake --preset debug
cmake --build --preset debug
```

Output goes to `build/debug/bin/` (each preset builds into its own
`build/<preset>/`; `ortest/run.sh` finds it on its own, or takes
`ORBIT_BUILD_DIR`). **If `cmake`/`ninja` are not on `PATH`** (common in
sandboxed or IDE-managed environments), invoke the binaries shipped with your
toolchain by their full path, and build the configured directory directly,
for example:

```sh
<path-to>/ninja -C <build-dir>
```

If the project has already been configured (an IDE often creates its own build
directory), reuse that directory rather than reconfiguring from scratch.

Run a script (the stdlib needs `ORBIT_PATH`):

```sh
ORBIT_PATH="$PWD/stdlib" ./build/debug/bin/Orbit script.orb
```

## Language gotchas (when writing `.orb` test programs)

These will bite you if you write Orbit code from intuition:

- **`let` is only valid at module/class/trait scope.** Inside a function body
  use the short declaration `v := expr`. Using `let` in a function aborts the
  compile.
- **`io.print` consumes bytes.** Prefer `b"..."` byte literals for printed
  output in test scripts; mixing string and bytes paths can surprise you.
- Operators that exist: ternary `a ? b : c`, elvis `a ?: b`, nil-coalescing
  `a ?? b`, nil-safe selector `a?.b`, channels `ch <- v` / `<- ch`.
- Atoms are `@Name` (interned); error kinds are atoms.
- `new` constructs class instances: `new Person(b"x")`.

A ready-made register-allocation regression suite lives in the issue tracker,
[orbit-issuelog](https://github.com/orbitlang/orbit-issuelog), at `poc/ir/ir-001-phi-regalloc.orb`.
After **any** change to the IR, the register allocator, or VM stack discipline,
run it and confirm `ALL TESTS PASSED`:

```sh
ORBIT_PATH="$PWD/stdlib" ./build/debug/bin/Orbit ../orbit-issuelog/poc/ir/ir-001-phi-regalloc.orb
```

From the tracker, `python tools/il.py run ir` runs it with every other IR
reproducer.

Broader, difficulty-tiered acceptance suites (grouped by subsystem) live under
[`ortest/`](ortest/); run them all with `ortest/run.sh`. Read
[`ortest/README.md`](ortest/README.md) before adding a test there: it explains
the layout, the `# EXPECT:` directives, and how `ortest/` (feature suites)
differs from the tracker's `poc/` (bug reproducers).

## Where things live

| You want to change… | Look in |
|---|---|
| Lexing | `orbit/liftoff/scanner/` |
| Parsing / AST | `orbit/liftoff/parser/` |
| IR, register allocation, codegen | `orbit/liftoff/ir/` |
| Symbol resolution | `orbit/liftoff/symtable.{h,cpp}` |
| The instruction set | `orbit/orbiter/opcode.h` |
| The interpreter loop | `orbit/orbiter/vm.cpp` |
| Built-in object types | `orbit/orbiter/datatype/` |
| Garbage collector | `orbit/orbiter/memory/` |
| FFI | `orbit/orbiter/native/` |
| Event-loop bridge (fibers <-> Gyro) | `orbit/orbiter/evloop.{h,cpp}`, `orbit/orbiter/module/chrono.cpp` as the reference user |
| Standard library (`.orb`) | `stdlib/` |
| Inspect the AST and scopes the parser builds | `tools/astdump/` (`orbit-astdump file.orb`, see [`tools/README.md`](tools/README.md)) |

## Conventions you must follow

- **C++17**, no new third-party runtime dependencies (Gyro and Stratum are first-party).
- Every source file starts with the project header
  (`// This source file is part of the Orbit project. // Licensed under the
  Apache License v2.0`).
- Managed memory goes through the runtime allocators / GC tracking
  (`MakeObject`, `IsolateAllocator`, `O_GC_TRACK_RETURN`, …), never raw
  `new`/`delete` for managed objects.
- Follow the **Google C++ Style Guide** for naming and layout.
- Document native code with **Doxygen**-format comments; runtime-method
  docstrings follow [`docs/documentation-guide.md`](docs/documentation-guide.md). All docs in **English**.
- **Angular commit convention** for commit messages (see `CONTRIBUTING.md`).
  A code change an agent helped produce (a fix it found and suggested, code it
  wrote) ends with an `Assisted-by: AGENT_NAME:MODEL_VERSION` trailer, never
  `Co-authored-by` or `Signed-off-by`. Documentation and tests need none.
- **AI disclosure.** A source file with code an agent wrote carries a notice
  at the top, right after the license header, naming the agent (see the
  [AI usage disclosure](README.md#ai-usage-disclosure) and
  `tools/astdump/astdump.cpp`). Documentation and regression tests need no
  per-file notice.
- Adding an opcode: append it at the **tail** of the `OPCode` enum in
  `opcode.h` to avoid renumbering existing bytecode, add its string to
  `OPCODE_STRINGS`, implement the `TARGET_OP` case in `vm.cpp`, and wire
  codegen in `orbit/liftoff/codegen.cpp`.

## When the instruction encoding matters

Opcode bit-field layouts are documented inline next to each entry in
`opcode.h`. The VM decoder (`vm.cpp`) and the codegen emitter
(`codegen.cpp`) must agree on field widths: a mismatch is a silent
miscompile, not a crash. When touching jumps/encodings, verify both sides and
re-run `ir-001-phi-regalloc.orb` from the issue tracker.

## Working norms for agents

- **Verify, don't assume.** Read the actual code before asserting how it
  behaves; the architecture moves faster than any summary.
- **Report faithfully.** If a build or test fails, say so with the output. Do
  not claim something works that you have not run.
- **Stay in scope.** Make the requested change; flag unrelated issues
  separately rather than fixing them inline.
- **Don't commit or push unless asked.** Branch off `main` if you do.
- **Confirm before destructive or hard-to-reverse actions** (deletes,
  history rewrites, anything outward-facing).
- **Update docs/tests** affected by your change in the same pass.

## Tracked state & known issues

- **Project issue tracker: [orbit-issuelog](https://github.com/orbitlang/orbit-issuelog),**
  a separate repository. Bugs, defects, and known issues are tracked component by
  component there, each with a stable ID, severity, and status, plus runnable
  regression PoCs under its `poc/`. **Read its `GUIDE.md` before filing or
  updating an issue.** Clone it next to this checkout and point it here with
  `python tools/il.py target ../orbit`. When you find or fix a defect, record
  it there in the same pass.
- **Acceptance & regression suites: [`ortest/`](ortest/).** Difficulty-tiered
  feature tests grouped by subsystem, run as a release gate via `ortest/run.sh`
  (all green to ship). **Read [`ortest/README.md`](ortest/README.md) before
  adding one**: it covers the layout, the `# EXPECT:` directives, and the
  `ortest/` (features) vs tracker `poc/` (bug reproducers) split. Update the
  relevant suite in the same pass as any change to the compiler or VM.
- Stdlib design & layering: [`stdlib/README.md`](stdlib/README.md).
