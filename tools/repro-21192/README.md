# Reproducer for issue #21192 — corrupt XMP namespace URLs

Bug: <https://github.com/darktable-org/darktable/issues/21192>

darktable sometimes writes corrupt namespace declarations into `.xmp` sidecars,
e.g.

```
xmlns:xmpMM="http://ns.adobe.com/xap/1.0/mm/"   ->   "(ttp://ns.adobe.com/xap/1.0/mm/"
xmlns:xmp="http://ns.adobe.com/xap/1.0/"        ->   "http://ns.abobe.com/xap/1.0/"
```

## Reproducers

- [`poison.cpp`](./poison.cpp) — the **primary, proven** mechanism: reading one
  file with a corrupt namespace URI poisons Exiv2's process-global registry, and
  darktable then writes the corruption into other, unrelated sidecars.
  Deterministic, single-threaded, no race required. **Start here.**
- [`heal.cpp`](./heal.cpp) — recovery behaviour: a poisoned registry does **not**
  self-heal when a good file is read (only a restart resets it), but an explicit
  `registerNs(canonical, prefix)` does — the basis of the fix.
- [`repro.cpp`](./repro.cpp) — a data race on the same global registry (a
  separate, real defect; a candidate "patient zero" for how the first corrupt
  byte ever appears). Detected deterministically under Helgrind.

See [`ANALYSIS.md`](./ANALYSIS.md) for the full writeup and how the propagation
finding reframed the original race hypothesis.

## Root cause (summary)

The corruption spreads via a **process-global poisoning** of Exiv2's XMP
namespace registry; a **data race** on that same registry is a separate defect
and a possible origin of the first corrupt byte.

- All Exiv2 access in `src/common/exif.cc` is meant to be serialised by one
  mutex, `darktable.exiv2_threadsafe` (the RAII `Lock` class).
- The **write** paths (`dt_exif_xmp_write`, `dt_exif_xmp_read_string`) hold that
  lock for their whole body, including `XmpParser::encode()`/`decode()`.
- The **read** path (`dt_exif_xmp_read`) holds it only for `readMetadata()`,
  then drops it and does hundreds of unsynchronised `Exiv2::XmpKey("...")`
  lookups, each of which reads the same global registry.
- `XmpParser::decode()` (on a writer thread) *mutates* that registry by
  registering namespaces found in the packet.

Read-vs-write on shared global state with no happens-before ⇒ undefined
behaviour ⇒ the clobbered URL bytes above.

Underlying API misuse: `src/common/exif.cc` calls
`Exiv2::XmpParser::initialize()` with **no lock callback**. Per Exiv2's docs
(`xmp_exiv2.hpp`), the namespace registry is only thread-safe "if used with
suitable additional locking parameters", i.e. you must pass an `XmpLockFct` to
`initialize()`.

## Build

```sh
g++ -O1 -g repro.cpp $(pkg-config --cflags --libs exiv2) -lpthread -o repro
```

## Run

Deterministic proof (recommended) — race detector that sees inside libexiv2:

```sh
valgrind --tool=helgrind --default-suppressions=no ./repro 300
```

Expect thousands of `Possible data race` reports whose stacks are exactly the
two darktable call sites:

```
read  by thread #N:  Exiv2::XmpKey::XmpKey -> decomposeKey -> XmpProperties::ns
write by thread #M:  Exiv2::XmpProperties::registerNs / unregisterNs
```

Plain run (visible URL corruption is rare/probabilistic — may print
`corruptions=0` yet still be racy):

```sh
./repro 8000
```

## Is this macOS-specific?

**No — the defect is platform-independent.** It was reproduced on x86-64 Linux
(Exiv2 0.27.6, g++ 13): Helgrind flags the race deterministically, and a
no-lock variant segfaults outright.

**But it is far more *visible* on Apple Silicon**, which is why the reporter
hits it on M1 / M4 Macs:

- **Weak memory ordering.** arm64 is a weakly-ordered architecture; x86-64 is
  effectively TSO (strongly ordered). Many data races that are benign-in-
  practice on x86 (stores become visible in program order) produce torn/stale
  reads on arm64. A race that "never" shows on x86 Linux can surface routinely
  on an M-series Mac.
- **Allocator behaviour.** Whether a racing write lands as a survivable byte
  flip (the reported symptom) or a crash depends on heap layout; macOS
  `libmalloc` and glibc differ.
- **Which Exiv2 is linked.** The macOS build bundles its own Exiv2; internal
  locking of `XmpProperties` differs across 0.27/0.28, but the Adobe XMPCore
  namespace table behind `encode`/`decode` is unprotected regardless because no
  `XmpLockFct` is supplied.
- **Thread scheduling / core counts** on the M4 Pro widen the race window.

So: same bug everywhere, just much more likely to be *observed* on Apple
Silicon.

## Suggested fixes

1. Pass a lock callback to `Exiv2::XmpParser::initialize()` (the Exiv2-intended
   fix; makes the registry self-synchronising). **Smaller, more robust.**
2. Hold `exiv2_threadsafe` for the whole of `dt_exif_xmp_read`, matching the
   write paths.
