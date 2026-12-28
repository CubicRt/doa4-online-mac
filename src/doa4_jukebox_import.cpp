#include "doa4_jukebox_import.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "doa4_durable.h"
#include "doa4_jukebox_adx.h"
#include "doa4_jukebox_containers.h"
#include "doa4_utf8.h"
#include "doa4_xdvdfs.h"

namespace doa4::jukebox_import {

namespace fs = std::filesystem;
namespace adx = doa4::jukebox::adx;
namespace containers = doa4::jukebox::containers;
namespace loudness = doa4::jukebox::loudness;
using doa4::jukebox::AudioFormat;
using doa4::jukebox::Catalog;
using doa4::jukebox::GameKey;
using doa4::jukebox::TrackInfo;

namespace {

constexpr size_t kCopyChunkBytes = 64u * 1024u;
constexpr size_t kMeterChunkFrames = 4096u;
constexpr size_t kMaxId3HeadBytes = 256u * 1024u;
constexpr size_t kMaxXwbWaveBytes = 256u * 1024u * 1024u;
constexpr uint64_t kSpaceMarginBytes = 4u * 1024u * 1024u;
constexpr uint32_t kDoax2XmaBlockSize = 2048u;
constexpr uint32_t kDoa3DummySlot = 26u;

struct Doax2WaveTarget {
  uint32_t wave_index;
  const char* id;
  const char* out_filename;
};

constexpr Doax2WaveTarget kDoax2XwbWaves[] = {
    {8u, "doax2:bgm_poledance_full", "bgm_poledance_full.wav"},
    {72u, "doax2:bgm_rmx_hak", "bgm_rmx_hak.wav"},
    {111u, "doax2:bgm_ending", "bgm_ending.wav"},
};

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool EndsWithIgnoreCaseAscii(std::string_view s, std::string_view suffix) {
  if (s.size() < suffix.size()) return false;
  return EqualsIgnoreCaseAscii(s.substr(s.size() - suffix.size()), suffix);
}

std::string StripExtension(std::string_view filename) {
  const size_t dot = filename.find_last_of('.');
  if (dot == std::string_view::npos || dot == 0u) return std::string(filename);
  return std::string(filename.substr(0, dot));
}

bool IsSafeSingleFilename(std::string_view name) {
  if (name.empty() || name == "." || name == "..") return false;
  for (unsigned char c : name) {
    if (c < 0x20u || c > 0x7Eu) return false;
    if (std::strchr("\\/:*?\"<>|", static_cast<char>(c)) != nullptr) return false;
  }
  if (name.back() == '.' || name.back() == ' ') return false;
  return true;
}

bool IsDummyEntryName(std::string_view name) {
  const std::string lower = ToLowerAscii(name);
  return lower == "dummy.adx" || lower == "dummy" || lower == "wwww.adx" || lower == "wwww";
}

void RemoveDirQuiet(const fs::path& dir) {
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void EmitProgress(const std::function<void(const MusicProgress&)>& cb, std::string_view phase,
                  int done, int total, float fraction) {
  if (!cb) return;
  MusicProgress p;
  p.phase = std::string(phase);
  p.done = done;
  p.total = total;
  p.fraction = std::clamp(fraction, 0.0f, 1.0f);
  cb(p);
}

bool IsCancelled(const std::function<bool()>& cancelled) {
  return cancelled && cancelled();
}

// Finds a direct child inside `dir` matching `name` ASCII case-insensitively.
fs::path FindChildCaseInsensitive(const fs::path& dir, std::string_view name) {
  const fs::path exact = dir / doa4::PathFromUtf8(name);
  std::error_code ec;
  if (fs::exists(exact, ec) && !ec) return exact;

  ec.clear();
  if (!fs::is_directory(dir, ec) || ec) return {};
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (ec) break;
    const std::string entry_name = doa4::Utf8(entry.path().filename());
    if (EqualsIgnoreCaseAscii(entry_name, name)) return entry.path();
  }
  return {};
}

// Resolves a '/'-separated relative path inside `root` ASCII case-insensitively.
fs::path FindRelPathCaseInsensitive(const fs::path& root, std::string_view rel_path) {
  fs::path cur = root;
  size_t pos = 0u;
  while (pos < rel_path.size()) {
    const size_t slash = rel_path.find('/', pos);
    const std::string_view part =
        (slash == std::string_view::npos) ? rel_path.substr(pos) : rel_path.substr(pos, slash - pos);
    if (!part.empty()) {
      cur = FindChildCaseInsensitive(cur, part);
      if (cur.empty()) return {};
    }
    if (slash == std::string_view::npos) break;
    pos = slash + 1u;
  }
  return cur;
}

std::string ParentDirOfRel(std::string_view path) {
  const size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) return {};
  return std::string(path.substr(0, slash));
}

std::string BasenameOfRel(std::string_view path) {
  const size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) return std::string(path);
  return std::string(path.substr(slash + 1u));
}

// Abstraction over reading a named binary blob from either a filesystem folder or an XDVDFS .iso.
struct SourceHandle {
  bool is_iso = false;
  fs::path folder_root;
  doa4::xdvdfs::FileSource iso_source;
  std::optional<doa4::xdvdfs::Volume> iso_volume;

  struct Blob {
    bool is_iso = false;
    fs::path disk_path;
    uint64_t iso_offset = 0;
    uint64_t size = 0;
    std::string filename;
  };

  bool OpenBlobReader(const Blob& blob, std::ifstream& file_out, containers::ReadAtFn& read_at) {
    if (blob.is_iso) {
      read_at = [this, off0 = blob.iso_offset, sz = blob.size](uint64_t off, void* dst,
                                                                size_t n) -> bool {
        if (off > sz || n > sz - off) return false;
        return iso_source.Read(off0 + off, dst, n);
      };
      return true;
    }

    file_out.close();
    file_out.clear();
    file_out.open(blob.disk_path, std::ios::binary);
    if (!file_out.is_open()) return false;
    read_at = [&file_out, sz = blob.size](uint64_t off, void* dst, size_t n) -> bool {
      if (off > sz || n > sz - off) return false;
      file_out.clear();
      file_out.seekg(static_cast<std::streamoff>(off), std::ios::beg);
      if (!file_out) return false;
      file_out.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
      return file_out.gcount() == static_cast<std::streamsize>(n);
    };
    return true;
  }

  std::optional<Blob> FindFile(std::initializer_list<std::string_view> candidates) const {
    if (is_iso) {
      if (!iso_volume) return std::nullopt;
      for (std::string_view rel : candidates) {
        if (const auto* entry = doa4::xdvdfs::FindFile(*iso_volume, rel)) {
          Blob b;
          b.is_iso = true;
          b.iso_offset = entry->offset;
          b.size = entry->size;
          b.filename = BasenameOfRel(entry->path);
          return b;
        }
      }
      return std::nullopt;
    }

    for (std::string_view rel : candidates) {
      const fs::path p = FindRelPathCaseInsensitive(folder_root, rel);
      if (p.empty()) continue;
      std::error_code ec;
      if (!fs::is_regular_file(p, ec) || ec) continue;
      const uint64_t sz = fs::file_size(p, ec);
      if (ec) continue;
      Blob b;
      b.is_iso = false;
      b.disk_path = p;
      b.size = sz;
      b.filename = doa4::Utf8(p.filename());
      return b;
    }
    return std::nullopt;
  }

  std::vector<Blob> FindMp3sInDirs(std::initializer_list<std::string_view> dirs) const {
    std::vector<Blob> found;
    if (is_iso) {
      if (!iso_volume) return found;
      for (std::string_view target_dir : dirs) {
        for (const auto& entry : iso_volume->entries) {
          if (entry.folder) continue;
          const std::string parent = ParentDirOfRel(entry.path);
          if (!EqualsIgnoreCaseAscii(parent, target_dir)) continue;
          const std::string base = BasenameOfRel(entry.path);
          if (!EndsWithIgnoreCaseAscii(base, ".mp3")) continue;
          if (!IsSafeSingleFilename(base)) continue;
          Blob b;
          b.is_iso = true;
          b.iso_offset = entry.offset;
          b.size = entry.size;
          b.filename = base;
          found.push_back(std::move(b));
        }
        if (!found.empty()) break;
      }
    } else {
      for (std::string_view target_dir : dirs) {
        const fs::path dir = FindRelPathCaseInsensitive(folder_root, target_dir);
        if (dir.empty()) continue;
        std::error_code ec;
        if (!fs::is_directory(dir, ec) || ec) continue;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
          if (ec) break;
          std::error_code fec;
          if (!entry.is_regular_file(fec) || fec) continue;
          const std::string base = doa4::Utf8(entry.path().filename());
          if (!EndsWithIgnoreCaseAscii(base, ".mp3")) continue;
          if (!IsSafeSingleFilename(base)) continue;
          const uint64_t sz = fs::file_size(entry.path(), fec);
          if (fec) continue;
          Blob b;
          b.is_iso = false;
          b.disk_path = entry.path();
          b.size = sz;
          b.filename = base;
          found.push_back(std::move(b));
        }
        if (!found.empty()) break;
      }
    }

    std::sort(found.begin(), found.end(), [](const Blob& a, const Blob& b) {
      return ToLowerAscii(a.filename) < ToLowerAscii(b.filename);
    });
    return found;
  }
};

MusicOutcome OpenSource(const fs::path& source, SourceHandle& out, std::string& detail) {
  if (source.empty()) {
    detail = "No source path specified";
    return MusicOutcome::kWrongSource;
  }
  std::error_code ec;
  if (!fs::exists(source, ec) || ec) {
    detail = "Source path does not exist";
    return MusicOutcome::kWrongSource;
  }
  if (fs::is_directory(source, ec) && !ec) {
    out.is_iso = false;
    out.folder_root = source;
    return MusicOutcome::kReady;
  }
  if (!fs::is_regular_file(source, ec) || ec) {
    detail = "Source must be a folder or disc image";
    return MusicOutcome::kWrongSource;
  }

  out.is_iso = true;
  if (!out.iso_source.Open(source)) {
    detail = "Unable to open disc image";
    return MusicOutcome::kReadError;
  }
  doa4::xdvdfs::Error err = doa4::xdvdfs::Error::kNone;
  out.iso_volume = doa4::xdvdfs::ReadVolume(out.iso_source, &err);
  if (!out.iso_volume) {
    if (err == doa4::xdvdfs::Error::kNotXbox) {
      detail = "Source file is not a valid Xbox disc image";
      return MusicOutcome::kWrongSource;
    }
    detail = "Disc image directory table is damaged";
    return MusicOutcome::kReadError;
  }
  return MusicOutcome::kReady;
}

MusicOutcome CopyRangeToFile(const containers::ReadAtFn& read_at, uint64_t start_off, uint64_t size,
                             const fs::path& dst, doa4::durable::Patience& patience,
                             const std::function<bool()>& cancelled, std::string& detail) {
  std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    detail = "Cannot create output file " + doa4::Utf8(dst.filename());
    return MusicOutcome::kNoWriteAccess;
  }
  std::vector<uint8_t> buf(kCopyChunkBytes);
  uint64_t done = 0u;
  while (done < size) {
    if (IsCancelled(cancelled)) {
      ofs.close();
      return MusicOutcome::kCancelled;
    }
    const size_t take = static_cast<size_t>(std::min<uint64_t>(buf.size(), size - done));
    if (!read_at(start_off + done, buf.data(), take)) {
      detail = "Failed reading source audio data";
      return MusicOutcome::kReadError;
    }
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(take));
    if (!ofs) {
      detail = "Failed writing staged audio file " + doa4::Utf8(dst.filename());
      return MusicOutcome::kNoWriteAccess;
    }
    done += take;
  }
  ofs.flush();
  const bool ok = ofs.good();
  ofs.close();
  if (!ok) {
    detail = "Failed flushing staged audio file " + doa4::Utf8(dst.filename());
    return MusicOutcome::kNoWriteAccess;
  }
  const std::string flush_err = doa4::durable::FlushFile(dst, &patience);
  if (!flush_err.empty()) {
    detail = flush_err;
    return MusicOutcome::kNoWriteAccess;
  }
  return MusicOutcome::kReady;
}

MusicOutcome CheckSpaceAndWriteAccess(const fs::path& jb_root, Game game, uint64_t required_bytes,
                                      std::string& detail) {
  std::error_code ec;
  fs::create_directories(jb_root, ec);
  if (ec) {
    detail = "Cannot create jukebox directory";
    return MusicOutcome::kNoWriteAccess;
  }

  const fs::path probe = jb_root / (std::string(GameKey(game)) + ".probe");
  const std::string werr = doa4::durable::WriteFile(probe, "1");
  if (!werr.empty()) {
    detail = werr;
    return MusicOutcome::kNoWriteAccess;
  }
  doa4::durable::Remove(probe);

  ec.clear();
  const auto sp = fs::space(jb_root, ec);
  if (!ec && sp.available < required_bytes) {
    detail = "Insufficient free disk space for music import";
    return MusicOutcome::kNoSpace;
  }
  return MusicOutcome::kReady;
}

void ApplyMeasurement(TrackInfo& track, const loudness::Measurement& m, double reference_lufs) {
  const auto gain = loudness::ComputeCalibratedGain(m, reference_lufs);
  track.lufs = std::isfinite(m.integrated_lufs) ? m.integrated_lufs : loudness::kAbsoluteGateLufs;
  track.peak = std::isfinite(m.sample_peak) ? m.sample_peak : 0.0f;
  track.gain_db = gain.gain_db;
  track.linear_gain = gain.linear_gain;
}

MusicOutcome MeasureAdxFile(const fs::path& adx_path, TrackInfo& track, double reference_lufs,
                            const std::function<bool()>& cancelled, std::string& detail) {
  adx::StreamDecoder dec;
  if (!dec.Open(adx_path)) {
    detail = "Invalid ADX v3 stream";
    return MusicOutcome::kReadError;
  }
  const adx::Header hdr = dec.header();
  loudness::Meter meter;
  meter.Reset(hdr.sample_rate, 2u);  // StreamDecoder emits interleaved stereo float.

  std::vector<float> pcm(kMeterChunkFrames * 2u);
  uint64_t decoded_frames = 0u;
  for (;;) {
    if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
    const size_t n = dec.ReadStereoFloat(pcm.data(), kMeterChunkFrames, false);
    if (n == 0u) break;
    meter.Feed(pcm.data(), n);
    decoded_frames += n;
  }
  dec.Close();

  const uint64_t total_frames64 = (hdr.total_samples > 0u) ? uint64_t(hdr.total_samples) : decoded_frames;
  const uint32_t total_frames = static_cast<uint32_t>(
      std::min<uint64_t>(total_frames64, std::numeric_limits<uint32_t>::max()));

  track.sample_rate = hdr.sample_rate;
  track.channels = hdr.channels;
  track.total_frames = total_frames;
  if (hdr.loop_enabled && hdr.loop_start_sample < total_frames) {
    const uint32_t loop_end =
        (total_frames > 0u) ? std::min(hdr.loop_end_sample, total_frames) : hdr.loop_end_sample;
    if (loop_end > hdr.loop_start_sample) {
      track.loop_start = hdr.loop_start_sample;
      track.loop_end = loop_end;
    } else {
      track.loop_start = 0u;
      track.loop_end = 0u;
    }
  } else {
    track.loop_start = 0u;
    track.loop_end = 0u;
  }

  ApplyMeasurement(track, meter.Finish(), reference_lufs);
  return MusicOutcome::kReady;
}

MusicOutcome ExtractAfsGame(Game game, SourceHandle& source, const fs::path& jb_root,
                            const fs::path& stage_dir, double reference_lufs,
                            const std::function<bool()>& cancelled,
                            const std::function<void(const MusicProgress&)>& progress,
                            std::vector<TrackInfo>& out_tracks, std::string& detail) {
  EmitProgress(progress, "Checking source", 0, 0, 0.0f);
  if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;

  const auto afs_blob = source.FindFile({"bgm.afs", "DOA2/bgm.afs", "DOA3/bgm.afs",
                                         "sound/bgm.afs", "dat/sound/bgm.afs"});
  if (!afs_blob) {
    detail = "Could not find bgm.afs in source";
    return MusicOutcome::kWrongSource;
  }

  std::ifstream afs_file;
  containers::ReadAtFn read_at;
  if (!source.OpenBlobReader(*afs_blob, afs_file, read_at)) {
    detail = "Failed to open bgm.afs";
    return MusicOutcome::kReadError;
  }

  std::vector<containers::AfsEntry> entries;
  if (!containers::ParseAfsTable(read_at, afs_blob->size, entries)) {
    detail = "Invalid or damaged bgm.afs archive table";
    return MusicOutcome::kReadError;
  }

  Catalog catalog;
  const auto curated_span = catalog.TracksFor(game);
  std::unordered_map<std::string, const TrackInfo*> curated_by_stem;
  curated_by_stem.reserve(curated_span.size());
  const std::string prefix = std::string(GameKey(game)) + ":";
  for (const TrackInfo& t : curated_span) {
    if (t.id.size() > prefix.size() && t.id.starts_with(prefix)) {
      curated_by_stem.emplace(ToLowerAscii(t.id.substr(prefix.size())), &t);
    }
  }

  struct PlannedEntry {
    size_t index = 0;
    const containers::AfsEntry* entry = nullptr;
    const TrackInfo* curated = nullptr;
    std::string id;
    std::string stem;
    std::string filename;
  };

  std::vector<PlannedEntry> plan;
  plan.reserve(entries.size());
  std::unordered_set<std::string> seen_ids;
  uint64_t required_bytes = kSpaceMarginBytes;

  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& e = entries[i];
    if (e.size == 0u) continue;
    if (game == Game::kDoa3 && i == kDoa3DummySlot &&
        (e.name.empty() || IsDummyEntryName(e.name))) {
      continue;
    }

    const std::string clean_base = BasenameOfRel(e.name);
    if (!clean_base.empty() && IsDummyEntryName(clean_base)) continue;

    const TrackInfo* curated = nullptr;
    std::string stem;
    if (!clean_base.empty()) {
      if (!IsSafeSingleFilename(clean_base)) continue;
      stem = StripExtension(clean_base);
      const std::string stem_lower = ToLowerAscii(stem);
      if (const auto it = curated_by_stem.find(stem_lower); it != curated_by_stem.end()) {
        curated = it->second;
      }
      if (game == Game::kDoa2u && i == 34u && stem_lower == "bgm_doa2_he_end") {
        continue;
      }
    } else {
      // Nameless AFS (e.g. DOA3 retail bgm.afs): match slot-for-slot against curated catalog.
      if (i < curated_span.size()) {
        curated = &curated_span[i];
        stem = curated->id.substr(prefix.size());
      } else {
        continue;
      }
    }

    const std::string id = curated ? curated->id : (prefix + ToLowerAscii(stem));
    if (!seen_ids.insert(id).second) continue;  // deduplicates DOA2U slot 34 & any duplicate entries

    std::string filename = stem + ".adx";
    if (!IsSafeSingleFilename(filename)) continue;

    PlannedEntry p;
    p.index = i;
    p.entry = &e;
    p.curated = curated;
    p.id = id;
    p.stem = stem;
    p.filename = std::move(filename);
    required_bytes += e.size;
    plan.push_back(std::move(p));
  }

  if (plan.empty()) {
    detail = "No usable audio entries found in bgm.afs";
    return MusicOutcome::kWrongSource;
  }

  const auto preflight = CheckSpaceAndWriteAccess(jb_root, game, required_bytes, detail);
  if (preflight != MusicOutcome::kReady) return preflight;

  std::error_code ec;
  fs::create_directories(stage_dir, ec);
  if (ec) {
    detail = "Cannot create staging directory";
    return MusicOutcome::kNoWriteAccess;
  }

  const int total = static_cast<int>(plan.size());
  doa4::durable::Patience patience;
  out_tracks.clear();
  out_tracks.reserve(plan.size());

  for (int i = 0; i < total; ++i) {
    if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
    const auto& p = plan[static_cast<size_t>(i)];
    const float frac = 0.05f + 0.90f * (static_cast<float>(i) / static_cast<float>(total));
    EmitProgress(progress, "Extracting", i, total, frac);

    const fs::path dst = stage_dir / doa4::PathFromUtf8(p.filename);
    const auto copy_res = CopyRangeToFile(read_at, p.entry->offset, p.entry->size, dst, patience,
                                          cancelled, detail);
    if (copy_res != MusicOutcome::kReady) return copy_res;

    TrackInfo track;
    if (p.curated) {
      track = *p.curated;
    } else {
      track.id = p.id;
      track.title = p.stem;
      track.subtitle = doa4::jukebox::GameDisplayName(game);
      track.category = "Character";
      track.game = game;
      track.format = AudioFormat::kAdx;
      track.default_in_pool = true;
    }
    track.available = true;
    track.file_path = doa4::PathFromUtf8(p.filename);

    std::string adx_detail;
    const auto meas_res = MeasureAdxFile(dst, track, reference_lufs, cancelled, adx_detail);
    if (meas_res == MusicOutcome::kCancelled) return MusicOutcome::kCancelled;
    if (meas_res != MusicOutcome::kReady) {
      // Skip non-ADX dummy/padding entries gracefully.
      doa4::durable::Remove(dst);
      continue;
    }

    out_tracks.push_back(std::move(track));
    const float done_frac = 0.05f + 0.90f * (static_cast<float>(i + 1) / static_cast<float>(total));
    EmitProgress(progress, "Extracting", i + 1, total, done_frac);
  }

  if (out_tracks.empty()) {
    detail = "No valid ADX v3 tracks found in bgm.afs";
    return MusicOutcome::kWrongSource;
  }
  return MusicOutcome::kReady;
}

MusicOutcome ReadId3FromStagedMp3(const fs::path& mp3_path, containers::Id3Tags& tags) {
  std::error_code ec;
  const uint64_t fsz = fs::file_size(mp3_path, ec);
  if (ec) return MusicOutcome::kReadError;

  std::ifstream ifs(mp3_path, std::ios::binary);
  if (!ifs.is_open()) return MusicOutcome::kReadError;

  const size_t head_len = static_cast<size_t>(std::min<uint64_t>(fsz, kMaxId3HeadBytes));
  std::vector<uint8_t> head(head_len);
  if (head_len > 0u) {
    ifs.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head_len));
    if (ifs.gcount() != static_cast<std::streamsize>(head_len)) return MusicOutcome::kReadError;
  }

  std::vector<uint8_t> tail;
  if (fsz >= 128u) {
    tail.resize(128u);
    ifs.clear();
    ifs.seekg(static_cast<std::streamoff>(fsz - 128u), std::ios::beg);
    ifs.read(reinterpret_cast<char*>(tail.data()), 128);
    if (ifs.gcount() != 128) tail.clear();
  }

  tags = containers::ParseId3Tags(head, tail);
  return MusicOutcome::kReady;
}

MusicOutcome ExtractDoax2(SourceHandle& source, const fs::path& jb_root, const fs::path& stage_dir,
                          double reference_lufs, const DecodeCallbacks& decoders,
                          const std::function<bool()>& cancelled,
                          const std::function<void(const MusicProgress&)>& progress,
                          std::vector<TrackInfo>& out_tracks, std::string& detail) {
  EmitProgress(progress, "Checking source", 0, 0, 0.0f);
  if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;

  const auto mp3s = source.FindMp3sInDirs({"dat/sound/songs", "sound/songs", "songs"});
  const auto xwb_blob =
      source.FindFile({"dat/sound/bgm_stream.xwb", "sound/bgm_stream.xwb", "bgm_stream.xwb"});
  if (mp3s.empty() && !xwb_blob) {
    detail = "Could not find DOAX2 songs (*.mp3) or bgm_stream.xwb";
    return MusicOutcome::kWrongSource;
  }

  if (!mp3s.empty() && !decoders.decode_mp3) {
    detail = "MP3 decoder callback is not configured";
    return MusicOutcome::kFailed;
  }
  if (xwb_blob && !decoders.decode_xma) {
    detail = "XMA2 decoder callback is not configured";
    return MusicOutcome::kFailed;
  }

  std::ifstream xwb_file;
  containers::ReadAtFn xwb_read_at;
  std::optional<containers::XwbInfo> xwb_info;
  uint64_t required_bytes = kSpaceMarginBytes;
  for (const auto& m : mp3s) required_bytes += m.size;

  if (xwb_blob) {
    if (!source.OpenBlobReader(*xwb_blob, xwb_file, xwb_read_at)) {
      detail = "Failed to open DOAX2 bgm_stream.xwb";
      return MusicOutcome::kReadError;
    }
    xwb_info = containers::ParseXwbHeader(xwb_read_at, xwb_blob->size);
    if (!xwb_info) {
      detail = "Invalid or damaged DOAX2 bgm_stream.xwb header";
      return MusicOutcome::kReadError;
    }
    for (const auto& target : kDoax2XwbWaves) {
      if (target.wave_index >= xwb_info->entries.size()) {
        detail = "DOAX2 bgm_stream.xwb is missing expected wave index " +
                 std::to_string(target.wave_index);
        return MusicOutcome::kReadError;
      }
      const auto& we = xwb_info->entries[target.wave_index];
      const uint64_t est_wav = uint64_t(we.duration_samples) * uint64_t(std::max<uint8_t>(1u, we.channels)) * 2u;
      required_bytes += std::max<uint64_t>(est_wav, uint64_t(we.play_length) * 4u);
    }
  }

  const auto preflight = CheckSpaceAndWriteAccess(jb_root, Game::kDoaX2, required_bytes, detail);
  if (preflight != MusicOutcome::kReady) return preflight;

  std::error_code ec;
  fs::create_directories(stage_dir, ec);
  if (ec) {
    detail = "Cannot create staging directory";
    return MusicOutcome::kNoWriteAccess;
  }

  Catalog catalog;
  const auto curated_span = catalog.TracksFor(Game::kDoaX2);
  std::unordered_map<std::string, const TrackInfo*> curated_by_stem;
  std::unordered_map<std::string, const TrackInfo*> curated_by_id;
  constexpr std::string_view kPrefix = "doax2:";
  for (const TrackInfo& t : curated_span) {
    curated_by_id.emplace(t.id, &t);
    if (t.id.size() > kPrefix.size() && t.id.starts_with(kPrefix)) {
      curated_by_stem.emplace(ToLowerAscii(t.id.substr(kPrefix.size())), &t);
    }
  }

  const int wave_count = xwb_blob ? static_cast<int>(std::size(kDoax2XwbWaves)) : 0;
  const int total = static_cast<int>(mp3s.size()) + wave_count;
  int done = 0;
  doa4::durable::Patience patience;
  out_tracks.clear();
  out_tracks.reserve(static_cast<size_t>(total));

  // 1. Copy and calibrate licensed MP3 songs.
  for (const auto& blob : mp3s) {
    if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
    const float frac = 0.05f + 0.90f * (static_cast<float>(done) / static_cast<float>(total));
    EmitProgress(progress, "Extracting", done, total, frac);

    std::ifstream mp3_file;
    containers::ReadAtFn mp3_read_at;
    if (!source.OpenBlobReader(blob, mp3_file, mp3_read_at)) {
      detail = "Failed to open MP3 file " + blob.filename;
      return MusicOutcome::kReadError;
    }

    const fs::path dst = stage_dir / doa4::PathFromUtf8(blob.filename);
    const auto copy_res =
        CopyRangeToFile(mp3_read_at, 0u, blob.size, dst, patience, cancelled, detail);
    mp3_file.close();
    if (copy_res != MusicOutcome::kReady) return copy_res;

    containers::Id3Tags tags;
    if (const auto id3_res = ReadId3FromStagedMp3(dst, tags); id3_res != MusicOutcome::kReady) {
      detail = "Failed reading MP3 metadata for " + blob.filename;
      return id3_res;
    }

    const std::string stem = StripExtension(blob.filename);
    const TrackInfo* curated = nullptr;
    if (const auto it = curated_by_stem.find(ToLowerAscii(stem)); it != curated_by_stem.end()) {
      curated = it->second;
    }

    TrackInfo track;
    if (curated) {
      track = *curated;
    } else {
      track.id = std::string(kPrefix) + stem;
      track.title = stem;
      track.subtitle = "DOAX2";
      track.category = "Song";
      track.game = Game::kDoaX2;
      track.format = AudioFormat::kMp3;
      track.default_in_pool = true;
    }
    if (!tags.title.empty()) track.title = tags.title;
    if (!tags.artist.empty()) track.subtitle = tags.artist;
    track.available = true;
    track.file_path = doa4::PathFromUtf8(blob.filename);
    track.loop_start = 0u;
    track.loop_end = 0u;

    loudness::Meter meter;
    bool meter_init = false;
    bool format_error = false;
    uint32_t sample_rate = 0u;
    uint32_t channels = 0u;
    uint64_t total_frames64 = 0u;

    PcmFloatSink sink = [&](const float* interleaved, size_t frames, uint32_t sr,
                            uint32_t ch) -> bool {
      if (IsCancelled(cancelled)) return false;
      if (frames == 0u) return true;
      if (!interleaved || sr == 0u || ch == 0u || ch > 8u) {
        format_error = true;
        return false;
      }
      if (!meter_init) {
        sample_rate = sr;
        channels = ch;
        meter.Reset(sr, ch);
        meter_init = true;
      } else if (sr != sample_rate || ch != channels) {
        format_error = true;
        return false;
      }
      meter.Feed(interleaved, frames);
      total_frames64 += frames;
      return true;
    };

    const bool decoded_ok = decoders.decode_mp3(dst, sink);
    if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
    if (!decoded_ok || format_error || !meter_init) {
      detail = "Failed decoding MP3 " + blob.filename;
      return MusicOutcome::kReadError;
    }

    track.sample_rate = sample_rate;
    track.channels = channels;
    track.total_frames = static_cast<uint32_t>(
        std::min<uint64_t>(total_frames64, std::numeric_limits<uint32_t>::max()));
    ApplyMeasurement(track, meter.Finish(), reference_lufs);

    out_tracks.push_back(std::move(track));
    ++done;
    const float done_frac = 0.05f + 0.90f * (static_cast<float>(done) / static_cast<float>(total));
    EmitProgress(progress, "Extracting", done, total, done_frac);
  }

  // 2. Decode original XMA2 BGM waves (8, 72, 111) to 16-bit PCM WAV and calibrate.
  if (xwb_blob && xwb_info) {
    std::vector<float> meter_buf;
    for (const auto& target : kDoax2XwbWaves) {
      if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
      const float frac = 0.05f + 0.90f * (static_cast<float>(done) / static_cast<float>(total));
      EmitProgress(progress, "Extracting", done, total, frac);

      const auto& we = xwb_info->entries[target.wave_index];
      const uint64_t wave_off = uint64_t(xwb_info->data_segment_offset) + uint64_t(we.play_offset);
      if (we.play_length == 0u || we.play_length > kMaxXwbWaveBytes ||
          wave_off > xwb_blob->size || we.play_length > xwb_blob->size - wave_off) {
        detail = "Corrupt XMA2 wave bounds for " + std::string(target.out_filename);
        return MusicOutcome::kReadError;
      }

      std::vector<uint8_t> raw_wave(we.play_length);
      if (!xwb_read_at(wave_off, raw_wave.data(), raw_wave.size())) {
        detail = "Failed reading XMA2 wave " + std::string(target.out_filename);
        return MusicOutcome::kReadError;
      }

      if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
      auto decoded = decoders.decode_xma(raw_wave, we.sample_rate, we.channels, kDoax2XmaBlockSize);
      if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
      if (!decoded || decoded->sample_rate == 0u || decoded->channels == 0u ||
          decoded->channels > 8u || (decoded->samples.size() % decoded->channels) != 0u) {
        detail = "Failed decoding XMA2 wave " + std::string(target.out_filename);
        return MusicOutcome::kReadError;
      }

      const size_t total_frames_sz = decoded->samples.size() / decoded->channels;
      if (total_frames_sz > std::numeric_limits<uint32_t>::max()) {
        detail = "Decoded WAV exceeds 32-bit frame limit";
        return MusicOutcome::kFailed;
      }

      const fs::path wav_path = stage_dir / doa4::PathFromUtf8(target.out_filename);
      if (!containers::WriteWavPcm16(wav_path, decoded->samples.data(), total_frames_sz,
                                     decoded->sample_rate, decoded->channels)) {
        detail = "Failed writing WAV file " + std::string(target.out_filename);
        return MusicOutcome::kNoWriteAccess;
      }
      const std::string flush_err = doa4::durable::FlushFile(wav_path, &patience);
      if (!flush_err.empty()) {
        detail = flush_err;
        return MusicOutcome::kNoWriteAccess;
      }

      loudness::Meter meter;
      meter.Reset(decoded->sample_rate, decoded->channels);
      const size_t ch = decoded->channels;
      meter_buf.resize(std::min<size_t>(kMeterChunkFrames, std::max<size_t>(1u, total_frames_sz)) * ch);
      size_t frame_pos = 0u;
      while (frame_pos < total_frames_sz) {
        if (IsCancelled(cancelled)) return MusicOutcome::kCancelled;
        const size_t take = std::min<size_t>(kMeterChunkFrames, total_frames_sz - frame_pos);
        const int16_t* src_pcm = decoded->samples.data() + frame_pos * ch;
        const size_t sample_count = take * ch;
        for (size_t s = 0; s < sample_count; ++s) {
          meter_buf[s] = static_cast<float>(src_pcm[s]) / 32768.0f;
        }
        meter.Feed(meter_buf.data(), take);
        frame_pos += take;
      }

      const uint32_t total_frames = static_cast<uint32_t>(total_frames_sz);
      TrackInfo track;
      if (const auto it = curated_by_id.find(target.id); it != curated_by_id.end()) {
        track = *it->second;
      } else {
        track.id = target.id;
        track.title = StripExtension(target.out_filename);
        track.subtitle = "DOAX2 Original";
        track.category = "Bonus";
        track.game = Game::kDoaX2;
        track.format = AudioFormat::kWav;
        track.default_in_pool = (target.wave_index != 111u);
      }
      track.available = true;
      track.file_path = doa4::PathFromUtf8(target.out_filename);
      track.sample_rate = decoded->sample_rate;
      track.channels = decoded->channels;
      track.total_frames = total_frames;
      track.loop_start = 0u;
      track.loop_end = 0u;
      if (we.loop_length > 0u && total_frames > 0u && we.loop_start < total_frames) {
        const uint64_t raw_end = uint64_t(we.loop_start) + uint64_t(we.loop_length);
        const uint32_t clamped_end = static_cast<uint32_t>(std::min<uint64_t>(raw_end, total_frames));
        if (clamped_end > we.loop_start) {
          track.loop_start = we.loop_start;
          track.loop_end = clamped_end;
        }
      }
      ApplyMeasurement(track, meter.Finish(), reference_lufs);

      out_tracks.push_back(std::move(track));
      ++done;
      const float done_frac = 0.05f + 0.90f * (static_cast<float>(done) / static_cast<float>(total));
      EmitProgress(progress, "Extracting", done, total, done_frac);
    }
  }

  return MusicOutcome::kReady;
}

}  // namespace

MusicResult ImportGameMusic(Game game, const fs::path& source, const fs::path& user_data,
                            double reference_lufs, const DecodeCallbacks& decoders,
                            const std::function<bool()>& cancelled,
                            const std::function<void(const MusicProgress&)>& progress,
                            const std::function<void(Game)>& before_swap_release,
                            const std::function<void(Game)>& after_swap) {
  MusicResult res;
  if (game != Game::kDoa2u && game != Game::kDoa3 && game != Game::kDoaX2) {
    res.outcome = MusicOutcome::kFailed;
    res.detail = "Unsupported game for music import";
    return res;
  }
  if (user_data.empty()) {
    res.outcome = MusicOutcome::kNoWriteAccess;
    res.detail = "User data directory is empty";
    return res;
  }

  SourceHandle src;
  const auto open_outcome = OpenSource(source, src, res.detail);
  if (open_outcome != MusicOutcome::kReady) {
    res.outcome = open_outcome;
    return res;
  }

  const fs::path jb_root = user_data / "jukebox";
  const std::string key = GameKey(game);
  const fs::path final_dir = jb_root / key;
  const fs::path stage_dir = jb_root / (key + ".new");
  const fs::path old_dir = jb_root / (key + ".old");

  // Clear any stale .new left by an interrupted run only after verifying the source exists.
  // Note: actual creation happens after space/write checks inside the extractor.
  std::vector<TrackInfo> tracks;
  bool stage_touched = false;

  auto cleanup_stage = [&]() {
    if (stage_touched) RemoveDirQuiet(stage_dir);
  };

  // Validate source before wiping any stale .new directory.
  if (game == Game::kDoa2u || game == Game::kDoa3) {
    const auto afs_check = src.FindFile({"bgm.afs", "DOA2/bgm.afs", "DOA3/bgm.afs",
                                         "sound/bgm.afs", "dat/sound/bgm.afs"});
    if (!afs_check) {
      res.outcome = MusicOutcome::kWrongSource;
      res.detail = "Could not find bgm.afs in source";
      return res;
    }
  } else {
    const auto mp3_check = src.FindMp3sInDirs({"dat/sound/songs", "sound/songs", "songs"});
    const auto xwb_check =
        src.FindFile({"dat/sound/bgm_stream.xwb", "sound/bgm_stream.xwb", "bgm_stream.xwb"});
    if (mp3_check.empty() && !xwb_check) {
      res.outcome = MusicOutcome::kWrongSource;
      res.detail = "Could not find DOAX2 songs (*.mp3) or bgm_stream.xwb";
      return res;
    }
  }

  RemoveDirQuiet(stage_dir);
  stage_touched = true;

  MusicOutcome extract_outcome = MusicOutcome::kFailed;
  if (game == Game::kDoa2u || game == Game::kDoa3) {
    extract_outcome = ExtractAfsGame(game, src, jb_root, stage_dir, reference_lufs, cancelled,
                                     progress, tracks, res.detail);
  } else {
    extract_outcome = ExtractDoax2(src, jb_root, stage_dir, reference_lufs, decoders, cancelled,
                                   progress, tracks, res.detail);
  }
  if (extract_outcome != MusicOutcome::kReady) {
    cleanup_stage();
    res.outcome = extract_outcome;
    return res;
  }

  if (IsCancelled(cancelled)) {
    cleanup_stage();
    res.outcome = MusicOutcome::kCancelled;
    res.detail = "Import cancelled";
    return res;
  }

  const int track_count = static_cast<int>(tracks.size());
  EmitProgress(progress, "Writing manifest", track_count, track_count, 0.96f);
  if (!doa4::jukebox::WriteGameManifest(stage_dir / "manifest.json", game, tracks)) {
    cleanup_stage();
    res.outcome = MusicOutcome::kNoWriteAccess;
    res.detail = "Failed writing manifest.json";
    return res;
  }
  doa4::durable::FlushDir(stage_dir);

  if (IsCancelled(cancelled)) {
    cleanup_stage();
    res.outcome = MusicOutcome::kCancelled;
    res.detail = "Import cancelled";
    return res;
  }

  EmitProgress(progress, "Swapping", track_count, track_count, 0.98f);
  if (IsCancelled(cancelled)) {
    cleanup_stage();
    res.outcome = MusicOutcome::kCancelled;
    res.detail = "Import cancelled";
    return res;
  }
  // Release open playback handles on the existing <game> folder BEFORE moving it,
  // and guarantee `after_swap` fires on every exit path once `before_swap_release` has run.
  struct SwapGuard {
    Game game;
    const std::function<void(Game)>* fn = nullptr;
    ~SwapGuard() {
      if (fn && *fn) (*fn)(game);
    }
  } swap_guard{game, nullptr};
  if (after_swap) {
    swap_guard.fn = &after_swap;
  }
  if (before_swap_release) {
    before_swap_release(game);
  }
  if (IsCancelled(cancelled)) {
    cleanup_stage();
    res.outcome = MusicOutcome::kCancelled;
    res.detail = "Import cancelled";
    return res;
  }

  RemoveDirQuiet(old_dir);
  std::error_code ec;
  const bool had_existing = fs::exists(final_dir, ec) && !ec;
  if (had_existing) {
    const std::string move_old_err = doa4::durable::Rename(final_dir, old_dir);
    if (!move_old_err.empty()) {
      cleanup_stage();
      res.outcome = MusicOutcome::kFailed;
      res.detail = move_old_err;
      return res;
    }
  }

  const std::string swap_err = doa4::durable::Rename(stage_dir, final_dir);
  if (!swap_err.empty()) {
    std::string rollback_note;
    if (had_existing) {
      const std::string rollback_err = doa4::durable::Rename(old_dir, final_dir);
      if (!rollback_err.empty()) {
        rollback_note = " (rollback failed; previous music kept in " + std::string(GameKey(game)) +
                        ".old: " + rollback_err + ")";
      }
    }
    cleanup_stage();
    res.outcome = MusicOutcome::kFailed;
    res.detail = swap_err + rollback_note;
    return res;
  }

  if (had_existing) {
    RemoveDirQuiet(old_dir);
  }
  doa4::durable::FlushDir(jb_root);

  EmitProgress(progress, "Done", track_count, track_count, 1.0f);
  res.outcome = MusicOutcome::kReady;
  res.tracks_imported = track_count;
  res.detail.clear();
  return res;
}

// ---- Runner ------------------------------------------------------------------------------------

struct Runner::State {
  mutable std::mutex mu;
  std::condition_variable cv;
  std::atomic<bool> cancel{false};
  std::atomic<bool> disarmed{false};
  bool busy = false;
  bool exited = false;
  MusicProgress progress;
  std::optional<MusicResult> result;
  std::function<void(std::function<void()>)> post;
  std::function<void(const MusicProgress&)> on_progress;
  std::function<void(const MusicResult&)> on_result;
};

Runner::~Runner() {
  Shutdown(std::chrono::milliseconds(5000));
}

bool Runner::Start(RunRequest request) {
  std::lock_guard<std::mutex> lk(state_mu_);
  if (state_) {
    std::lock_guard<std::mutex> slk(state_->mu);
    if (state_->busy) return false;
  }
  if (worker_.joinable()) {
    worker_.join();
  }
  auto state = std::make_shared<State>();
  state->busy = true;
  state->post = std::move(request.post);
  state->on_progress = std::move(request.on_progress);
  state->on_result = std::move(request.on_result);
  state_ = state;

  auto dispatch = [](const std::shared_ptr<State>& st, std::function<void()> fn) {
    if (st->disarmed.load(std::memory_order_acquire)) return;
    if (st->post) {
      st->post([st, fn = std::move(fn)]() mutable {
        if (!st->disarmed.load(std::memory_order_acquire)) fn();
      });
    } else {
      fn();
    }
  };

  const Game game = request.game;
  fs::path source = std::move(request.source);
  fs::path user_data = std::move(request.user_data);
  const double ref_lufs = request.reference_lufs;
  DecodeCallbacks decoders = std::move(request.decoders);
  auto before_swap = std::move(request.before_swap_release);
  auto after_swap = std::move(request.after_swap);

  worker_ = std::thread([state, dispatch, game, source = std::move(source),
                         user_data = std::move(user_data), ref_lufs,
                         decoders = std::move(decoders),
                         before_swap = std::move(before_swap),
                         after_swap = std::move(after_swap)]() mutable {
    MusicResult res;
    bool before_ran = false;
    try {
      res = ImportGameMusic(
          game, source, user_data, ref_lufs, decoders,
          [&state]() { return state->cancel.load(std::memory_order_acquire); },
          [&state, &dispatch](const MusicProgress& p) {
            {
              std::lock_guard<std::mutex> lk(state->mu);
              state->progress = p;
            }
            if (state->on_progress) {
              dispatch(state, [state, p]() {
                if (state->on_progress) state->on_progress(p);
              });
            }
          },
          [&state, &before_swap, &before_ran](Game g) {
            if (state->disarmed.load(std::memory_order_acquire) ||
                state->cancel.load(std::memory_order_acquire)) {
              return;
            }
            before_ran = true;
            if (before_swap) before_swap(g);
          },
          [&state, &after_swap, &before_ran](Game g) {
            if (!before_ran || state->disarmed.load(std::memory_order_acquire)) {
              return;
            }
            if (after_swap) after_swap(g);
          });
    } catch (const std::exception& ex) {
      res.outcome = MusicOutcome::kFailed;
      res.detail = ex.what();
    } catch (...) {
      res.outcome = MusicOutcome::kFailed;
      res.detail = "Unexpected error during music import";
    }

    bool notify_result = false;
    {
      std::lock_guard<std::mutex> lk(state->mu);
      state->result = res;
      state->busy = false;
      state->exited = true;
      notify_result = static_cast<bool>(state->on_result);
    }
    state->cv.notify_all();

    if (notify_result) {
      try {
        dispatch(state, [state, res]() {
          if (state->on_result) state->on_result(res);
        });
      } catch (...) {
      }
    }
  });

  return true;
}

void Runner::Cancel() {
  std::shared_ptr<State> state;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    state = state_;
  }
  if (state) {
    state->cancel.store(true, std::memory_order_release);
  }
}

bool Runner::Shutdown(std::chrono::milliseconds bound) {
  std::shared_ptr<State> state;
  std::thread to_finish;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    state = state_;
    if (worker_.joinable()) {
      to_finish = std::move(worker_);
    }
  }

  if (state) {
    state->cancel.store(true, std::memory_order_release);
    state->disarmed.store(true, std::memory_order_release);
  }

  if (!to_finish.joinable()) {
    return true;
  }

  if (to_finish.get_id() == std::this_thread::get_id()) {
    to_finish.detach();
    return false;
  }

  bool exited = true;
  if (state) {
    std::unique_lock<std::mutex> lk(state->mu);
    exited = state->cv.wait_for(lk, bound, [&state]() { return state->exited; });
  }

  if (exited) {
    to_finish.join();
    return true;
  }
  to_finish.detach();
  return false;
}

bool Runner::busy() const {
  std::shared_ptr<State> state;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    state = state_;
  }
  if (!state) return false;
  std::lock_guard<std::mutex> lk(state->mu);
  return state->busy;
}

MusicProgress Runner::progress() const {
  std::shared_ptr<State> state;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    state = state_;
  }
  if (!state) return {};
  std::lock_guard<std::mutex> lk(state->mu);
  return state->progress;
}

std::optional<MusicResult> Runner::result() const {
  std::shared_ptr<State> state;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    state = state_;
  }
  if (!state) return std::nullopt;
  std::lock_guard<std::mutex> lk(state->mu);
  return state->result;
}

void Runner::Reset() {
  std::shared_ptr<State> state;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    state = state_;
  }
  if (!state) return;
  std::lock_guard<std::mutex> lk(state->mu);
  if (state->busy) return;
  state->progress = {};
  state->result.reset();
  state->cancel.store(false, std::memory_order_release);
}

}  // namespace doa4::jukebox_import
