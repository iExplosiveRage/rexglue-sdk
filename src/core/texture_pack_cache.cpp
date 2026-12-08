/**
 * @file        core/texture_pack_cache.cpp
 *
 * @brief       The texture pack's index and fast-loading cache - see
 *              rex/graphics/texture_pack_cache.h.
 *
 *              In rexcore (rexruntime) so the start screen (before the
 *              renderer exists) and the texture replacement share one copy.
 */
#include <rex/graphics/texture_pack_cache.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>

#ifdef _WIN32
#include <windows.h>
// The Windows Compression API (XPRESS + Huffman) over the coded bands: the
// copy ends up a bit smaller than the PNGs (less to read from a hard disk).
#include <compressapi.h>
#pragma comment(lib, "cabinet.lib")
#endif

#include "../graphics/pipeline/texture/texture_pack_codec.h"

// stb_image, internal to this file (replacement.cpp has its own copy).
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#include <stb_image.h>

REXCVAR_DEFINE_BOOL(texture_replace_cache, true, "GPU/Texture Replacement",
                    "Keep an index of the texture pack and a fast-loading copy of its PNGs "
                    "(lossless, made once in the background; texture_replace_cache_folder). "
                    "Loads with a big pack are much quicker, the textures look the same")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_STRING(texture_replace_cache_folder, "", "GPU/Texture Replacement",
                      "Where the texture pack's fast-loading copy is kept (empty = the cache "
                      "folder next to the pack's replace folder). About 1.3x the pack's size")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::graphics::texture_pack {

namespace fs = std::filesystem;
namespace codec = texture_pack_codec;

namespace {

constexpr char kIndexMagic[4] = {'R', 'X', 'T', 'I'};
constexpr char kCacheMagic[4] = {'R', 'X', 'T', 'C'};
// Bump when the decoded texels or the file layout would change.
constexpr uint32_t kIndexVersion = 2;
constexpr uint32_t kCacheVersion = 2;
// Biggest side the texture replacement takes from a file.
constexpr uint32_t kMaxSide = 16384;
// About this many texels per band (bands decode in parallel).
constexpr uint32_t kBandTexels = 256 * 1024;

// Each band's entry in the table after the header: the bytes stored (bit 31
// set = compressed with XPRESS + Huffman) and the bytes of the coded band.
constexpr uint32_t kBandCompressed = 0x80000000u;

bool CompressBand(const std::vector<uint8_t>& coded, size_t begin, size_t size,
                  std::vector<uint8_t>& out) {
#ifdef _WIN32
  COMPRESSOR_HANDLE compressor = nullptr;
  if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &compressor)) {
    return false;
  }
  out.resize(size + 4096);
  SIZE_T written = 0;
  const bool ok = Compress(compressor, coded.data() + begin, size, out.data(), out.size(),
                           &written) &&
                  written < size;
  CloseCompressor(compressor);
  out.resize(ok ? written : 0);
  return ok;
#else
  return false;
#endif
}

bool DecompressBand(const uint8_t* data, size_t size, std::vector<uint8_t>& out,
                    size_t coded_size) {
#ifdef _WIN32
  DECOMPRESSOR_HANDLE decompressor = nullptr;
  if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &decompressor)) {
    return false;
  }
  out.resize(coded_size);
  SIZE_T written = 0;
  const bool ok = Decompress(decompressor, data, size, out.data(), out.size(), &written) &&
                  written == coded_size;
  CloseDecompressor(decompressor);
  return ok;
#else
  return false;
#endif
}

struct CacheHeader {
  char magic[4];
  uint32_t version;
  uint32_t width;
  uint32_t height;
  uint64_t source_size;
  int64_t source_mtime;
  uint32_t band_rows;
  uint32_t band_count;
};
static_assert(sizeof(CacheHeader) == 40);

std::string LowerASCII(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') {
      c = char(c - 'A' + 'a');
    }
  }
  return text;
}

bool IsPng(std::string_view name) {
  return name.size() > 4 && LowerASCII(std::string(name.substr(name.size() - 4))) == ".png";
}

bool ReadWholeFile(const fs::path& path, std::vector<uint8_t>& data) {
#ifdef _WIN32
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  LARGE_INTEGER size{};
  bool ok = GetFileSizeEx(file, &size) && size.QuadPart < (int64_t(1) << 32);
  if (ok) {
    data.resize(size_t(size.QuadPart));
    size_t read_total = 0;
    while (ok && read_total < data.size()) {
      DWORD chunk = DWORD(std::min<size_t>(data.size() - read_total, 64u << 20));
      DWORD read = 0;
      ok = ReadFile(file, data.data() + read_total, chunk, &read, nullptr) && read;
      read_total += read;
    }
  }
  CloseHandle(file);
  return ok;
#else
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f.is_open()) return false;
  data.resize(size_t(f.tellg()));
  f.seekg(0);
  return bool(f.read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size())));
#endif
}

// The image size from a PNG or DDS header (0 x 0 = not an image we take).
void ReadHeaderSize(const fs::path& path, uint32_t& width, uint32_t& height) {
  width = height = 0;
  uint8_t header[24] = {};
  std::ifstream file(path, std::ios::binary);
  if (!file.read(reinterpret_cast<char*>(header), sizeof(header))) {
    return;
  }
  if (!std::memcmp(header, "\x89PNG", 4)) {
    width = (uint32_t(header[16]) << 24) | (uint32_t(header[17]) << 16) |
            (uint32_t(header[18]) << 8) | header[19];
    height = (uint32_t(header[20]) << 24) | (uint32_t(header[21]) << 16) |
             (uint32_t(header[22]) << 8) | header[23];
  } else if (!std::memcmp(header, "DDS ", 4)) {
    std::memcpy(&height, header + 12, 4);
    std::memcpy(&width, header + 16, 4);
  }
}

// Runs body(begin, end) over [0, count) on a few threads.
template <typename Body>
void ParallelBands(uint32_t count, Body&& body) {
  const uint32_t threads = std::min(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u),
                                    count);
  if (threads <= 1) {
    body(0u, count);
    return;
  }
  std::atomic<uint32_t> next{0};
  auto worker = [&]() {
    for (uint32_t i; (i = next.fetch_add(1)) < count;) {
      body(i, i + 1);
    }
  };
  std::vector<std::thread> workers;
  for (uint32_t i = 1; i < threads; ++i) {
    workers.emplace_back(worker);
  }
  worker();
  for (auto& thread : workers) {
    thread.join();
  }
}

void SetBackgroundPriority() {
#ifdef _WIN32
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

std::atomic<uint64_t> g_loads{0}, g_read_ns{0}, g_decode_ns{0};

uint64_t NsSince(std::chrono::steady_clock::time_point start) {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count());
}

struct Entry {
  PackFile file;  // as listed now
  bool header_known = false;
  uint32_t width = 0, height = 0;
  bool cached = false;
  uint64_t cache_bytes = 0;
};

class Preparer {
 public:
  ~Preparer() { Stop(); }

  void Prepare(const fs::path& textures_dir, std::vector<PackFile> files) {
    // The same whatever order the files were listed in.
    uint64_t signature = files.size();
    for (const PackFile& f : files) {
      signature += (std::hash<std::string>()(f.name) ^ f.size * 0x9E3779B97F4A7C15ull ^
                    uint64_t(f.mtime) * 0xC2B2AE3D27D4EB4Full);
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (started_ && textures_dir == textures_dir_ && signature == signature_) {
        return;
      }
    }
    Stop();
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = true;
    signature_ = signature;
    textures_dir_ = textures_dir;
    cache_dir_ = CacheFolder(textures_dir);
    entries_.clear();
    for (PackFile& f : files) {
      Entry entry;
      entry.file = std::move(f);
      entries_.emplace(entry.file.name, std::move(entry));
    }
    const size_t indexed = LoadIndex();
    progress_ = Progress();
    progress_.state = Progress::State::kIdle;
    progress_.pack_files = uint32_t(entries_.size());
    start_time_ = std::chrono::steady_clock::now();
    REXLOG_INFO("TexturePackCache: {} of {} file(s) indexed in {}", indexed, entries_.size(),
                rex::path_to_utf8(cache_dir_));
    stop_ = false;
    thread_ = std::thread([this]() { Run(); });
  }

  void Stop() {
    stop_ = true;
    if (thread_.joinable()) {
      thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
  }

  Progress GetProgress() {
    std::lock_guard<std::mutex> lock(mutex_);
    Progress progress = progress_;
    progress.done = done_;
    progress.cache_bytes = cache_bytes_;
    progress.seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time_).count();
    return progress;
  }

  bool IndexedImageSize(std::string_view name, uint32_t& width, uint32_t& height) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(std::string(name));
    if (it == entries_.end() || !it->second.header_known || !it->second.width ||
        !it->second.height || it->second.width > kMaxSide || it->second.height > kMaxSide) {
      return false;
    }
    width = it->second.width;
    height = it->second.height;
    return true;
  }

  bool LoadCached(std::string_view name, std::vector<uint8_t>& rgba, uint32_t& width,
                  uint32_t& height) {
    fs::path path;
    PackFile file;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = entries_.find(std::string(name));
      if (it == entries_.end() || !it->second.cached) {
        return false;
      }
      file = it->second.file;
      path = CachePath(file.name);
    }
    std::vector<uint8_t> data;
    const auto read_start = std::chrono::steady_clock::now();
    bool ok = ReadWholeFile(path, data) && data.size() >= sizeof(CacheHeader);
    g_read_ns += NsSince(read_start);
    const auto decode_start = std::chrono::steady_clock::now();
    CacheHeader header{};
    if (ok) {
      std::memcpy(&header, data.data(), sizeof(header));
      ok = !std::memcmp(header.magic, kCacheMagic, 4) && header.version == kCacheVersion &&
           header.source_size == file.size && header.source_mtime == file.mtime &&
           header.width && header.height && header.width <= kMaxSide &&
           header.height <= kMaxSide && header.band_rows &&
           header.band_count == (header.height + header.band_rows - 1) / header.band_rows &&
           data.size() >= sizeof(header) + size_t(header.band_count) * 8;
    }
    if (ok) {
      const uint8_t* table = data.data() + sizeof(header);
      std::vector<size_t> offsets(header.band_count + 1);
      std::vector<uint32_t> coded_sizes(header.band_count);
      std::vector<bool> compressed(header.band_count);
      offsets[0] = sizeof(header) + size_t(header.band_count) * 8;
      for (uint32_t i = 0; i < header.band_count; ++i) {
        uint32_t bytes;
        std::memcpy(&bytes, table + i * 8, 4);
        std::memcpy(&coded_sizes[i], table + i * 8 + 4, 4);
        compressed[i] = (bytes & kBandCompressed) != 0;
        offsets[i + 1] = offsets[i] + (bytes & ~kBandCompressed);
      }
      ok = offsets.back() <= data.size();
      if (ok) {
        rgba.resize(size_t(header.width) * header.height * 4);
        std::atomic<bool> bands_ok{true};
        ParallelBands(header.band_count, [&](uint32_t begin, uint32_t end) {
          std::vector<uint8_t> expanded;
          for (uint32_t band = begin; band < end; ++band) {
            const uint32_t y0 = band * header.band_rows;
            const uint32_t rows = std::min(header.band_rows, header.height - y0);
            const uint8_t* coded = data.data() + offsets[band];
            size_t coded_size = offsets[band + 1] - offsets[band];
            if (compressed[band]) {
              if (!DecompressBand(coded, coded_size, expanded, coded_sizes[band])) {
                bands_ok = false;
                continue;
              }
              coded = expanded.data();
              coded_size = expanded.size();
            }
            if (!codec::DecodeBand(coded, coded_size,
                                   rgba.data() + size_t(y0) * header.width * 4,
                                   size_t(rows) * header.width)) {
              bands_ok = false;
            }
          }
        });
        ok = bands_ok;
      }
    }
    g_decode_ns += NsSince(decode_start);
    ++g_loads;
    if (!ok) {
      REXLOG_WARN("TexturePackCache: the cached copy of {} can't be used - the PNG is loaded",
                  file.name);
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = entries_.find(std::string(name));
      if (it != entries_.end()) {
        it->second.cached = false;
      }
      return false;
    }
    width = header.width;
    height = header.height;
    return true;
  }

 private:
  fs::path CachePath(const std::string& name) const {
    return cache_dir_ / (fs::path(rex::to_path(name)).stem().string() + ".rxt");
  }

  // (mutex_ held) Takes what the index file knows about the files still the
  // same.
  size_t LoadIndex() {
    std::vector<uint8_t> data;
    if (!ReadWholeFile(cache_dir_ / "index.bin", data) || data.size() < 12 ||
        std::memcmp(data.data(), kIndexMagic, 4)) {
      return 0;
    }
    uint32_t version, count;
    std::memcpy(&version, data.data() + 4, 4);
    std::memcpy(&count, data.data() + 8, 4);
    if (version != kIndexVersion) {
      return 0;
    }
    size_t at = 12, matched = 0;
    for (uint32_t i = 0; i < count; ++i) {
      if (at + 2 > data.size()) break;
      uint16_t name_length;
      std::memcpy(&name_length, data.data() + at, 2);
      at += 2;
      if (at + name_length + 8 + 8 + 4 + 4 + 1 + 8 > data.size()) break;
      std::string name(reinterpret_cast<const char*>(data.data() + at), name_length);
      at += name_length;
      uint64_t size, cache_bytes;
      int64_t mtime;
      uint32_t width, height;
      uint8_t flags;
      std::memcpy(&size, data.data() + at, 8);
      std::memcpy(&mtime, data.data() + at + 8, 8);
      std::memcpy(&width, data.data() + at + 16, 4);
      std::memcpy(&height, data.data() + at + 20, 4);
      flags = data[at + 24];
      std::memcpy(&cache_bytes, data.data() + at + 25, 8);
      at += 33;
      auto it = entries_.find(name);
      if (it == entries_.end() || it->second.file.size != size || it->second.file.mtime != mtime) {
        continue;
      }
      it->second.header_known = true;
      it->second.width = width;
      it->second.height = height;
      it->second.cached = (flags & 1) != 0;
      it->second.cache_bytes = it->second.cached ? cache_bytes : 0;
      ++matched;
    }
    return matched;
  }

  // Writes the index (atomically: a new file renamed over the old one).
  void SaveIndex() {
    std::vector<uint8_t> data(12);
    uint32_t count = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const auto& [name, entry] : entries_) {
        if (!entry.header_known) continue;
        const uint16_t name_length = uint16_t(std::min<size_t>(name.size(), 65535));
        const size_t at = data.size();
        data.resize(at + 2 + name_length + 33);
        uint8_t* p = data.data() + at;
        std::memcpy(p, &name_length, 2);
        std::memcpy(p + 2, name.data(), name_length);
        p += 2 + name_length;
        std::memcpy(p, &entry.file.size, 8);
        std::memcpy(p + 8, &entry.file.mtime, 8);
        std::memcpy(p + 16, &entry.width, 4);
        std::memcpy(p + 20, &entry.height, 4);
        p[24] = entry.cached ? 1 : 0;
        std::memcpy(p + 25, &entry.cache_bytes, 8);
        ++count;
      }
    }
    std::memcpy(data.data(), kIndexMagic, 4);
    std::memcpy(data.data() + 4, &kIndexVersion, 4);
    std::memcpy(data.data() + 8, &count, 4);
    std::error_code ec;
    fs::create_directories(cache_dir_, ec);
    const fs::path temp = cache_dir_ / "index.bin.tmp";
    {
      std::ofstream out(temp, std::ios::binary | std::ios::trunc);
      if (!out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()))) {
        return;
      }
    }
    fs::rename(temp, cache_dir_ / "index.bin", ec);
  }

  void SetState(Progress::State state, std::string message = {}) {
    std::lock_guard<std::mutex> lock(mutex_);
    progress_.state = state;
    progress_.message = std::move(message);
  }

  void Run() {
    // 1. Image sizes of the files the index doesn't know (new or changed).
    std::vector<std::string> unknown;
    std::vector<std::string> to_convert;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const auto& [name, entry] : entries_) {
        if (!entry.header_known) unknown.push_back(name);
      }
    }
    std::sort(unknown.begin(), unknown.end());
    if (!unknown.empty()) {
      SetState(Progress::State::kIndexing);
      const auto start = std::chrono::steady_clock::now();
      std::atomic<size_t> next{0};
      auto worker = [&]() {
        SetBackgroundPriority();
        for (size_t i; !stop_ && (i = next.fetch_add(1)) < unknown.size();) {
          uint32_t width, height;
          ReadHeaderSize(textures_dir_ / "replace" / rex::to_path(unknown[i]), width, height);
          std::lock_guard<std::mutex> lock(mutex_);
          Entry& entry = entries_[unknown[i]];
          entry.width = width;
          entry.height = height;
          entry.header_known = true;
        }
      };
      std::vector<std::thread> workers;
      for (int i = 0; i < 4; ++i) workers.emplace_back(worker);
      for (auto& w : workers) w.join();
      if (stop_) return;
      SaveIndex();
      REXLOG_INFO("TexturePackCache: {} image size(s) read in {} ms", unknown.size(),
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count());
    }

    // 2. The PNGs without a fast copy.
    uint64_t needed_bytes = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const auto& [name, entry] : entries_) {
        if (entry.cached) {
          cache_bytes_ += entry.cache_bytes;
        } else if (IsPng(name) && entry.width && entry.height && entry.width <= kMaxSide &&
                   entry.height <= kMaxSide) {
          to_convert.push_back(name);
          needed_bytes += entry.file.size + entry.file.size / 3;
        }
      }
    }
    std::sort(to_convert.begin(), to_convert.end());
    if (to_convert.empty()) {
      SetState(Progress::State::kDone);
      return;
    }
    std::error_code ec;
    fs::create_directories(cache_dir_, ec);
    for (auto& item : fs::directory_iterator(cache_dir_, ec)) {
      if (item.path().extension() == ".tmp") {
        std::error_code remove_ec;
        fs::remove(item.path(), remove_ec);
      }
    }
    const fs::space_info space = fs::space(cache_dir_, ec);
    const uint64_t margin = uint64_t(2) << 30;
    if (ec || space.available < needed_bytes + margin) {
      const std::string message = fmt::format(
          "Not enough free disk space for the HD texture cache in {} ({:.1f} GB needed, {:.1f} GB "
          "free)",
          rex::path_to_utf8(cache_dir_), double(needed_bytes + margin) / double(1u << 30),
          ec ? 0.0 : double(space.available) / double(1u << 30));
      REXLOG_WARN("TexturePackCache: {} - the pack loads from its PNGs", message);
      SetState(Progress::State::kError, message);
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      progress_.total = uint32_t(to_convert.size());
      progress_.state = Progress::State::kConverting;
      done_ = 0;
    }
    REXLOG_INFO(
        "TexturePackCache: making the fast copy of {} PNG(s) ({:.1f} GB) in the background",
        to_convert.size(), double(needed_bytes) / double(1u << 30));
    const auto start = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    std::atomic<uint32_t> failed{0};
    std::mutex read_mutex;  // one file read at a time (a hard disk doesn't like more)
    auto last_save = std::chrono::steady_clock::now();
    uint32_t last_logged_tenth = 0;
    auto worker = [&]() {
      SetBackgroundPriority();
      std::vector<uint8_t> source, coded;
      for (size_t i; !stop_ && (i = next.fetch_add(1)) < to_convert.size();) {
        const std::string& name = to_convert[i];
        PackFile file;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          file = entries_[name].file;
        }
        bool ok;
        {
          std::lock_guard<std::mutex> lock(read_mutex);
          ok = ReadWholeFile(textures_dir_ / "replace" / rex::to_path(name), source);
        }
        uint64_t written = 0;
        if (ok) {
          int w = 0, h = 0, channels = 0;
          uint8_t* pixels = stbi_load_from_memory(source.data(), int(source.size()), &w, &h,
                                                  &channels, 4);
          ok = pixels != nullptr;
          if (ok) {
            written = WriteCacheFile(file, pixels, uint32_t(w), uint32_t(h), coded);
            ok = written != 0;
            stbi_image_free(pixels);
          }
        }
        if (!ok) {
          ++failed;
        }
        uint32_t done_now;
        bool save = false;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (ok) {
            Entry& entry = entries_[name];
            entry.cached = true;
            entry.cache_bytes = written;
            cache_bytes_ += written;
          }
          done_now = ++done_;
          const auto now = std::chrono::steady_clock::now();
          if (now - last_save > std::chrono::seconds(15)) {
            last_save = now;
            save = true;
          }
          const uint32_t tenth = uint32_t(uint64_t(done_now) * 10 / to_convert.size());
          if (tenth > last_logged_tenth) {
            last_logged_tenth = tenth;
            REXLOG_INFO("TexturePackCache: {} of {} converted ({}%), {:.1f} s", done_now,
                        to_convert.size(), tenth * 10,
                        std::chrono::duration<double>(now - start).count());
          }
        }
        if (save) {
          SaveIndex();
        }
      }
    };
    const uint32_t thread_count = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    std::vector<std::thread> workers;
    for (uint32_t i = 0; i < thread_count; ++i) workers.emplace_back(worker);
    for (auto& w : workers) w.join();
    SaveIndex();
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (stop_) {
      REXLOG_INFO("TexturePackCache: stopped after {} file(s), {:.1f} s (continues next time)",
                  uint32_t(done_), seconds);
      return;
    }
    REXLOG_INFO(
        "TexturePackCache: fast copy done - {} file(s) in {:.1f} s, {} failed, cache {:.2f} GB",
        to_convert.size(), seconds, uint32_t(failed), double(cache_bytes_) / double(1u << 30));
    SetState(Progress::State::kDone);
  }

  // Codes the decoded image and writes its cache file; its size, 0 on failure.
  uint64_t WriteCacheFile(const PackFile& file, const uint8_t* pixels, uint32_t width,
                          uint32_t height, std::vector<uint8_t>& coded) {
    CacheHeader header{};
    std::memcpy(header.magic, kCacheMagic, 4);
    header.version = kCacheVersion;
    header.width = width;
    header.height = height;
    header.source_size = file.size;
    header.source_mtime = file.mtime;
    header.band_rows = std::max(1u, kBandTexels / std::max(width, 1u));
    header.band_count = (height + header.band_rows - 1) / header.band_rows;
    std::vector<uint32_t> band_table(size_t(header.band_count) * 2);
    std::vector<uint8_t> stored, band_coded, squeezed;
    for (uint32_t band = 0; band < header.band_count; ++band) {
      const uint32_t y0 = band * header.band_rows;
      const uint32_t rows = std::min(header.band_rows, height - y0);
      band_coded.clear();
      codec::EncodeBand(pixels + size_t(y0) * width * 4, size_t(rows) * width, band_coded);
      band_table[band * 2 + 1] = uint32_t(band_coded.size());
      if (CompressBand(band_coded, 0, band_coded.size(), squeezed)) {
        stored.insert(stored.end(), squeezed.begin(), squeezed.end());
        band_table[band * 2] = uint32_t(squeezed.size()) | kBandCompressed;
      } else {
        stored.insert(stored.end(), band_coded.begin(), band_coded.end());
        band_table[band * 2] = uint32_t(band_coded.size());
      }
    }
    coded.swap(stored);
    std::vector<uint32_t>& band_bytes = band_table;
    const fs::path path = CachePath(file.name);
    fs::path temp = path;
    temp += ".tmp";
    {
      std::ofstream out(temp, std::ios::binary | std::ios::trunc);
      if (!out.write(reinterpret_cast<const char*>(&header), sizeof(header)) ||
          !out.write(reinterpret_cast<const char*>(band_bytes.data()),
                     std::streamsize(band_bytes.size() * 4)) ||
          !out.write(reinterpret_cast<const char*>(coded.data()), std::streamsize(coded.size()))) {
        return 0;
      }
    }
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) {
      fs::remove(temp, ec);
      return 0;
    }
    return sizeof(header) + band_bytes.size() * 4 + coded.size();
  }

  std::mutex mutex_;
  bool started_ = false;
  uint64_t signature_ = 0;
  fs::path textures_dir_;
  fs::path cache_dir_;
  std::unordered_map<std::string, Entry> entries_;
  Progress progress_;
  uint32_t done_ = 0;
  uint64_t cache_bytes_ = 0;
  std::chrono::steady_clock::time_point start_time_{};
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

Preparer& GetPreparer() {
  static Preparer preparer;
  return preparer;
}

}  // namespace

bool Enabled() {
  return REXCVAR_GET(texture_replace_cache);
}

fs::path CacheFolder(const fs::path& textures_dir) {
  const std::string configured = REXCVAR_GET(texture_replace_cache_folder);
  if (!configured.empty()) {
    return rex::to_path(configured);
  }
  return textures_dir / "cache";
}

std::vector<PackFile> ListPack(const fs::path& textures_dir) {
  std::vector<PackFile> files;
  std::error_code ec;
  for (auto& entry : fs::directory_iterator(textures_dir / "replace", ec)) {
    if (ec) break;
    std::error_code entry_ec;
    if (!entry.is_regular_file(entry_ec)) continue;
    const std::string ext = LowerASCII(entry.path().extension().string());
    if (ext != ".png" && ext != ".dds") continue;
    // <hash16>... like the texture replacement takes them.
    const std::string stem = entry.path().stem().string();
    if (stem.size() < 16 ||
        !std::all_of(stem.begin(), stem.begin() + 16,
                     [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })) {
      continue;
    }
    PackFile file;
    file.name = rex::path_to_utf8(entry.path().filename());
    file.size = entry.file_size(entry_ec);
    file.mtime = int64_t(entry.last_write_time(entry_ec).time_since_epoch().count());
    files.push_back(std::move(file));
  }
  return files;
}

void Prepare(const fs::path& textures_dir, std::vector<PackFile> files) {
  if (!Enabled() || files.empty()) {
    return;
  }
  GetPreparer().Prepare(textures_dir, std::move(files));
}

void PrepareFolder(const fs::path& textures_dir) {
  Prepare(textures_dir, ListPack(textures_dir));
}

void Stop() {
  GetPreparer().Stop();
}

Progress GetProgress() {
  if (!Enabled()) {
    return Progress();
  }
  return GetPreparer().GetProgress();
}

LoadStats GetLoadStats() {
  LoadStats stats;
  stats.loads = g_loads;
  stats.read_ns = g_read_ns;
  stats.decode_ns = g_decode_ns;
  return stats;
}

bool IndexedImageSize(std::string_view name, uint32_t& width, uint32_t& height) {
  return Enabled() && GetPreparer().IndexedImageSize(name, width, height);
}

bool LoadCached(std::string_view name, std::vector<uint8_t>& rgba, uint32_t& width,
                uint32_t& height) {
  return Enabled() && GetPreparer().LoadCached(name, rgba, width, height);
}

}  // namespace rex::graphics::texture_pack
