// RePiGgle2 native renderer: CPU texture conversions. See texture_transcode.h.

#include "texture_transcode.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <sys/stat.h>
#include <unistd.h>

#include "../third_party/etcpak/ProcessRGB.hpp"

namespace repiggle2::native {
namespace {

// Bump when the encoder or its settings change, so old files are not reused.
constexpr uint32_t kCacheVersion = 1;
constexpr char kMagic[4] = {'R', 'P', '2', 'E'};

struct CacheHeader {
  char magic[4];
  uint32_t version;
  uint32_t width;
  uint32_t height;
  uint64_t hash;
  uint64_t bytes;
};
static_assert(sizeof(CacheHeader) == 32, "cache header layout");

bool MakeDirs(const std::string& path) {
  for (size_t i = 1; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') {
      const std::string part = path.substr(0, i);
      if (mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
  }
  return true;
}

// Strip height in block rows: 16 rows of a 4096-wide texture is 1 MiB of RGBA.
constexpr uint32_t kStripBlockRows = 16;

}  // namespace

void DecodeDxt5(const uint8_t* src, uint32_t src_row_bytes, uint32_t width, uint32_t height,
                uint8_t* dst, uint32_t dst_row_bytes, bool bgra) {
  const uint32_t bw = (width + 3) / 4, bh = (height + 3) / 4;
  const int ri = bgra ? 2 : 0, bi = bgra ? 0 : 2;
  for (uint32_t by = 0; by < bh; ++by) {
    const uint8_t* block = src + size_t(by) * src_row_bytes;
    for (uint32_t bx = 0; bx < bw; ++bx, block += 16) {
      uint8_t a[8];
      a[0] = block[0];
      a[1] = block[1];
      if (a[0] > a[1]) {
        for (int i = 1; i < 7; ++i) a[i + 1] = uint8_t(((7 - i) * a[0] + i * a[1]) / 7);
      } else {
        for (int i = 1; i < 5; ++i) a[i + 1] = uint8_t(((5 - i) * a[0] + i * a[1]) / 5);
        a[6] = 0;
        a[7] = 255;
      }
      uint64_t abits = 0;
      for (int i = 0; i < 6; ++i) abits |= uint64_t(block[2 + i]) << (8 * i);
      const uint16_t c0 = uint16_t(block[8] | (block[9] << 8));
      const uint16_t c1 = uint16_t(block[10] | (block[11] << 8));
      uint8_t c[4][3];
      auto expand = [](uint16_t v, uint8_t* o) {
        o[0] = uint8_t(((v >> 11) & 31) * 255 / 31);
        o[1] = uint8_t(((v >> 5) & 63) * 255 / 63);
        o[2] = uint8_t((v & 31) * 255 / 31);
      };
      expand(c0, c[0]);
      expand(c1, c[1]);
      for (int k = 0; k < 3; ++k) {  // BC3 colour always uses the 4-colour mode
        c[2][k] = uint8_t((2 * c[0][k] + c[1][k]) / 3);
        c[3][k] = uint8_t((c[0][k] + 2 * c[1][k]) / 3);
      }
      const uint32_t cbits = uint32_t(block[12]) | (uint32_t(block[13]) << 8) |
                             (uint32_t(block[14]) << 16) | (uint32_t(block[15]) << 24);
      for (uint32_t py = 0; py < 4; ++py) {
        const uint32_t y = by * 4 + py;
        if (y >= height) break;
        uint8_t* row = dst + size_t(y) * dst_row_bytes;
        for (uint32_t px = 0; px < 4; ++px) {
          const uint32_t x = bx * 4 + px;
          if (x >= width) break;
          const uint32_t i = py * 4 + px;
          const uint8_t* col = c[(cbits >> (2 * i)) & 3];
          uint8_t* o = row + size_t(x) * 4;
          o[ri] = col[0];
          o[1] = col[1];
          o[bi] = col[2];
          o[3] = a[(abits >> (3 * i)) & 7];
        }
      }
    }
  }
}

void TranscodeDxt5ToEtc2(const uint8_t* src, uint32_t src_row_bytes, uint32_t bw, uint32_t bh,
                         uint8_t* dst, unsigned threads) {
  if (!bw || !bh) return;
  const uint32_t strips = (bh + kStripBlockRows - 1) / kStripBlockRows;
  if (threads < 1) threads = 1;
  if (threads > strips) threads = strips;
  std::atomic<uint32_t> next{0};
  auto worker = [&] {
    // BGRA rows of one strip; etcpak reads 4x4 blocks out of plain rows.
    std::vector<uint32_t> rgba(size_t(bw) * 4 * kStripBlockRows * 4);
    for (uint32_t s; (s = next.fetch_add(1)) < strips;) {
      const uint32_t by0 = s * kStripBlockRows;
      const uint32_t rows = std::min(kStripBlockRows, bh - by0);
      DecodeDxt5(src + size_t(by0) * src_row_bytes, src_row_bytes, bw * 4, rows * 4,
                 reinterpret_cast<uint8_t*>(rgba.data()), bw * 16, /*bgra=*/true);
      CompressEtc2Rgba(rgba.data(), reinterpret_cast<uint64_t*>(dst + size_t(by0) * bw * 16),
                       bw * rows, bw * 4, /*useHeuristics=*/true);
    }
  };
  std::vector<std::thread> pool;
  for (unsigned i = 1; i < threads; ++i) pool.emplace_back(worker);
  worker();
  for (auto& t : pool) t.join();
}

void TranscodeDxt5ToEtc2Half(const uint8_t* src, uint32_t src_row_bytes, uint32_t bw,
                             uint32_t bh, uint8_t* dst, unsigned threads) {
  const uint32_t obw = bw / 2, obh = bh / 2;  // output blocks
  if (!obw || !obh) return;
  const uint32_t strips = (obh + kStripBlockRows - 1) / kStripBlockRows;
  if (threads < 1) threads = 1;
  if (threads > strips) threads = strips;
  std::atomic<uint32_t> next{0};
  auto worker = [&] {
    // Full-size BGRA rows for one strip (twice the output strip's rows), then
    // the half-size rows etcpak compresses.
    std::vector<uint8_t> full(size_t(bw) * 4 * 4 * kStripBlockRows * 2 * 4);
    std::vector<uint32_t> half(size_t(obw) * 4 * kStripBlockRows * 4);
    const size_t full_row = size_t(bw) * 4 * 4;  // bytes
    for (uint32_t s; (s = next.fetch_add(1)) < strips;) {
      const uint32_t oby0 = s * kStripBlockRows;
      const uint32_t orows = std::min(kStripBlockRows, obh - oby0);  // output block rows
      DecodeDxt5(src + size_t(oby0) * 2 * src_row_bytes, src_row_bytes, bw * 4, orows * 8,
                 full.data(), uint32_t(full_row), /*bgra=*/true);
      const uint32_t ow = obw * 4;
      for (uint32_t y = 0; y < orows * 4; ++y) {
        const uint8_t* r0 = full.data() + size_t(2 * y) * full_row;
        const uint8_t* r1 = r0 + full_row;
        uint32_t* out = half.data() + size_t(y) * ow;
        for (uint32_t x = 0; x < ow; ++x) {
          const uint8_t* p[4] = {r0 + 8 * x, r0 + 8 * x + 4, r1 + 8 * x, r1 + 8 * x + 4};
          // Alpha-weighted colour, so transparent texels' colour doesn't bleed
          // into the edges of blended sprites.
          const uint32_t sa = p[0][3] + p[1][3] + p[2][3] + p[3][3];
          uint8_t o[4];
          for (int k = 0; k < 3; ++k) {
            if (sa) {
              const uint32_t sum = p[0][k] * p[0][3] + p[1][k] * p[1][3] + p[2][k] * p[2][3] +
                                   p[3][k] * p[3][3];
              o[k] = uint8_t((sum + sa / 2) / sa);
            } else {
              o[k] = uint8_t((p[0][k] + p[1][k] + p[2][k] + p[3][k] + 2) / 4);
            }
          }
          o[3] = uint8_t((sa + 2) / 4);
          std::memcpy(&out[x], o, 4);
        }
      }
      CompressEtc2Rgba(half.data(), reinterpret_cast<uint64_t*>(dst + size_t(oby0) * obw * 16),
                       obw * orows, obw * 4, /*useHeuristics=*/true);
    }
  };
  std::vector<std::thread> pool;
  for (unsigned i = 1; i < threads; ++i) pool.emplace_back(worker);
  worker();
  for (auto& t : pool) t.join();
}

uint64_t HashTextureData(const uint8_t* p, size_t n) {
  // Four independent 64-bit lanes (multiply-xorshift), then folded: fast on
  // the Pi, and a key collision only costs a wrong-looking texture.
  constexpr uint64_t kMul = 0x9E3779B97F4A7C15ull;
  uint64_t h[4] = {0x243F6A8885A308D3ull, 0x13198A2E03707344ull, 0xA4093822299F31D0ull,
                   0x082EFA98EC4E6C89ull};
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    for (int k = 0; k < 4; ++k) {
      uint64_t v;
      std::memcpy(&v, p + i + 8 * k, 8);
      h[k] = (h[k] ^ v) * kMul;
      h[k] ^= h[k] >> 29;
    }
  }
  uint64_t r = n * kMul;
  for (; i < n; ++i) r = (r ^ p[i]) * kMul;
  for (int k = 0; k < 4; ++k) {
    r = (r ^ h[k]) * kMul;
    r ^= r >> 31;
  }
  return r;
}

Etc2DiskCache::Etc2DiskCache(std::string dir) : dir_(std::move(dir)) {
  if (!dir_.empty() && !MakeDirs(dir_)) {
    std::fprintf(stderr, "[RP2-NATIVE] can't create the texture cache folder %s; cache off\n",
                 dir_.c_str());
    dir_.clear();
  }
}

Etc2DiskCache::~Etc2DiskCache() { Flush(); }

std::string Etc2DiskCache::Path(uint64_t hash, uint32_t width, uint32_t height) const {
  char name[64];
  std::snprintf(name, sizeof(name), "/%016llx-%ux%u.etc2", static_cast<unsigned long long>(hash),
                width, height);
  return dir_ + name;
}

bool Etc2DiskCache::Load(uint64_t hash, uint32_t width, uint32_t height, uint8_t* dst,
                         size_t bytes) const {
  if (dir_.empty()) return false;
  FILE* f = std::fopen(Path(hash, width, height).c_str(), "rb");
  if (!f) return false;
  CacheHeader h{};
  const bool ok = std::fread(&h, sizeof(h), 1, f) == 1 && std::memcmp(h.magic, kMagic, 4) == 0 &&
                  h.version == kCacheVersion && h.width == width && h.height == height &&
                  h.hash == hash && h.bytes == bytes && std::fread(dst, 1, bytes, f) == bytes;
  std::fclose(f);
  return ok;
}

void Etc2DiskCache::Store(uint64_t hash, uint32_t width, uint32_t height,
                          std::vector<uint8_t> data) {
  if (dir_.empty()) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++pending_;
  }
  std::thread([this, path = Path(hash, width, height), hash, width, height,
               copy = std::move(data)] {
    CacheHeader h{};
    std::memcpy(h.magic, kMagic, 4);
    h.version = kCacheVersion;
    h.width = width;
    h.height = height;
    h.hash = hash;
    h.bytes = copy.size();
    // Write to a temporary name and rename, so a crash never leaves a short file.
    const std::string tmp = path + ".tmp" + std::to_string(::getpid());
    bool ok = false;
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
      ok = std::fwrite(&h, sizeof(h), 1, f) == 1 &&
           std::fwrite(copy.data(), 1, copy.size(), f) == copy.size();
      ok = (std::fclose(f) == 0) && ok;
    }
    if (ok) ok = std::rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) {
      std::remove(tmp.c_str());
      std::fprintf(stderr, "[RP2-NATIVE] couldn't write %s\n", path.c_str());
    }
    std::lock_guard<std::mutex> lock(mutex_);
    --pending_;
  }).detach();
}

void Etc2DiskCache::Flush() {
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (pending_ == 0) return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

std::string DefaultEtc2CacheDir() {
  const char* setting = std::getenv("REPIGGLE2_NATIVE_TEXCACHE");
  if (!setting || !*setting || !std::strcmp(setting, "off") || !std::strcmp(setting, "0")) {
    return {};
  }
  if (std::strcmp(setting, "on") && std::strcmp(setting, "1")) return setting;
  if (const char* v = std::getenv("RECOMPLAUNCHER_DATA"); v && *v) {
    return std::string(v) + "/cache/etc2";
  }
  if (const char* v = std::getenv("XDG_CACHE_HOME"); v && *v) {
    return std::string(v) + "/repiggle2/etc2";
  }
  if (const char* v = std::getenv("HOME"); v && *v) return std::string(v) + "/.cache/repiggle2/etc2";
  return {};
}

}  // namespace repiggle2::native
