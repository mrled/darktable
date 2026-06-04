// Follow-up probes for darktable bug #21192 — registry recovery behaviour.
// https://github.com/darktable-org/darktable/issues/21192
//
// Builds on poison.cpp (which shows that reading a file with a corrupt XMP
// namespace URI poisons Exiv2's process-global registry). Here we ask:
//
//   Q1: Does reading a *good* file afterwards heal the poisoned registry?
//   Q2: Does an explicit registerNs(canonical, prefix) heal it?
//
// Findings (Exiv2 0.27.6, x86-64 Linux):
//   A1: NO. Decoding a packet that declares the canonical URI does NOT restore
//       the mapping -- the canonical URI is already a "known" namespace, so
//       decode doesn't re-register it, and the poisoned runtime override
//       remains. The asymmetry (a bad URI overwrites the default, but a good
//       URI does not overwrite the bad one) is itself a sign of fragile
//       registry handling. In practice: only restarting the process resets it.
//   A2: YES. An explicit registerNs(canonical, prefix) overwrites the poison
//       (Exiv2 logs "Updating namespace URI ...") and subsequent encode() is
//       clean. This is the basis of the darktable-side fix: snapshot the
//       known-good registry at startup and re-assert it before each write.
//
// Build & run:
//   g++ -O1 -g heal.cpp $(pkg-config --cflags --libs exiv2) -lpthread -o heal
//   ./heal

#include <exiv2/exiv2.hpp>
#include <cstdio>
#include <string>

static void show(const char *when) {
  std::printf("%-32s xmp -> %s\n", when, Exiv2::XmpProperties::ns("xmp").c_str());
}

// An XMP packet declaring some URI for prefix "xmp".
static std::string pkt(const char *uri) {
  return std::string(
    "<x:xmpmeta xmlns:x='adobe:ns:meta/'><rdf:RDF "
    "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#'>"
    "<rdf:Description rdf:about='' xmlns:xmp='") + uri + "'>"
    "<xmp:Rating>3</xmp:Rating></rdf:Description></rdf:RDF></x:xmpmeta>";
}

int main() {
  Exiv2::XmpParser::initialize();
  show("start:");

  Exiv2::XmpData a;
  Exiv2::XmpParser::decode(a, pkt("(ttp://ns.adobe.com/xap/1.0/"));   // corrupt
  show("after reading BAD file:");

  // Q1: does reading a GOOD file restore the registry?
  Exiv2::XmpData b;
  Exiv2::XmpParser::decode(b, pkt("http://ns.adobe.com/xap/1.0/"));   // canonical
  show("after reading GOOD file:");                                   // -> still poisoned

  // Q2: does an explicit canonical re-registration restore it?
  Exiv2::XmpProperties::registerNs("http://ns.adobe.com/xap/1.0/", "xmp");
  show("after registerNs(canonical):");                               // -> healed

  Exiv2::XmpParser::terminate();
  return 0;
}
