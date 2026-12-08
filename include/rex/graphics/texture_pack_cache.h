/**
 * @file        rex/graphics/texture_pack_cache.h
 *
 * @brief       The texture pack's index and fast-loading cache.
 *
 *              A texture pack (textures/replace/<hash16>.png) can hold
 *              thousands of big PNGs. Two things made it slow:
 *              - every image's size was read from its header the first time
 *                it was looked up, and the whole pack's sizes on the first
 *                lookup (the preload decision) - thousands of file opens on
 *                the renderer's thread, ~40 s from a hard disk;
 *              - PNG decoding (inflate + filters) for every texture used.
 *
 *              The index (<cache>/index.bin) keeps each file's size, time and
 *              image size, checked against the folder listing (no file
 *              opened). The cache (<cache>/<name>.rxt) keeps each PNG decoded
 *              and coded losslessly (texture_pack_codec.h) in bands of rows
 *              that decode in parallel, several times faster than the PNG,
 *              with exactly the same texels: whatever the loading does with a
 *              PNG (alpha check, mips) it does with the cached image the same
 *              way. Both are made once on the user's own machine, in the
 *              background (below normal priority), and redone for files whose
 *              size or time changed.
 *
 *              <cache> = texture_replace_cache_folder, or <textures>/cache
 *              (next to the pack's replace folder, on the pack's drive).
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace rex::graphics::texture_pack {

// A file of the pack's replace folder, as the folder listing gives it.
struct PackFile {
  std::string name;  // file name (no folder)
  uint64_t size = 0;
  int64_t mtime = 0;  // std::filesystem::file_time_type ticks
};

struct Progress {
  enum class State { kOff, kIdle, kIndexing, kConverting, kDone, kError };
  State state = State::kOff;
  uint32_t done = 0;   // files converted (or found converted) so far
  uint32_t total = 0;  // files to convert in this run
  uint32_t pack_files = 0;
  uint64_t cache_bytes = 0;  // size of the cache files written or found
  double seconds = 0.0;      // since this run started
  std::string message;       // error / status text
};

// texture_replace_cache: whether the index and cache are used at all.
bool Enabled();

// The cache folder for a textures folder (texture_replace_cache_folder, or
// <textures>/cache).
std::filesystem::path CacheFolder(const std::filesystem::path& textures_dir);

// Lists <textures>/replace (PNG and DDS files) the way the texture
// replacement indexes it.
std::vector<PackFile> ListPack(const std::filesystem::path& textures_dir);

// Loads the index (at once) and starts bringing it and the cache up to date in
// the background. Called again for the same folder and files: nothing new.
void Prepare(const std::filesystem::path& textures_dir, std::vector<PackFile> files);
// Prepare with ListPack's files.
void PrepareFolder(const std::filesystem::path& textures_dir);
// Stops the background work (it continues from where it stopped next time).
void Stop();
Progress GetProgress();

// The image size in the file's header, from the index - only while the file is
// still the one indexed (same size and time). False = not known: read the
// header.
bool IndexedImageSize(std::string_view name, uint32_t& width, uint32_t& height);

// The file decoded as RGBA8 (exactly what stb_image gives for the PNG), from
// the cache. False = not cached (yet) or stale: decode the file itself.
bool LoadCached(std::string_view name, std::vector<uint8_t>& rgba, uint32_t& width,
                uint32_t& height);

// Totals of LoadCached so far (for the loading logs): files, ns reading them,
// ns decoding them.
struct LoadStats {
  uint64_t loads = 0;
  uint64_t read_ns = 0;
  uint64_t decode_ns = 0;
};
LoadStats GetLoadStats();

}  // namespace rex::graphics::texture_pack
