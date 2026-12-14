# list — bug report

**Component:** `orbit/orbiter/datatype/list.cpp` (List objects, type ops) · **ID prefix:** `LIST`
**PoCs:** [`poc/list/`](poc/list/) · **Last reviewed:** 2026-12-12
**Status:** OPEN · PARTIAL · FIXED · WONTFIX — see [GUIDE.md](GUIDE.md).

---

## LIST-001 — Two empty Lists are not always equal: `ListEqual` leaves its result unset
**Severity:** Medium (silent wrong result: `[] == []` is false now and then) · **Status:** OPEN · **Location:** `orbit/orbiter/datatype/list.cpp:96` (`ListEqual`)

`ListEqual` sets `out` when the two Lists are the same object, when either is
not a List, when the lengths differ, and from `Equal` on each pair of elements.
Two distinct Lists of the same length with no element reach the end of the loop
without any of these, and it returns `true` with `out` untouched: the caller
reads a `bool` it never set.

```orbit
[] == []        // false now and then: 10 of 300 in a loop, 1000 of 1000 in another
```

`TupleEqual`, `DictEqual` and `SetEqual` end with `out = true;` after their
loops; `ListEqual` lacks it.

**Found** while refactoring the call binder: checks comparing empty Lists
failed intermittently.

**PoC:** [`poc/list/list-001.orb`](poc/list/list-001.orb)
*(confirmed live: the two controls pass, 1000 of 1000 comparisons of empty
Lists are false)*. Fix verified by probe: with the line added the PoC passes.

**Fix (suggested):** `out = true;` after the loop, as the other containers do.
