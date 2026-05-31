# Analysis: corrupt XMP namespace URLs (issue #21192)

Bug: <https://github.com/darktable-org/darktable/issues/21192>
Reproducer: [`repro.cpp`](./repro.cpp) · build/run notes in [`README.md`](./README.md)

## Symptom

darktable intermittently writes corrupt namespace declarations into `.xmp`
sidecar files. Reported examples:

```
xmlns:xmpMM="http://ns.adobe.com/xap/1.0/mm/"  ->  "(ttp://ns.adobe.com/xap/1.0/mm/"
xmlns:xmp="http://ns.adobe.com/xap/1.0/"       ->  "http://ns.abobe.com/xap/1.0/"
```

Reporter environment: darktable 5.4.1, macOS Tahoe 26.4.1, Mac Mini M4 Pro and
MacBook Pro M1, OpenCL enabled. The corruption appears during *editing* (not
import), inconsistently across the library. Files remain readable; an
associated timestamp is also rewritten.

The corrupted bytes are not clean single-bit flips (`h`→`(` clears one bit, but
`d`→`b` changes two), which argues against ECC/hardware bit-rot and points at a
software memory-safety problem.

## Hypothesis

A **data race on Exiv2's process-global XMP namespace registry**.

All Exiv2 access in `src/common/exif.cc` is meant to be serialised by a single
mutex, `darktable.exiv2_threadsafe`, wrapped by the RAII `Lock` class
(`exif.cc:386`). The locking is **asymmetric**:

- **Write paths hold the lock for their whole body**, including
  `XmpParser::decode()`/`encode()`:
  - `dt_exif_xmp_write`        — `exif.cc:6039` (lock at top, held through encode at `:6082`)
  - `dt_exif_xmp_read_string`  — `exif.cc:5375`

- **The read path drops the lock early.** `dt_exif_xmp_read` (`exif.cc:4036`)
  holds it only for `read_metadata_threadsafe(image)` (`exif.cc:4053`, a scoped
  `{ Lock; readMetadata(); }`), then operates unlocked from `exif.cc:4054`
  onward — hundreds of `xmpData.findKey(Exiv2::XmpKey("..."))` lookups plus
  `_exif_decode_xmp_data()`. Each `Exiv2::XmpKey("Xmp.<prefix>.<name>")`
  construction reads the global namespace registry.

Meanwhile `XmpParser::decode()` on a writer thread *mutates* that same global
registry (it registers namespaces found in the packet). Read-vs-write on shared
global state with no happens-before is undefined behaviour, observed as
clobbered namespace-URL bytes.

Underlying API misuse: `exif.cc:6229` calls `Exiv2::XmpParser::initialize()`
with **no lock callback**. Per Exiv2's own docs (`xmp_exiv2.hpp:334-342`), the
registry is only thread-safe "if used with suitable additional locking
parameters" — i.e. an `XmpLockFct` must be passed to `initialize()`. darktable
instead relies solely on its own mutex, which the read path doesn't fully hold.

The read and write paths plausibly overlap during normal use: editing triggers
sidecar writes (`dt_image_synch_xmp` → `dt_exif_xmp_write`), while background
threads read other images' XMP for thumbnails / the image cache
(`dt_exif_xmp_read`, e.g. `image.c:1794`, `image.c:2050`, `history.c:190`).

## Evidence status — what is proven vs. inferred

This is a **strong, well-corroborated hypothesis with a demonstrated failure
mechanism and a confirmed code defect**. It is **not** proven to be the cause of
this specific report.

### Proven (facts)

1. **Exiv2's global XMP state is not thread-safe under darktable's usage
   pattern.** Demonstrated, not argued: under
   `valgrind --tool=helgrind --default-suppressions=no`, [`repro.cpp`](./repro.cpp)
   produces thousands of `Possible data race` reports whose stacks are exactly
   the two darktable call sites:
   - read  by reader thread: `XmpKey::XmpKey` → `decomposeKey` → `XmpProperties::ns`
   - write by writer thread: `XmpProperties::registerNs` / `unregisterNs`

   A no-lock variant (multiple threads in `encode`/`decode`) **segfaults**, and
   Exiv2 emits `XMP Toolkit error 101: Unknown schema namespace prefix`.
   (Caveat: tested on x86-64 Linux with Exiv2 0.27.6 + g++ 13, not the
   reporter's exact build.)
2. **darktable's locking is asymmetric / incomplete**, as described above —
   verifiable directly in `src/common/exif.cc`.
3. **`XmpParser::initialize()` is called without a lock callback**
   (`exif.cc:6229`).

### Inferred / not yet proven (gaps)

1. The symptom has **not been reproduced inside darktable itself**. The repro
   models darktable's pattern; it does not run darktable.
2. The repro produced a **crash and race reports, not the specific
   byte-flip-in-a-URL symptom** (plain runs report `corruptions=0`). Same root
   unsafety, but the exact non-fatal corruption was not reproduced.
3. It is **not verified that the two paths actually overlap at runtime** on the
   reporter's workflow; darktable's job scheduler could in principle serialise
   XMP I/O in ways not yet traced.
4. The **macOS Exiv2 version is unknown**. Exiv2 0.27.6 has an internal
   `rwLock_` on `XmpProperties`, so the registry race may be partly mitigated
   there; the real symptom might originate in the Adobe XMPCore namespace table
   (behind `encode`/`decode`), a slightly different path. That table is
   unprotected in every version because no `XmpLockFct` is supplied.

### Strongest single piece of corroboration

*Which* bytes are corrupted. The damage lands in the namespace **URI strings**
(`http://ns.adobe.com/...`), which live only in Exiv2's long-lived global/static
registry — not in the user's own metadata values. Random heap corruption or a
plain logic bug would be far more likely to hit the variable user data.
Corruption concentrated in the shared global static strings is a genuine
fingerprint of a race on that exact global.

### Calibrated confidence

- That this is a real, fixable bug worth addressing: ~certain.
- That it is *the* cause of #21192: ~70-75%.

## Alternatives considered

- **Hardware / ECC bit-rot** — unlikely: two different machines, and the
  corruptions are not clean single-bit flips.
- **External file-provider / iCloud sync corruption on macOS Tahoe** —
  **ruled out by the reporter**: nothing syncs these directories except manual
  `git`.
- **A single-threaded Exiv2 bug, or a macOS-specific Exiv2 build bug** — not
  excluded, but less consistent with the "intermittent, during editing"
  pattern than a race.

## Is it macOS-specific?

No — the defect is platform-independent (reproduced on x86-64 Linux). But it is
far more *visible* on Apple Silicon, which is why the reporter hits it on M1/M4:

- **Weak memory ordering.** arm64 is weakly ordered; x86-64 is effectively TSO.
  Many data races that are benign-in-practice on x86 (stores become visible in
  program order) produce torn/stale reads on arm64. A race that "never" shows on
  x86 Linux can surface routinely on an M-series Mac.
- **Allocator.** Whether a racing write lands as a survivable byte-flip (the
  reported symptom) or a crash depends on heap layout; macOS `libmalloc` differs
  from glibc.
- **Bundled Exiv2 / scheduling / core count** further shift the odds.

## What would convert hypothesis → proof

In rough order of strength:

1. Reproduce the symptom **in darktable under TSan/Helgrind** (build with
   `-fsanitize=thread`; edit an image while thumbnails load) and observe a
   corrupt `.xmp` plus a race report naming `exif.cc:4054+` vs the write encode.
2. **Apply a fix and show the symptom disappears** under a stress workflow.
3. Confirm the macOS Exiv2 version and which table feeds the output URLs.
4. Reproduce the exact byte-flip in the standalone harness (longer runs / more
   threads / arm64), not just the crash.

## Suggested fixes

1. **Pass a lock callback to `Exiv2::XmpParser::initialize()`** (`exif.cc:6229`).
   This is Exiv2's intended mechanism and makes the registry self-synchronising
   regardless of darktable's own locking. Smaller and more robust.
2. **Hold `exiv2_threadsafe` for the whole of `dt_exif_xmp_read`** (move the
   `Lock` to the top of the `try` at `exif.cc:4048`), matching the write paths.

Doing both is reasonable: (1) closes the API-level hole; (2) keeps darktable's
own access consistent.
