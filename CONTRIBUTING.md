# Contributing to Orbit

Thanks for your interest in contributing to Orbit. The language is in early
alpha and under active development; the contribution process is intentionally
lightweight, and a few conventions keep the codebase coherent as it grows.

> If you are an **AI agent** (or driving one), read this file *and*
> [`AGENTS.md`](AGENTS.md). `AGENTS.md` contains the operational rules an agent
> needs; this file covers the human-facing process.

## Ground rules

- **Open an issue before a large change.** For anything beyond a small fix,
  describe the problem and the intended approach first. The architecture is
  still moving and a quick conversation saves rework.
- **Keep changes focused.** One logical change per pull request. If you spot an
  unrelated issue while working, note it separately rather than bundling it in.
- **Don't break the build.** Every PR must compile cleanly and, where relevant,
  pass the test suite.
- **Match the surrounding style.** Read the neighbouring code and mirror its
  naming, comment density, and idioms rather than importing a different style.

## Project structure

See the [repository layout](README.md#repository-layout) in the README. The main components are:

- **Liftoff** (`orbit/liftoff/`): the compiler.
- **Orbiter** (`orbit/orbiter/`): the runtime and VM.
- **Gyro** ([`orbitlang/gyro`](https://github.com/orbitlang/gyro)): the
  asynchronous I/O event loop, a companion repository resolved by CMake
  (installed package, `../gyro` sibling checkout, or fetched).
- **Stratum** (`lib/stratum/`): the vendored allocator.

## Building & testing

```sh
cmake --preset debug
cmake --build --preset debug
```

The `Orbit` binary lands in `build/debug/bin/` (presets: `debug`, `release`,
`asan`, `tsan`, each in its own `build/<preset>/`). To run a script against
the bundled standard library:

```sh
ORBIT_PATH="$PWD/stdlib" ./build/debug/bin/Orbit your_script.orb
```

`ctest --preset debug` runs the `.orb` suite `ortest`, the release gate. The
GoogleTest target under [`test/`](test/) is a scaffold only (`ORBIT_BUILD_UNIT_TESTS=ON`): it has no
valid tests yet, so don't rely on it.

When you change the **compiler IR or register allocator**, run the bytecode
regression script and confirm it still prints `ALL TESTS PASSED`:

```sh
ORBIT_PATH="$PWD/stdlib" ./build/debug/bin/Orbit ../orbit-issuelog/poc/ir/ir-001-phi-regalloc.orb
```

That script lives in the issue tracker's regression suite (see "Tracking
issues" below); after a rebuild, `python tools/il.py run` there re-runs every
reproducer at once.

## Coding conventions

### C++ (engine code)

- **C++17** (MSVC builds in C++20). No new third-party runtime dependencies
  (Gyro and Stratum are first-party).
- Follow the **Google C++ Style Guide** for naming and layout, and keep the
  existing file header (`// This source file is part of the Orbit project. //
  Licensed under the Apache License v2.0`).
- Memory goes through the runtime's allocators (`IsolateAllocator`,
  `MakeObject`, GC tracking), never raw `new`/`delete` for managed objects.
- Document native code with **Doxygen**-format comments; runtime-method
  docstrings follow the conventions in [`docs/documentation-guide.md`](docs/documentation-guide.md).
- Prefer `assert`-backed invariants in hot paths; surface real errors through
  the panic/error machinery, not `assert(false)` in user-reachable paths.

### Orbit (`.orb` standard library)

- Follow [`stdlib/README.md`](stdlib/README.md): pick the lightest layer
  (pure Orbit > `native func` > `::orbit::*` builtin), and keep the public
  surface small.
- `snake_case` for functions/variables, `PascalCase` for types/error kinds,
  `SCREAMING_SNAKE_CASE` for constants.
- Docstring every `pub` symbol.

### Commits

This repo uses the **Angular commit convention**:

```
<type>(<scope>): <summary>

type  = fix | feat | refactor | docs | test | chore | perf
scope = scanner | parser | ir | linearscan | vm | gc | runtime | stdlib | …
```

Examples from history:

```
fix(scanner): enhance buffer management and capacity handling
feat(vm): add MOV opcode for phi edge copies
```

Keep the summary in the imperative mood and under ~72 characters.

#### AI assistance

When an AI tool helped produce a code change, by finding the defect and
suggesting the fix or by writing part of the code, end the message with an
`Assisted-by` trailer, the convention the Linux kernel and Fedora use:

```
fix(list): resolve LIST-001 empty list equality

Assisted-by: Claude Code:claude-opus-5-5
```

Commits that only add or update documentation or tests need no trailer: the
[AI usage disclosure](README.md#ai-usage-disclosure) already covers them.

The form is `Assisted-by: AGENT_NAME:MODEL_VERSION`: the tool or agent, then
the exact model. Add one trailer per tool, and say the same in the pull request
description. Never credit an AI tool with `Co-authored-by` or `Signed-off-by`:
those trailers name the people who answer for the change.

## Pull requests

1. Branch off `main`.
2. Make your change; keep it focused and compiling.
3. Update docs/tests affected by the change.
4. Open the PR with a clear description of *what* and *why*. Link the issue if
   there is one.

## Reporting bugs

Open an issue with:

- What you ran (the `.orb` snippet or command, ideally minimal).
- What you expected vs. what happened.
- Platform, compiler, and build type.

## Tracking issues

Bugs, defects, and known issues are tracked in a separate repository,
[orbit-issuelog](https://github.com/orbitlang/orbit-issuelog): one Markdown
file per component, each finding with a stable ID, severity, and status, and
most with a runnable reproducer, so the set doubles as a regression suite. Clone it next to this checkout; its
`README.md` and `GUIDE.md` explain the setup and the format.

## License

By contributing, you agree that your contributions are licensed under the
project's [Apache License 2.0](LICENSE).
