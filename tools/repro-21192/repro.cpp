// Minimal standalone reproducer for darktable bug #21192
// "Sometimes XMP files are updated with corrupt values"
// https://github.com/darktable-org/darktable/issues/21192
//
// ---------------------------------------------------------------------------
// What this demonstrates
// ---------------------------------------------------------------------------
// The corruption (e.g. xmlns:xmp="http://ns.adobe.com/xap/1.0/" being written
// out as "(ttp://..." or "http://ns.abobe.com/...") is a DATA RACE on Exiv2's
// process-global XMP namespace state, not a bug in any single darktable
// function.
//
// darktable serialises all of its Exiv2 access through one mutex
// (darktable.exiv2_threadsafe, wrapped by the RAII `Lock` class in
// src/common/exif.cc). The write paths hold it for their whole body:
//
//     dt_exif_xmp_write       src/common/exif.cc  (Lock at top, held through
//                                                   XmpParser::encode())
//     dt_exif_xmp_read_string src/common/exif.cc  (likewise)
//
// but the READ path drops it immediately after readMetadata() and then does
// hundreds of unsynchronised global-registry lookups:
//
//     dt_exif_xmp_read        src/common/exif.cc
//         read_metadata_threadsafe(image);          // { Lock; readMetadata; } <- lock released here
//         Exiv2::XmpData &xmpData = image->xmpData();// from here on: NO lock
//         ... xmpData.findKey(Exiv2::XmpKey("Xmp.darktable.xmp_version")) ...
//         ... _exif_decode_xmp_data(...) ...         // more XmpKey() lookups
//
// Each Exiv2::XmpKey("Xmp.<prefix>.<name>") construction reads Exiv2's global
// namespace registry. Meanwhile a write on another thread calls
// XmpParser::decode(), which registers namespaces found in the packet and
// mutates that same global registry. Read-vs-write on shared state with no
// happens-before == undefined behaviour, observed as clobbered namespace URL
// bytes in the written .xmp.
//
// Root cause: src/common/exif.cc calls Exiv2::XmpParser::initialize() with NO
// lock callback. Per Exiv2's own docs (xmp_exiv2.hpp), the namespace registry
// is only serialised "if used with suitable additional locking parameters",
// i.e. you must pass an XmpLockFct to initialize(). darktable relies solely on
// its own mutex instead -- and the read path above doesn't hold it.
//
// ---------------------------------------------------------------------------
// This program models exactly that asymmetry:
//   * writer thread: takes a mutex (== exiv2_threadsafe), then decode()+encode()
//   * reader thread: takes NO lock, just constructs XmpKey() like the read path
// so the two threads race on Exiv2's global registry the same way darktable's
// write and read paths do.
//
// ---------------------------------------------------------------------------
// Build & run
// ---------------------------------------------------------------------------
//   g++ -O1 -g repro.cpp $(pkg-config --cflags --libs exiv2) -lpthread -o repro
//
// 1) Deterministic proof of the race (recommended) -- run under Helgrind with
//    default suppressions disabled and look at the racing stacks:
//
//      valgrind --tool=helgrind --default-suppressions=no ./repro 300
//
//    Expect thousands of "Possible data race" reports whose stacks are exactly:
//      read  by thread #N:  XmpKey::XmpKey -> decomposeKey -> XmpProperties::ns
//      write by thread #M:  XmpProperties::registerNs / unregisterNs
//
// 2) Plain run -- visible URL corruption is rare/probabilistic (and very
//    platform-dependent; see the macOS / Apple-Silicon note in README.md),
//    so a plain run may print "corruptions=0" yet still be racy:
//
//      ./repro 8000
//
// Tested with Exiv2 0.27.6 and g++ 13 on x86-64 Linux: Helgrind reports the
// race deterministically there, which already shows the defect is NOT
// macOS-specific (see README.md for why it is nonetheless far more *visible*
// on Apple Silicon).

#include <exiv2/exiv2.hpp>
#include <atomic>
#include <thread>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <string>

static std::mutex exiv2_threadsafe;     // == darktable.exiv2_threadsafe
static std::atomic<bool> stop{false};
static std::atomic<long> writes{0}, reads{0}, corruptions{0};

// A third-party sidecar packet. Each iteration uses a *fresh* namespace so
// decode() must registerNs() into the global registry -- exactly what happens
// when darktable opens an XMP written by some other program. This is the
// registry WRITE that races the reader's lookups.
static std::string make_packet(long i)
{
  char ns[128];
  std::snprintf(ns, sizeof ns, "http://example.org/probe/%ld/", i);
  return std::string(
    "<x:xmpmeta xmlns:x='adobe:ns:meta/'><rdf:RDF "
    "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#'>"
    "<rdf:Description rdf:about='' xmlns:probe='") + ns + "'>"
    "<probe:v>" + std::to_string(i) + "</probe:v>"
    "</rdf:Description></rdf:RDF></x:xmpmeta>";
}

int main(int argc, char **argv)
{
  const int run_ms = argc > 1 ? atoi(argv[1]) : 8000;

  Exiv2::XmpParser::initialize();   // <-- no XmpLockFct, exactly like darktable
  Exiv2::XmpProperties::registerNs("http://darktable.sf.net/", "darktable");

  // WRITER: mirrors dt_exif_xmp_write -- always under the lock.
  std::thread writer([] {
    for(long i = 0; !stop; ++i)
    {
      std::lock_guard<std::mutex> g(exiv2_threadsafe);     // dt's Lock
      Exiv2::XmpData xmp;
      Exiv2::XmpParser::decode(xmp, make_packet(i));       // registers a namespace
      xmp["Xmp.darktable.history_end"] = std::to_string(i);
      std::string out;
      Exiv2::XmpParser::encode(out, xmp,
        Exiv2::XmpParser::useCompactFormat | Exiv2::XmpParser::omitPacketWrapper);

      // The bug's symptom: a clobbered standard namespace URL in the output.
      if(out.find("xmlns:xmp") != std::string::npos &&
         out.find("http://ns.adobe.com/xap/1.0/") == std::string::npos)
      {
        if(corruptions.fetch_add(1) < 5)
          std::fprintf(stderr, "CORRUPT OUTPUT at write %ld:\n%s\n\n", i, out.c_str());
      }
      writes.fetch_add(1, std::memory_order_relaxed);
      Exiv2::XmpProperties::unregisterNs("http://example.org/probe/" +
                                         std::to_string(i) + "/"); // keep churning
    }
  });

  // READER: mirrors dt_exif_xmp_read AFTER the lock is dropped.
  // Pure global-registry lookups, no lock.
  std::thread reader([] {
    static const char *keys[] = {
      "Xmp.xmp.Rating", "Xmp.xmpMM.DocumentID", "Xmp.dc.subject",
      "Xmp.darktable.history_end", "Xmp.darktable.xmp_version",
    };
    while(!stop)
      for(const char *k : keys)
      {
        try { Exiv2::XmpKey key(k); (void)key.ns(); }      // reads global registry
        catch(...) {}
        reads.fetch_add(1, std::memory_order_relaxed);
      }
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(run_ms));
  stop = true;
  writer.join();
  reader.join();

  std::fprintf(stderr, "done: writes=%ld reads=%ld corruptions=%ld\n",
               writes.load(), reads.load(), corruptions.load());

  Exiv2::XmpParser::terminate();
  return 0;
}
