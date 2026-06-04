// Reproducer for the PROPAGATION mechanism in darktable bug #21192.
// https://github.com/darktable-org/darktable/issues/21192
//
// ---------------------------------------------------------------------------
// Question this answers
// ---------------------------------------------------------------------------
// If darktable READS a file (e.g. embedded XMP in a JPEG downloaded from
// elsewhere) whose namespace URIs are already corrupt, does it then WRITE that
// corruption into other, unrelated sidecars?
//
// Answer: YES, deterministically, single-threaded, with no data race involved.
//
// Exiv2's XMP namespace registry is process-global. XmpParser::decode() treats
// the namespace *prefix* as authoritative: when it parses
//     xmlns:xmp="(ttp://ns.adobe.com/xap/1.0/"
// it OVERWRITES the global URI mapped to prefix "xmp" with the corrupt string,
// returning success and emitting no warning. From then on every encode() in the
// process serialises the poisoned URI -- so darktable stamps the corruption
// into every sidecar it subsequently writes in that session.
//
// In darktable terms:
//   * read  side: dt_exif_xmp_read / readMetadata (src/common/exif.cc) decode
//                 embedded/sidecar XMP -> poisons the global registry.
//   * write side: dt_exif_xmp_write (exif.cc:6082) encode() -> emits poison.
// The registry is shared across the whole long-lived process, so one bad file
// read during import/thumbnailing contaminates all later writes until restart.
//
// ---------------------------------------------------------------------------
// Build & run
// ---------------------------------------------------------------------------
//   g++ -O1 -g poison.cpp $(pkg-config --cflags --libs exiv2) -lpthread -o poison
//   ./poison
//
// Expected: the "FRESH unrelated write output" contains the corrupt
// xmlns:xmp / xmlns:xmpMM URIs even though that record never touched the bad
// file. Verified with Exiv2 0.27.6 on x86-64 Linux.

#include <exiv2/exiv2.hpp>
#include <cstdio>
#include <string>

static void show(const char *when) {
  std::printf("%s\n", when);
  for (const char *p : {"xmp", "xmpMM"}) {
    try { std::printf("    prefix '%s' -> %s\n", p, Exiv2::XmpProperties::ns(p).c_str()); }
    catch (const std::exception &e) { std::printf("    prefix '%s' -> (threw: %s)\n", p, e.what()); }
  }
}

int main() {
  Exiv2::XmpParser::initialize();
  show("BEFORE reading anything:");

  // XMP packet as it might be embedded in a JPEG obtained from elsewhere,
  // already carrying the reported corruption ("(ttp" and "abobe").
  const std::string bad =
    "<x:xmpmeta xmlns:x='adobe:ns:meta/'><rdf:RDF "
    "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#'>"
    "<rdf:Description rdf:about=''"
    " xmlns:xmp='(ttp://ns.adobe.com/xap/1.0/'"            // corrupt 'h'->'('
    " xmlns:xmpMM='http://ns.abobe.com/xap/1.0/mm/'>"      // corrupt 'd'->'b'
    "<xmp:Rating>3</xmp:Rating>"
    "<xmpMM:DocumentID>xmp.did:1234</xmpMM:DocumentID>"
    "</rdf:Description></rdf:RDF></x:xmpmeta>";

  Exiv2::XmpData d;
  const int rc = Exiv2::XmpParser::decode(d, bad);
  std::printf("\ndecode rc=%d (0 = success, note: no error/warning)\n\n", rc);

  show("AFTER reading the corrupt file:");

  // Serialise a BRAND-NEW, unrelated record (a different photo's sidecar) and
  // observe which namespace URIs get written.
  Exiv2::XmpData fresh;
  fresh["Xmp.xmp.Rating"] = "5";
  fresh["Xmp.xmpMM.DocumentID"] = "xmp.did:NEWFILE";
  std::string out;
  Exiv2::XmpParser::encode(out, fresh,
    Exiv2::XmpParser::useCompactFormat | Exiv2::XmpParser::omitPacketWrapper);
  std::printf("\nFRESH unrelated write output:\n%s\n", out.c_str());

  Exiv2::XmpParser::terminate();
  return 0;
}
