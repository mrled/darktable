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

## UPDATE — primary mechanism is PROPAGATION (proven), not the race

A later finding reframes this analysis. The reporter discovered the same
corrupt namespace URIs in JPEGs downloaded **before darktable ever opened
them**, i.e. the corruption pre-existed in foreign files.

This is reproduced deterministically by [`poison.cpp`](./poison.cpp):

1. Exiv2's XMP namespace registry is **process-global**.
2. `XmpParser::decode()` treats the namespace **prefix** as authoritative: when
   it parses a packet declaring e.g. `xmlns:xmp="(ttp://ns.adobe.com/xap/1.0/"`,
   it **overwrites** the global URI for prefix `xmp` with the corrupt string —
   returning success (`rc=0`) and emitting **no warning**.
3. Every subsequent `XmpParser::encode()` in the process then serialises the
   poisoned URI. A brand-new, unrelated record is written out with the corrupt
   `xmlns:xmp`/`xmlns:xmpMM`.

So reading **one** poisoned file contaminates the whole long-lived darktable
process, and **darktable then stamps the corruption into every sidecar it
writes for the rest of the session** (until restart). On the read side this is
`dt_exif_xmp_read` / `readMetadata`; on the write side `dt_exif_xmp_write`
(`exif.cc:6082`). This is single-threaded and 100% reproducible — **no data
race required.**

This explains the report more completely than the race:

- "Editing flips a correct sidecar to incorrect" — a poisoned file was read
  earlier in the session (import/thumbnailing the photographer's JPEGs), so
  writing any photo's sidecar now emits the bad namespace.
- Identical corruption across many files — all copies of one poisoned global
  entry.
- Intermittent across the library — depends on session ordering (was a poisoned
  file read before a given file was written?).
- Import alone doesn't trigger it, editing does — reading poisons, writing
  spreads.
- The downloaded JPEGs already had it — the photographer's pipeline (very likely
  another Exiv2/XMP-toolkit tool) was poisoned the same way.

There are therefore two distinct phenomena:

- **Propagation (the epidemic): PROVEN, deterministic** — the dominant cause and
  the reason darktable "infects" other files. Not darktable-specific code, but
  darktable's long-lived process makes it an effective spreader.
- **Origin (patient zero): still open** — some random event first introduced a
  corrupt namespace byte upstream. The data race below is a plausible
  patient-zero mechanism but is **not required** to explain the reporter's case,
  whose patient zero arrived in the downloaded JPEGs.

### Registry recovery: it does NOT self-heal ([`heal.cpp`](./heal.cpp))

Once poisoned, reading a *correct* file afterwards does **not** restore the
registry: the canonical URI is already a "known" namespace, so `decode()`
doesn't re-register it, and the poisoned runtime override persists. Only
restarting the process resets it to the built-in defaults. (The asymmetry — a
bad URI overwrites the default, but a good URI doesn't overwrite the bad one —
is itself a sign of fragile registry handling.)

An explicit `registerNs(canonical, prefix)` *does* heal it, which is the basis
of the darktable-side fix below.

Operational consequence: re-importing good copies will not undo a poisoned
session; you must fix/quarantine the bad source files and restart darktable.

### Implemented fix (this branch)

`src/common/exif.cc`:

- `_xmp_snapshot_known_namespaces()` captures the canonical prefix→URI map
  (via `Exiv2::XmpProperties::registeredNamespaces`, 68 entries) once at the end
  of `dt_exif_init()`, before any third-party XMP has been read.
- `_xmp_repair_known_namespaces()` re-asserts that snapshot (guarded so it only
  re-registers a prefix whose URI actually drifted, avoiding log noise on the
  clean path).
- It is called, under the exiv2 lock, immediately before darktable builds and
  serialises its XMP in the two sidecar-writing paths: `dt_exif_xmp_write` and
  `dt_exif_xmp_read_string`.

Validated standalone against Exiv2 0.27.6: after reading poisoned packets, every
subsequent write is clean; the clean path produces no warnings.

Scope / limitations:
- Repairs the namespaces darktable itself emits. Properties merely *passed
  through* from an already-corrupt source file remain bound to whatever URI they
  were decoded under (an Exiv2-level concern).
- The export-embedding path (`dt_exif_xmp_attach_export`) is not yet covered;
  its surrounding exiv2 locking is also incomplete and wants a separate look.
- Does not address the data race below; the two fixes are complementary.

The remainder of this document describes the data-race investigation, which
remains a real, separate defect (and a candidate origin), now demoted from
"primary cause" to "possible patient zero".

## Hypothesis (data race — secondary / possible origin)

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

- That the **propagation/poisoning** mechanism is real and is how darktable
  spreads the corruption: ~certain (proven by `poison.cpp`).
- That **propagation** is the dominant cause of #21192 as reported: high (~90%).
- That the **data race** is involved in the reporter's specific case: low —
  their patient zero came from foreign files; the race is at most the upstream
  origin.
- That the data race is nonetheless a real, fixable defect: ~certain.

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

### For propagation (primary)

The core problem: reading foreign XMP can silently overwrite the global URIs of
well-known prefixes, and darktable then writes those out. Candidate defenses
(darktable-side, since the upstream behaviour is Exiv2/XMP-toolkit's):

1. **Re-assert canonical URIs for the standard prefixes darktable emits**
   (`xmp`, `xmpMM`, `dc`, `exif`, ...) immediately before each `encode()` in the
   write paths (`dt_exif_xmp_write`, `dt_exif_xmp_read_string`), via
   `XmpProperties::registerNs(canonical_uri, prefix)`. Prevents a poisoned
   registry from leaking into written files.
2. **Validate/scrub namespace URIs after decoding foreign data**, and refuse to
   adopt a malformed URI for a known prefix (reject obviously broken schemes
   such as a URI not starting with a valid scheme, or a known-prefix URI that
   differs from the canonical one).
3. **Report upstream to Exiv2**: silently overwriting a registered standard
   namespace's URI from file content (no validation, no warning) is the root
   enabler; an option to keep registered namespaces immutable, or to warn,
   would help.

### For the data race (secondary, still worth fixing)

4. **Pass a lock callback to `Exiv2::XmpParser::initialize()`** (`exif.cc:6229`).
   Exiv2's intended mechanism; makes the registry self-synchronising regardless
   of darktable's own locking.
5. **Hold `exiv2_threadsafe` for the whole of `dt_exif_xmp_read`** (move the
   `Lock` to the top of the `try` at `exif.cc:4048`), matching the write paths.

Note that fix (1) also incidentally protects against a race-poisoned registry,
making it attractive as a single defensive change.
