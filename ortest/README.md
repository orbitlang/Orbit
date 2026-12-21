# `ortest/` — acceptance & regression suites

Reusable `.orb` feature tests, grouped by topic, run on every build of the
interpreter — especially before a production build. `ortest/run.sh` is the gate:
**all suites must be green to ship.**

```sh
# rebuild the compiler first, then:
ortest/run.sh              # run every topic
ortest/run.sh regalloc     # run a single topic
```

The runner decides pass/fail from each suite's exit code and output, so it is
robust to bytecode-dump noise on stdout. Exit 0 = all green. It locates the
build tree on its own (`ORBIT_BUILD_DIR`, else the first of `build/dev`,
`build/debug`, `build/release`, `cmake-build-debug` holding a built
`bin/Orbit`); `ctest --preset <preset>` runs it as the `ortest` test.

## `ortest/` vs the tracker's `poc/`

Two directories, two roles — keep them distinct:

- **`poc/` in [orbit-issuelog](https://github.com/orbitlang/orbit-issuelog)**:
  bug *reproducers*, one file per tracked finding ID (`ir/ir-003-…`).
  Answers *"did a known bug come back?"*. Indexed and governed by that
  repository.
- **`ortest/`** — broad *feature / acceptance* suites, grouped by subsystem, not
  tied to any bug. Answers *"does feature X still work?"*.

A tiered feature suite does **not** belong under `poc/` (that space is per-ID).
When you fix a bug, its reproducer goes in `poc/`; the general behavior it
touches is exercised here.

## Layout

```
ortest/
  run.sh              # central runner (this is the release gate)
  <topic>/            # one folder per subsystem
    NN_name.orb       # a self-contained suite
```

Current topics: `regalloc/` (register allocator, tiers `01_variables` …
`05_pressure`, rising in difficulty), `oop/` (class hooks, inheritance, instance
layout, trait C3/MRO), `calls/` (argument passing: defaults, named, rest/spread,
kwargs, methods, currying), `gc/` (the `gc` module: forced collection and
instance reclaim), `typehooks/` (str/eq user hooks), `operators/` (language operators, e.g.
`01_is` for the `is` type test), `generators/` (yield/resume: params, locals
and a held heap object surviving a GC between two yields), `net/` (sockets:
address parsing, the raw `TCPHandle` and `UDPHandle`, and the stdlib
`TCPListener`/`TCPStream`),
`exceptions/` (leaving a try/catch/finally abruptly with break, continue or
return), `decorators/` (`@[...]` on plain functions and on methods), `when/`
(module-level `when` blocks: every declaration form a branch may hold, and the
statements it refuses), `numbers/` (64-bit integers: literals, arithmetic,
bitwise operators and shifts across the I64/U64 boundaries, values refused
where a smaller integer is needed, Number methods, `wrapping_*`).
Add a new subsystem as a new subfolder — the runner picks it up automatically.

A suite that opens sockets binds to `127.0.0.1` port **0** and reads the port
back with `local_addr()`; a fixed port fails on whichever machine happens to be
using it. It also drives both ends from **one fiber**, in the order the kernel
already buffers: connect first (the backlog holds it), then accept; send first
(it has left the sender when it returns), then receive. That keeps a network
suite deterministic without a sleep anywhere in it.

## Writing a suite

Each `.orb` is standalone and declares its expectation in an `# EXPECT:` line
(same directives as the tracker's `poc/`):

| Directive | Passes when |
|---|---|
| `# EXPECT: ok` | compiles and runs cleanly (exit 0) |
| `# EXPECT: error` | fails (exit ≠ 0) |
| `# EXPECT: error: <substr>` | fails **and** output contains `<substr>` |
| `# EXPECT: contains: <substr>` | runs (exit 0) **and** output contains `<substr>` |

The usual form for a behavioral suite is `# EXPECT: contains: ALL TESTS PASSED`:
run a battery of assertions, then print the marker only when every one passed.
The house skeleton (see any existing suite):

```orb
# <one-paragraph description of what the suite covers and why>
#
# EXPECT: contains: ALL TESTS PASSED

import "io"

var fails = 0

func check(name, got, expected) {
    if got == expected {
        io.print("OK   ", name)
    } else {
        io.print("FAIL ", name, "-- got:", got, "expected:", expected)
        fails += 1
    }
}

# ... definitions and check(...) calls, each with a known-good oracle ...

if fails == 0 {
    io.print("ALL TESTS PASSED")
} else {
    io.print(fails, "TEST(S) FAILED")
}
```

Conventions:

- **English comments**, a header paragraph stating what the suite covers.
- Assert against **known-good oracles** (compute the expected value by hand),
  not against the interpreter's current output.
- A suite that encodes a fixed bug should note it (which finding, what shape),
  so a future regression is legible; e.g. `regalloc/04_crosscall_results.orb`.
- Mind the [language gotchas in `AGENTS.md`](../AGENTS.md#language-gotchas-when-writing-orb-test-programs):
  `:=` (not `let`) inside functions, reserved type keywords (`u8`, `i32`, `f64`,
  … cannot be identifiers), one statement per line.
