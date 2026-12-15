# list — bug report

**Component:** `orbit/orbiter/datatype/list.cpp` (List objects, type ops) · **ID prefix:** `LIST`
**PoCs:** [`poc/list/`](poc/list/) · **Last reviewed:** 2026-12-15
**Status:** OPEN · PARTIAL · FIXED · WONTFIX — see [GUIDE.md](GUIDE.md).

---

## LIST-001 — Two empty Lists are not always equal: `ListEqual` leaves its result unset
**Severity:** Medium (silent wrong result: `[] == []` is false now and then) · **Status:** FIXED (2026-12-15) · **Location:** `orbit/orbiter/datatype/list.cpp:135` (`ListEqual`)

**Fix verified (confirmed live).** `ListEqual` ends with `out = true;` after the
element loop, as `TupleEqual`, `DictEqual` and `SetEqual` do, so two distinct
Lists of the same length whose elements are all equal (none, for two empty
Lists) compare equal:

```cpp
    for (MSize i = 0; i < l->length; i++) {
        if (!Equal(l->objects[i], r->objects[i], out))
            return false;

        if (!out)
            return true;
    }

    out = true;

    return true;
```

**PoC:** [`poc/list/list-001.orb`](poc/list/list-001.orb).

<details><summary>Original report</summary>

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

</details>
