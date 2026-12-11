// RePiGgle2: dump the game's resource loader state in hang reports.
//
// The level-load hang on the Pi: the main thread sits in sub_82423AE8
// ("load resource N now"), which calls the loader pump sub_82422D50 until
// the resource's status reaches 3. The pump locks the critical section at
// loader+116, so the critical section in the last kernel calls gives the
// loader, and r4 at those calls still holds the resource id.
//
// Layout read from sub_82420A80 / sub_82423AE8 / sub_82422D50:
//   loader+16  group table: +56 offset to entries, +60 entry stride;
//              entry: C string name, +1152 member count,
//              members at +128 (16 bytes: item index, filter a, filter b, ?)
//   loader+60  item array, 144 bytes per item; item+0 is an MSVC
//              std::string (name), item+28 the status (3 = loaded)
//   loader+4   owner object: +1864 owning thread id, +933 a stop flag
//   loader+72.. / +84.. / +100.. vectors the pump walks
// All of it is a best guess; the raw bytes are written too.

#include "loader_dump.h"

#if defined(__linux__)

#include <sys/uio.h>
#include <unistd.h>

#include <cstdint>
#include <string>

#include <rex/system/kernel_state.h>

namespace repiggle2 {
namespace {

uint8_t* Membase() {
  auto* ks = rex::system::kernel_state();
  if (!ks || !ks->memory()) return nullptr;
  return ks->memory()->virtual_membase();
}

// Reads guest memory without faulting on unmapped pages.
bool ReadGuest(uint32_t ea, void* dst, size_t n) {
  uint8_t* mb = Membase();
  if (!mb || ea < 0x00010000u || ea > 0xFFFF0000u) return false;
  iovec local{dst, n};
  iovec remote{mb + ea, n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

uint32_t R32(uint32_t ea, bool* ok = nullptr) {
  uint32_t v = 0;
  bool good = ReadGuest(ea, &v, 4);
  if (ok) *ok = good;
  return good ? __builtin_bswap32(v) : 0xDEADDEADu;
}

uint8_t R8(uint32_t ea) {
  uint8_t v = 0xEE;
  ReadGuest(ea, &v, 1);
  return v;
}

std::string Printable(const char* s, size_t n) {
  std::string out;
  for (size_t i = 0; i < n && s[i]; ++i) {
    char c = s[i];
    out += (c >= 32 && c < 127) ? c : '.';
  }
  return out;
}

std::string CString(uint32_t ea) {
  char buf[129]{};
  for (size_t i = 0; i < 128; ++i) {
    if (!ReadGuest(ea + static_cast<uint32_t>(i), &buf[i], 1) || buf[i] == 0) break;
  }
  return Printable(buf, 128);
}

// MSVC std::string: 16-byte buffer (or pointer), +16 size, +20 capacity.
std::string MsvcString(uint32_t ea) {
  uint32_t size = R32(ea + 16);
  uint32_t cap = R32(ea + 20);
  if (size > 4096 || cap > 1u << 20) return "?";
  uint32_t p = cap >= 16 ? R32(ea) : ea;
  char buf[161]{};
  size_t n = size < 160 ? size : 160;
  if (!ReadGuest(p, buf, n)) return "?";
  return Printable(buf, n);
}

void HexDump(FILE* f, const char* label, uint32_t ea, uint32_t bytes) {
  std::fprintf(f, "  %s @%08X:\n", label, ea);
  for (uint32_t off = 0; off < bytes; off += 16) {
    std::fprintf(f, "    +%03X:", off);
    for (uint32_t i = 0; i < 16; i += 4) {
      bool ok = false;
      uint32_t v = R32(ea + off + i, &ok);
      if (ok) {
        std::fprintf(f, " %08X", v);
      } else {
        std::fprintf(f, " --------");
      }
    }
    std::fprintf(f, "\n");
  }
}

void WriteItem(FILE* f, uint32_t items, uint32_t index, bool raw) {
  uint32_t item = items + index * 144u;
  int32_t status = static_cast<int32_t>(R32(item + 28));
  std::fprintf(f, "    item %u @%08X status=%d name=\"%s\"\n", index, item, status,
               MsvcString(item).c_str());
  if (raw) HexDump(f, "item bytes", item, 144);
}

void WriteVector(FILE* f, const char* label, uint32_t at) {
  uint32_t b = R32(at), e = R32(at + 4), c = R32(at + 8);
  std::fprintf(f, "  vector %s (+%X): begin=%08X end=%08X cap=%08X", label, at & 0xFFF, b, e, c);
  if (e >= b && e - b <= 4 * 256) {
    uint32_t n = (e - b) / 4;
    std::fprintf(f, " (%u words):", n);
    for (uint32_t i = 0; i < n && i < 48; ++i) std::fprintf(f, " %08X", R32(b + 4 * i));
  }
  std::fprintf(f, "\n");
}


bool LooksLikeHeap(uint32_t v) { return v >= 0x30000000u && v < 0x50000000u && (v & 3) == 0; }

// An in-flight request: its bytes, vtable entries, and the heap objects it
// points to (one level).
void WriteRequest(FILE* f, uint32_t obj) {
  const uint32_t vt = R32(obj);
  std::fprintf(f, "  request %08X vtable=%08X entries:", obj, vt);
  for (uint32_t i = 0; i < 12; ++i) std::fprintf(f, " %08X", R32(vt + 4 * i));
  std::fprintf(f, "\n");
  HexDump(f, "request bytes", obj, 192);
  uint32_t shown = 0;
  for (uint32_t off = 4; off < 192 && shown < 10; off += 4) {
    const uint32_t v = R32(obj + off);
    if (!LooksLikeHeap(v) || v == obj) continue;
    char label[48];
    std::snprintf(label, sizeof(label), "request+%X ->", off);
    HexDump(f, label, v, 64);
    std::fprintf(f, "    (as vtable? first entries: %08X %08X %08X)\n", R32(R32(v)),
                 R32(R32(v) + 4), R32(R32(v) + 8));
    ++shown;
  }
}

void WriteRequests(FILE* f, const char* label, uint32_t at) {
  uint32_t b = R32(at), e = R32(at + 4);
  if (e < b || e - b > 4 * 64) return;
  for (uint32_t p = b, n = 0; p < e && n < 6; p += 4, ++n) {
    std::fprintf(f, " %s[%u]:\n", label, n);
    WriteRequest(f, R32(p));
  }
}


// One line per list entry: pointer, vtable, and the words the pump's
// virtuals read (+0x10..+0x1C; "done" is +0x18 != 0, "failed" its sign).
void WriteListBrief(FILE* f, const char* label, uint32_t at) {
  uint32_t b = R32(at), e = R32(at + 4);
  std::fprintf(f, "   %s [%08X..%08X]:", label, b, e);
  if (e < b || e - b > 4 * 64) {
    std::fprintf(f, " (bad)\n");
    return;
  }
  for (uint32_t p = b, n = 0; p < e && n < 12; p += 4, ++n) {
    const uint32_t o = R32(p);
    std::fprintf(f, " {%08X vt=%08X %08X %08X %08X %08X}", o, R32(o), R32(o + 0x10),
                 R32(o + 0x14), R32(o + 0x18), R32(o + 0x1C));
  }
  std::fprintf(f, "\n");
}

}  // namespace

void WriteLoaderState(FILE* f, uint32_t cs_address, uint32_t resource_id) {
  if (!f || !Membase()) return;
  const uint32_t loader = cs_address - 116;
  std::fprintf(f, "\nResource loader (critical section %08X -> loader %08X), resource %08X:\n",
               cs_address, loader, resource_id);
  HexDump(f, "loader", loader, 160);
  HexDump(f, "critical section", cs_address, 28);

  const uint32_t owner = R32(loader + 4);
  std::fprintf(f, "  owner object %08X: owner thread id=%08X flag933=%u flag934=%u\n", owner,
               R32(owner + 1864), R8(owner + 933), R8(owner + 934));
  const uint32_t fobj = R32(owner + 1760);
  std::fprintf(f, "  filters (owner+1760 -> %08X): +460=%08X +464=%08X\n", fobj, R32(fobj + 460),
               R32(fobj + 464));
  WriteVector(f, "+72", loader + 72);
  WriteVector(f, "+84", loader + 84);
  WriteVector(f, "+100", loader + 100);
  WriteRequests(f, "pending (+84)", loader + 84);
  WriteRequests(f, "in flight (+100)", loader + 100);

  const uint32_t items = R32(loader + 60);
  uint32_t watch_item = 0;
  if (resource_id & 0x10000000u) {
    const uint32_t table = R32(loader + 16);
    const uint32_t idx = resource_id & 0x0FFFFFFFu;
    const uint32_t entry = table + R32(table + 56) + idx * R32(table + 60);
    const uint32_t count = R32(entry + 1152);
    std::fprintf(f, "  group %u (table %08X, entry %08X) name=\"%s\" members=%u\n", idx, table,
                 entry, CString(entry).c_str(), count);
    for (uint32_t i = 0; i < count && i < 64; ++i) {
      const uint32_t m = entry + 128 + 16 * i;
      const uint32_t item_index = R32(m);
      std::fprintf(f, "   member %u: filter a=%08X b=%08X\n", i, R32(m + 4), R32(m + 8));
      if (item_index < 100000) {
        const int32_t status = static_cast<int32_t>(R32(items + item_index * 144u + 28));
        WriteItem(f, items, item_index, status != 3);
        if (status != 3 && !watch_item) watch_item = items + item_index * 144u;
      }
    }
  } else if (resource_id < 100000) {
    WriteItem(f, items, resource_id, true);
    watch_item = items + resource_id * 144u;
  }

  // Over half a second: does the loader still move (livelock) or not at all?
  std::fprintf(f, "  Snapshots (25 ms apart):\n");
  for (int i = 0; i < 20; ++i) {
    std::fprintf(f, "  [%2d] cs lock=%d rec=%d owner=%08X | loader+8=%u | item status=%d +0x24=%08X\n",
                 i, static_cast<int32_t>(R32(cs_address + 16)),
                 static_cast<int32_t>(R32(cs_address + 20)), R32(cs_address + 24), R8(loader + 8),
                 watch_item ? static_cast<int32_t>(R32(watch_item + 28)) : -99,
                 watch_item ? R32(watch_item + 0x24) : 0);
    WriteListBrief(f, "pending  ", loader + 84);
    WriteListBrief(f, "in flight", loader + 100);
    WriteListBrief(f, "+72      ", loader + 72);
    std::fflush(f);
    usleep(25000);
  }
  std::fflush(f);
}

}  // namespace repiggle2

#else

namespace repiggle2 {
void WriteLoaderState(FILE*, uint32_t, uint32_t) {}
}  // namespace repiggle2

#endif
