// RePiGgle2 native renderer: CPU texture conversions.
//
// DXT5 (BC3) is what the game ships. GPUs without BC support (the Pi's V3D)
// get either RGBA8 (4 bytes per texel) or ETC2 RGBA8 with EAC alpha (1 byte
// per texel, the same 16 bytes per 4x4 block as DXT5). ETC2 is transcoded once
// per texture and kept on disk, so later runs only read it back.

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace repiggle2::native {

// Decodes DXT5 blocks (as stored: little-endian) into 8-bit rows, RGBA order,
// or BGRA when bgra is set. Texels outside width x height are not written.
void DecodeDxt5(const uint8_t* src, uint32_t src_row_bytes, uint32_t width, uint32_t height,
                uint8_t* dst, uint32_t dst_row_bytes, bool bgra = false);

// Transcodes bw x bh DXT5 blocks to ETC2 RGBA8 blocks (16 bytes each, rows
// packed: bw * 16 bytes). Runs on up to `threads` threads; each works on a
// strip of block rows, so the RGBA intermediate stays small.
void TranscodeDxt5ToEtc2(const uint8_t* src, uint32_t src_row_bytes, uint32_t bw, uint32_t bh,
                         uint8_t* dst, unsigned threads);

// The same at half size: bw x bh DXT5 blocks (both even) become bw/2 x bh/2
// ETC2 blocks, each output texel the alpha-weighted average of 2x2 texels.
void TranscodeDxt5ToEtc2Half(const uint8_t* src, uint32_t src_row_bytes, uint32_t bw,
                             uint32_t bh, uint8_t* dst, unsigned threads);

// 64-bit hash of a whole texture, for the disk cache key.
uint64_t HashTextureData(const uint8_t* p, size_t n);

// Transcoded textures on disk, one file per texture:
//   <dir>/<hash>-<width>x<height>.etc2  (a 32-byte header, then the blocks)
class Etc2DiskCache {
 public:
  // An empty dir turns the cache off.
  explicit Etc2DiskCache(std::string dir);
  ~Etc2DiskCache();

  bool enabled() const { return !dir_.empty(); }
  const std::string& dir() const { return dir_; }

  // Reads the blocks for this key into dst (exactly `bytes` long).
  bool Load(uint64_t hash, uint32_t width, uint32_t height, uint8_t* dst, size_t bytes) const;
  // Writes on a background thread, which takes ownership of the data.
  void Store(uint64_t hash, uint32_t width, uint32_t height, std::vector<uint8_t> data);
  // Waits for background writes (tests).
  void Flush();

 private:
  std::string Path(uint64_t hash, uint32_t width, uint32_t height) const;

  std::string dir_;
  std::mutex mutex_;
  unsigned pending_ = 0;
};

// The cache folder, or empty (off). Off by default: on the Pi's SD card,
// reading a transcoded texture back (about 40 MB/s) takes about twice as long
// as transcoding it again. REPIGGLE2_NATIVE_TEXCACHE=<folder> turns it on;
// "on" or "1" uses $RECOMPLAUNCHER_DATA/cache/etc2, else
// $XDG_CACHE_HOME/repiggle2/etc2, else ~/.cache/repiggle2/etc2.
std::string DefaultEtc2CacheDir();

}  // namespace repiggle2::native
