// Copyright 2026 Timon Gentzsch

#include "include/media/attachments.h"

#include <openssl/evp.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "include/core/capture.h"
#include "include/core/checked.h"
#include "include/core/env.h"
#include "include/core/fs.h"
#include "include/core/limits.h"
#include "include/core/strings.h"
#include "include/core/thread_annotations.h"

namespace uagent {

namespace {

// Extension to MIME type. Also read backwards to name a saved image, so the
// first entry for a type is the one its files get (.jpg, never .jpeg).
constexpr std::pair<const char*, const char*> kTypes[] = {
    {".png", kPngMime},
    {".jpg", kJpegMime},
    {".jpeg", kJpegMime},
    {".webp", kWebpMime},
    {".gif", kGifMime},
    {".heic", "image/heic"},
    {".heif", "image/heif"},
    {".svg", "image/svg+xml"},
    {".pdf", "application/pdf"},
    {".txt", "text/plain"},
    {".md", "text/markdown"},
    {".json", "application/json"},
    {".html", "text/html"},
    {".xml", "application/xml"},
    {".csv", "text/csv"},
    {".tsv", "text/tsv"},
    {".doc", "application/msword"},
    {".docx",
     "application/"
     "vnd.openxmlformats-officedocument.wordprocessingml.document"},
    {".rtf", "application/rtf"},
    {".odt", "application/vnd.oasis.opendocument.text"},
    {".ppt", "application/vnd.ms-powerpoint"},
    {".pptx",
     "application/"
     "vnd.openxmlformats-officedocument.presentationml.presentation"},
    {".xls", "application/vnd.ms-excel"},
    {".xlsx",
     "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
    {".mp3", "audio/mpeg"},
    {".wav", "audio/wav"},
    {".ogg", "audio/ogg"},
    {".oga", "audio/ogg"},
    {".flac", "audio/flac"},
    {".m4a", "audio/mp4"},
    {".opus", "audio/opus"},
    {".aac", "audio/aac"},
    {".aiff", "audio/aiff"},
    {".aif", "audio/aiff"},
    {".mp4", "video/mp4"},
    {".mov", "video/quicktime"},
    {".webm", "video/webm"},
    {".mpeg", "video/mpeg"},
    {".mpg", "video/mpeg"},
};

}  // namespace

// Empty for anything that is not an image.
std::string ImageExtension(const std::string& mime) {
  if (!std::string_view(mime).starts_with("image/")) return "";
  for (const auto& [suffix, value] : kTypes) {
    if (mime == value) return suffix;
  }
  return "";
}

std::string RasterMime(std::string_view bytes) {
  if (bytes.size() >= 24 &&
      bytes.starts_with(std::string_view("\x89PNG\r\n\x1a\n", 8)) &&
      bytes.substr(12, 4) == "IHDR") {
    return kPngMime;
  }
  if (bytes.size() >= 4 &&
      bytes.starts_with(std::string_view("\xff\xd8\xff", 3))) {
    return kJpegMime;
  }
  if (bytes.size() >= 13 &&
      (bytes.starts_with("GIF87a") || bytes.starts_with("GIF89a"))) {
    return kGifMime;
  }
  if (bytes.size() >= 16 && bytes.starts_with("RIFF") &&
      bytes.substr(8, 4) == "WEBP") {
    return kWebpMime;
  }
  // HEIC/HEIF stills share the ISO BMFF `ftyp` header with MP4 video, so the
  // brand at offset 8 decides: still-photo brands in, video brands out.
  if (bytes.size() >= 12 && bytes.substr(4, 4) == "ftyp") {
    const std::string_view brand = bytes.substr(8, 4);
    for (std::string_view still : {"heic", "heix", "hevc", "hevx", "heim",
                                   "heis", "hevm", "hevs", "mif1", "msf1"}) {
      if (brand == still) return "image/heic";
    }
  }
  return {};
}

bool RasterSize(std::string_view bytes, int& width, int& height) {
  width = height = 0;
  const auto at = [&](size_t i) {
    return i < bytes.size()
               ? static_cast<uint32_t>(static_cast<unsigned char>(bytes[i]))
               : 0u;
  };
  const auto be16 = [&](size_t i) { return at(i) << 8 | at(i + 1); };
  const auto le16 = [&](size_t i) { return at(i) | at(i + 1) << 8; };
  const auto le24 = [&](size_t i) { return le16(i) | at(i + 2) << 16; };
  const auto set = [&](uint32_t w, uint32_t h, size_t needed) {
    if (bytes.size() < needed || !w || !h || w > INT_MAX || h > INT_MAX) {
      return false;
    }
    width = static_cast<int>(w);
    height = static_cast<int>(h);
    return true;
  };
  const std::string mime = RasterMime(bytes);
  if (mime == kPngMime) {
    return set(be16(16) << 16 | be16(18), be16(20) << 16 | be16(22), 24);
  }
  if (mime == kGifMime) return set(le16(6), le16(8), 10);
  if (mime == kWebpMime) {
    const std::string_view chunk = bytes.substr(12, 4);
    if (chunk == "VP8 ") {
      return set(le16(26) & 0x3fff, le16(28) & 0x3fff, 30);
    }
    if (chunk == "VP8L") {
      const uint32_t bits = le16(21) | le16(23) << 16;
      return set((bits & 0x3fff) + 1, (bits >> 14 & 0x3fff) + 1, 25);
    }
    if (chunk == "VP8X") return set(le24(24) + 1, le24(27) + 1, 30);
    return false;
  }
  if (mime != kJpegMime) return false;
  // Browsers turn a JPEG by its EXIF orientation; 5 to 8 swap the sides.
  bool turned = false;
  for (size_t pos = 2; pos + 4 <= bytes.size();) {
    if (at(pos) != 0xff) return false;
    const uint32_t marker = at(pos + 1);
    if (marker == 0xff) {
      ++pos;
      continue;
    }
    if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) {
      pos += 2;
      continue;
    }
    const size_t end = pos + 2 + be16(pos + 2);
    if (marker == 0xe1 &&
        bytes.substr(pos + 4, 6) == std::string_view("Exif\0\0", 6)) {
      const size_t tiff = pos + 10;
      const bool le = bytes.substr(tiff, 2) == "II";
      const auto u16 = [&](size_t i) { return le ? le16(i) : be16(i); };
      const size_t ifd = tiff + (le ? le16(tiff + 4) | le16(tiff + 6) << 16
                                    : be16(tiff + 4) << 16 | be16(tiff + 6));
      for (size_t entry = ifd + 2, n = 0; n < u16(ifd) && entry + 12 <= end;
           ++n, entry += 12) {
        if (u16(entry) == 0x0112) turned = u16(entry + 8) >= 5;
      }
    }
    if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 &&
        marker != 0xcc) {
      const uint32_t h = be16(pos + 5), w = be16(pos + 7);
      return turned ? set(h, w, pos + 9) : set(w, h, pos + 9);
    }
    pos = end;
  }
  return false;
}

// The same ftyp box with a video brand is a video container. Only image
// magic wins over a video claim, never the reverse.
std::string VideoMime(std::string_view bytes) {
  if (bytes.size() >= 12 && bytes.substr(4, 4) == "ftyp") {
    const std::string_view brand = bytes.substr(8, 4);
    for (std::string_view video :
         {"isom", "iso2", "mp41", "mp42", "avc1", "mmp4", "mp71"}) {
      if (brand == video) return "video/mp4";
    }
  }
  return {};
}

// ID3 tags, RIFF/WAVE, FLAC, OggS; anything else rides on the declared
// extension.
std::string AudioMime(std::string_view bytes) {
  if (bytes.size() >= 3 && bytes.starts_with("ID3")) return "audio/mpeg";
  if (bytes.size() >= 12 && bytes.starts_with("RIFF") &&
      bytes.substr(8, 4) == "WAVE") {
    return "audio/wav";
  }
  if (bytes.size() >= 4 && bytes.starts_with("fLaC")) return "audio/flac";
  if (bytes.size() >= 4 && bytes.starts_with("OggS")) return "audio/ogg";
  return {};
}

// SVG has no magic number: the prolog (BOM, whitespace, <?...?>, <!--...-->,
// <!DOCTYPE...>) is scanned for the <svg root within kAttachmentSniffBytes.
std::string SvgMime(std::string_view bytes) {
  const size_t end = std::min(bytes.size(), kAttachmentSniffBytes);
  size_t pos = 0;
  if (end - pos >= 3 && bytes.substr(pos, 3) == "\xEF\xBB\xBF") pos += 3;
  auto skip_blank = [&] {
    while (pos < end && (bytes[pos] == ' ' || bytes[pos] == '\t' ||
                         bytes[pos] == '\r' || bytes[pos] == '\n')) {
      ++pos;
    }
  };
  auto skip_to = [&](std::string_view mark) {
    const size_t found = bytes.find(mark, pos);
    if (found == std::string_view::npos || found > end) return false;
    pos = found + mark.size();
    return true;
  };
  for (;;) {
    skip_blank();
    if (pos >= end) return "";
    if (bytes[pos] != '<') return "";
    if (bytes.substr(pos, 4) == "<!--") {
      pos += 4;
      if (!skip_to("-->")) return "";
      continue;
    }
    if (bytes.substr(pos, 2) == "<?") {
      pos += 2;
      if (!skip_to("?>")) return "";
      continue;
    }
    if (bytes.substr(pos, 9) == "<!DOCTYPE" ||
        bytes.substr(pos, 9) == "<!doctype") {
      // A doctype can hide '>' inside an internal [...] subset.
      size_t depth = 0;
      while (pos < end) {
        if (bytes[pos] == '[') ++depth;
        if (bytes[pos] == ']') depth -= depth > 0 ? 1 : 0;
        ++pos;
        if (depth == 0 && bytes[pos - 1] == '>') break;
      }
      if (pos > end) return "";
      continue;
    }
    break;
  }
  // The document element itself must be svg (case-insensitive for
  // hand-written files), followed by a tag delimiter.
  auto lower = [](char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
  };
  constexpr std::string_view kTag = "<svg";
  if (pos + kTag.size() > end) return "";
  for (size_t i = 0; i < kTag.size(); ++i) {
    if (lower(bytes[pos + i]) != kTag[i]) return "";
  }
  pos += kTag.size();
  if (pos >= end) return "";
  const char next = bytes[pos];
  if (next != ' ' && next != '\t' && next != '\r' && next != '\n' &&
      next != '>' && next != '/') {
    return "";
  }
  return "image/svg+xml";
}

bool IsRasterMime(const std::string& mime) {
  return mime == kPngMime || mime == kJpegMime || mime == kGifMime ||
         mime == kWebpMime;
}

bool IsAudioMime(const std::string& mime) { return mime.starts_with("audio/"); }

bool IsVideoMime(const std::string& mime) { return mime.starts_with("video/"); }

std::string AudioFormat(const std::string& mime) {
  if (mime == "audio/wav") return "wav";
  if (mime == "audio/mpeg") return "mp3";
  if (mime == "audio/flac") return "flac";
  if (mime == "audio/ogg") return "ogg";
  if (mime == "audio/mp4") return "m4a";
  if (mime == "audio/opus") return "opus";
  if (mime == "audio/aac") return "aac";
  if (mime == "audio/aiff") return "aiff";
  return "wav";
}

std::string AttachmentMime(const std::string& name) {
  std::string ext =
      AsciiLower(std::filesystem::path(name).extension().string());
  for (const auto& [suffix, mime] : kTypes) {
    if (ext == suffix) return mime;
  }
  return kOctetStreamMime;
}

bool InspectAttachment(std::string path, Attachment& out, std::string& error) {
  path = Unquote(path);
  std::error_code ec;
  std::filesystem::path file(path);
  uintmax_t bytes = std::filesystem::file_size(file, ec);
  if (ec) {
    error = "cannot read " + path;
    return false;
  }
  if (!std::filesystem::is_regular_file(file, ec)) {
    error = "attachment is not a regular file";
    return false;
  }
  std::string prefix, error_read;
  // One head read covers the raster signatures and the SVG prolog scan: a
  // vector document may start with kilobytes of XML declarations.
  if (!ReadRegularFile(path, kAttachmentSniffBytes, prefix, error_read, true)) {
    error = error_read;
    return false;
  }
  std::string mime = RasterMime(prefix);
  if (mime.empty()) mime = SvgMime(prefix);
  if (mime.empty()) mime = AudioMime(prefix);
  if (mime.empty()) mime = VideoMime(prefix);
  if (mime.empty()) {
    mime = AttachmentMime(path);
    if (IsRasterMime(mime)) {
      error = "invalid image signature: " + path;
      return false;
    }
    if (mime == "image/svg+xml") {
      error = "not an SVG document: " + path;
      return false;
    }
  }
  auto absolute = std::filesystem::absolute(file, ec);
  if (ec) {
    error = "cannot resolve attachment path";
    return false;
  }
  out = {absolute.string(),
         file.filename().string(),
         mime,
         bytes,
         mime.starts_with("image/"),
         {}};
  return true;
}

// With native input or a vision route in place the prompt says nothing;
// only a session that can do neither is told to expect file paths.
const char* ModelImageInputInstruction(bool image_input_available,
                                       bool image_fallback_available) {
  if (image_input_available || image_fallback_available) return "";
  return " Image input unavailable; image attachments are provided only as "
         "file paths.";
}

const char* ModelAudioInputInstruction(bool audio_input_available) {
  if (audio_input_available) return "";
  return " Audio input unavailable; audio attachments are provided only as "
         "file paths.";
}

const char* ModelVideoInputInstruction(bool video_input_available) {
  if (video_input_available) return "";
  return " Video input unavailable; video attachments are provided only as "
         "file paths.";
}

std::string Base64File(const Attachment& attachment, uintmax_t max_bytes,
                       std::string& error, const std::string& prefix) {
  std::unique_ptr<FILE, int (*)(FILE*)> file(
      fopen(attachment.path.c_str(), "rb"), &fclose);
  if (!file) {
    error = "cannot open " + attachment.path;
    return "";
  }
  struct stat st{};
  if (fstat(fileno(file.get()), &st) != 0 || !S_ISREG(st.st_mode)) {
    error = "attachment is not a regular file: " + attachment.path;
    return "";
  }
  uintmax_t current_bytes = static_cast<uintmax_t>(st.st_size);
  if (current_bytes > max_bytes) {
    error = "attachment exceeds remaining byte limit: " + attachment.path;
    return "";
  }
  std::string out = prefix;
  if (current_bytes > std::numeric_limits<size_t>::max()) {
    error = "attachment is too large to encode: " + attachment.path;
    return "";
  }
  std::optional<size_t> padded =
      CheckedAdd(static_cast<size_t>(current_bytes), 2);
  std::optional<size_t> encoded =
      padded ? CheckedMul(*padded / 3, 4) : std::nullopt;
  std::optional<size_t> reserved =
      encoded ? CheckedAdd(prefix.size(), *encoded) : std::nullopt;
  if (!reserved) {
    error = "attachment size overflow";
    return "";
  }
  out.reserve(*reserved);
  std::vector<char> block(KiB(48));
  uintmax_t read_bytes = 0;
  size_t held = 0;  // bytes of an incomplete triple carried into the next read
  // Stops at end of file rather than reading once more: reading a failed
  // stream leaves its position indeterminate.
  while (!feof(file.get()) && !ferror(file.get())) {
    size_t n = fread(block.data() + held, 1, block.size() - held, file.get());
    if (n == 0) break;
    read_bytes += n;
    if (read_bytes > max_bytes) {
      error = "attachment grew beyond the byte limit while reading: " +
              attachment.path;
      return "";
    }
    size_t whole = (held + n) - (held + n) % 3;
    out += Base64({block.data(), whole});
    held = held + n - whole;
    for (size_t i = 0; i < held; ++i) block[i] = block[whole + i];
  }
  out += Base64({block.data(), held});
  if (!ferror(file.get())) return out;
  error = "failed to read " + attachment.path;
  return "";
}

bool Base64Decode(std::string_view input, std::string& output,
                  size_t max_bytes) {
  if (input.size() % 4 != 0 || input.size() > static_cast<size_t>(INT_MAX)) {
    return false;
  }
  const size_t padding =
      input.ends_with("==") ? size_t{2} : size_t{input.ends_with('=')};
  const size_t decoded = input.size() / 4 * 3 - padding;
  // '=' decodes as a zero byte: only the counted padding may hold it.
  if (decoded > max_bytes || input.find('=') < input.size() - padding) {
    return false;
  }
  output.resize(input.size() / 4 * 3);
  // Whitespace it trims at either end comes back as a shorter length.
  if (EVP_DecodeBlock(reinterpret_cast<unsigned char*>(output.data()),
                      reinterpret_cast<const unsigned char*>(input.data()),
                      static_cast<int>(input.size())) !=
      static_cast<int>(output.size())) {
    return false;
  }
  output.resize(decoded);
  return true;
}

json AttachmentContent(const std::string& prompt,
                       const std::vector<Attachment>& attachments,
                       std::string& error) {
  uintmax_t bytes = 0;
  for (const Attachment& attachment : attachments) {
    std::error_code ec;
    uintmax_t current = std::filesystem::file_size(attachment.path, ec);
    if (ec || !std::filesystem::is_regular_file(attachment.path, ec)) {
      error = "cannot read regular attachment " + attachment.path;
      return nullptr;
    }
    if (current > std::numeric_limits<uintmax_t>::max() - bytes) {
      error = "attachment size overflow";
      return nullptr;
    }
    bytes += current;
  }
  int64_t limit_mb = AttachmentLimitMb();
  uintmax_t limit = MiB(static_cast<size_t>(limit_mb));
  if (bytes > limit) {
    error = "attachments total " + std::to_string(bytes / kMiB) +
            " MB; limit is " + std::to_string(limit_mb) + " MB";
    return nullptr;
  }

  std::string text = prompt + kAttachedList;
  for (const Attachment& attachment : attachments) {
    text += "\n- path " + JsonDump(attachment.path);
    if (!attachment.source_call_id.empty()) {
      text += " (from tool call " + JsonDump(attachment.source_call_id) + ")";
    }
  }
  json content = json::array({{{"type", "text"}, {"text", text}}});
  for (const Attachment& attachment : attachments) {
    content.push_back({{"type", "attachment"},
                       {"path", attachment.path},
                       {"name", attachment.name},
                       {"mime", attachment.mime},
                       {"bytes", attachment.bytes},
                       {"id", attachment.asset_id}});
  }
  return content;
}

json AttachmentDisplayJson(const Attachment& attachment) {
  return {{"id", attachment.asset_id},
          {"name", attachment.name},
          {"mime", attachment.mime},
          {"bytes", attachment.bytes},
          {"image", attachment.image}};
}

Attachment AttachmentFromJson(const json& item) {
  Attachment attachment;
  attachment.path = JsonValue(item, "path", "");
  attachment.name = JsonValue(item, "name", "attachment");
  attachment.mime = JsonValue(item, "mime", kOctetStreamMime);
  attachment.image = JsonValue(item, "image", false);
  attachment.asset_id = JsonValue(item, "id", "");
  return attachment;
}

std::pair<json, bool> ComposeSteeredContent(const std::string& input,
                                            const json& attachments,
                                            std::string& error) {
  std::vector<Attachment> files;
  if (attachments.is_array()) {
    for (const json& item : attachments) {
      Attachment file = AttachmentFromJson(item);
      if (!file.path.empty()) files.push_back(std::move(file));
    }
  }
  if (files.empty()) return {json(input), false};
  json content = AttachmentContent(input, files, error);
  if (!error.empty()) return {json(input), false};
  return {std::move(content), true};
}

namespace {
// ImageMagick 7 is `magick`; distributions that ship 6 (Ubuntu 24.04) have
// `convert` and `identify`. `tool` is "identify", or empty to convert.
CapturedProcess Magick(const std::string& tool,
                       std::vector<std::string> arguments) {
  // Its warnings share the pipe its answer is read from.
  arguments.insert(arguments.begin(), "-quiet");
  std::vector<std::string> seven{"magick"};
  if (!tool.empty()) seven.push_back(tool);
  seven.insert(seven.end(), arguments.begin(), arguments.end());
  CapturedProcess run = CaptureProcess(seven);
  if (run.error != std::strerror(ENOENT)) return run;
  arguments.insert(arguments.begin(), tool.empty() ? "convert" : tool);
  return CaptureProcess(arguments);
}
}  // namespace

// Platform helpers keep image decoders out of the harness binary: no shell,
// bounded lifetime, original retained.
CapturedProcess ImageSize(const std::string& path, int& width, int& height) {
  width = height = 0;
#ifdef __APPLE__
  auto inspected = CaptureProcess(
      {"/usr/bin/sips", "-g", "pixelWidth", "-g", "pixelHeight", path});
  std::istringstream lines(inspected.output);
  std::string line;
  while (std::getline(lines, line)) {
    std::istringstream fields(line);
    std::string label;
    int value = 0;
    if (fields >> label >> value) {
      if (label == "pixelWidth:") width = value;
      if (label == "pixelHeight:") height = value;
    }
  }
#else
  auto inspected =
      Magick("identify", {"-ping", "-format", "%w %h", path + "[0]"});
  std::istringstream(inspected.output) >> width >> height;
#endif
  return inspected;
}

CapturedProcess CropImage(const std::string& path, int x, int y, int width,
                          int height, const std::string& out) {
#ifdef __APPLE__
  return CaptureProcess({"/usr/bin/sips", "-c", std::to_string(height),
                         std::to_string(width), "--cropOffset",
                         std::to_string(y), std::to_string(x), "-s", "format",
                         "png", path, "--out", out});
#else
  return Magick("", {"-limit", "memory", "128MiB", "-limit", "map", "256MiB",
                     path + "[0]", "-crop",
                     std::to_string(width) + "x" + std::to_string(height) +
                         "+" + std::to_string(x) + "+" + std::to_string(y),
                     "+repage", "png:" + out});
#endif
}

namespace {
bool TextMime(const std::string& mime) {
  return mime.starts_with("text/") || mime == "application/json" ||
         mime == "application/xml";
}

// SVG has no wire-safe bytes: it is rasterized once to PNG. ImageMagick
// first; QuickLook covers stock macOS when ImageMagick is missing or its SVG
// coder is locked down.
bool RasterizeVector(const std::string& path, const std::string& out,
                     std::string& error) {
  auto raster =
      Magick("", {"-limit", "memory", "128MiB", "-limit", "map", "256MiB",
                  "-density", "192", "-background", "none", path + "[0]",
                  "-resize", "2048x2048>", "-strip", "png:" + out});
  if (raster.Ok()) return true;
#ifdef __APPLE__
  const std::string dir = std::filesystem::path(out).parent_path().string();
  auto thumb = CaptureProcess(
      {"/usr/bin/qlmanage", "-t", "-s", "2048", "-o", dir, path});
  const std::string rendered =
      dir + "/" + std::filesystem::path(path).filename().string() + ".png";
  std::error_code ec;
  if (thumb.Ok() && rendered != out) {
    std::filesystem::rename(rendered, out, ec);
    if (!ec) return true;
  }
#endif
  error =
      "cannot prepare SVG image; install ImageMagick (brew install "
      "imagemagick) or attach a PNG instead";
  return false;
}
// Identity for within-request dedup: same bytes on disk. Size and mtime
// catch edits; an unreadable mtime disables dedup for the part.
std::string AttachmentFingerprint(const Attachment& attachment) {
  if (attachment.path.empty()) return "";
  std::error_code ec;
  auto mtime = std::filesystem::last_write_time(attachment.path, ec);
  if (ec) return "";
  const int64_t nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            mtime.time_since_epoch())
                            .count();
  return attachment.path + "|" + std::to_string(attachment.bytes) + "|" +
         std::to_string(nanos);
}

// Encoded payloads by kind and file fingerprint, least recently used first:
// an attachment goes with every model call of its turn.
struct Payload {
  std::string key, mime, data;
};
struct PayloadCache {
  std::mutex mutex;
  std::list<Payload> items UAGENT_GUARDED_BY(mutex);
};
PayloadCache& Payloads() {
  static PayloadCache cache;
  return cache;
}

bool CachedPayload(const std::string& key, std::string& mime,
                   std::string& data) {
  PayloadCache& cache = Payloads();
  std::lock_guard lock(cache.mutex);
  auto found = std::ranges::find(cache.items, key, &Payload::key);
  if (found == cache.items.end()) return false;
  cache.items.splice(cache.items.end(), cache.items, found);
  mime = found->mime;
  data = found->data;
  return true;
}

void CachePayload(const std::string& key, const std::string& mime,
                  const std::string& data) {
  if (data.size() > kAttachmentCacheBytes) return;
  PayloadCache& cache = Payloads();
  std::lock_guard lock(cache.mutex);
  std::erase_if(cache.items,
                [&](const Payload& item) { return item.key == key; });
  cache.items.push_back({key, mime, data});
  size_t total = 0;
  for (const Payload& item : cache.items) total += item.data.size();
  while (total > kAttachmentCacheBytes) {
    total -= cache.items.front().data.size();
    cache.items.pop_front();
  }
}

// A file's base64 under `prefix`, from the cache while the file is unchanged.
std::string EncodedFile(const Attachment& attachment, uintmax_t max_bytes,
                        std::string& error, const std::string& prefix) {
  const std::string fingerprint = AttachmentFingerprint(attachment);
  const std::string key = prefix + "|" + fingerprint;
  std::string mime, data;
  if (!fingerprint.empty() && CachedPayload(key, mime, data)) return data;
  data = Base64File(attachment, max_bytes, error, prefix);
  if (!fingerprint.empty() && error.empty()) CachePayload(key, "", data);
  return data;
}

std::string PreparedImage(const Attachment& attachment, std::string& mime,
                          std::string& error) {
  constexpr size_t kImageBytes = MiB(4);
  const std::string fingerprint = AttachmentFingerprint(attachment);
  if (fingerprint.empty()) {
    error = "image is no longer available";
    return "";
  }
  const std::string key = "image|" + fingerprint;
  std::string cached;
  if (CachedPayload(key, mime, cached)) return cached;
  // A vector original rasterizes first.
  std::string path = attachment.path;
  // Scratch files live exactly as long as this function.
  ScopedTempFile raster_file(
      (std::filesystem::temp_directory_path() / "uagent-svg-XXXXXX").string());
  ScopedTempFile temporary_file(
      (std::filesystem::temp_directory_path() / "uagent-image-XXXXXX")
          .string());
  mime = attachment.mime;
  if (mime == "image/svg+xml") {
    if (!raster_file) {
      error = "cannot prepare image";
      return "";
    }
    if (!RasterizeVector(attachment.path, raster_file.Path(), error)) {
      return "";
    }
    path = raster_file.Path();
    mime = kPngMime;
  }
  int width = 0, height = 0;
  const CapturedProcess inspected = ImageSize(path, width, height);
  if ((inspected.error.empty() && !inspected.Ok()) ||
      (inspected.Ok() && (width <= 0 || height <= 0))) {
    error = "image could not be decoded";
    return "";
  }
  // Most vision endpoints reject HEIC/HEIF data URIs, so they always go
  // through the converter; a missing one fails here, not at the provider.
  const bool normalize = mime == "image/heic" || mime == "image/heif";
  if (width > MaxImageDimension() || height > MaxImageDimension() ||
      attachment.bytes > kImageBytes || normalize) {
    const std::string format =
        (mime == kJpegMime || mime == "image/heic" || mime == "image/heif")
            ? "jpeg"
            : "png";
    if (!temporary_file) {
      error = "cannot prepare image";
      return "";
    }
#ifdef __APPLE__
    auto resized = CaptureProcess({"/usr/bin/sips", "-Z",
                                   std::to_string(MaxImageDimension()), "-s",
                                   "format", format, "-s", "formatOptions",
                                   "85", path, "--out", temporary_file.Path()});
#else
    const std::string geometry = std::to_string(MaxImageDimension()) + "x" +
                                 std::to_string(MaxImageDimension()) + ">";
    auto resized =
        Magick("", {"-limit", "memory", "128MiB", "-limit", "map", "256MiB",
                    path + "[0]", "-auto-orient", "-resize", geometry,
                    "-quality", "85", format + ":" + temporary_file.Path()});
#endif
    if (!resized.Ok()) {
      error =
          "image resizing failed; install ImageMagick on Linux or attach a "
          "smaller image";
      return "";
    }
    path = temporary_file.Path();
    mime = "image/" + format;
  }
  Attachment prepared = attachment;
  prepared.path = path;
  std::string encoded =
      Base64File(prepared, kImageBytes, error, "data:" + mime + ";base64,");
  if (!error.empty()) return "";
  CachePayload(key, mime, encoded);
  return encoded;
}
// A part the model cannot be sent as it is.
bool HiddenPart(const std::string& type,
                const ProviderCapabilities& capabilities,
                bool vision_fallback) {
  return (type == "file" && !capabilities.file_input) ||
         (type == "image_url" && !capabilities.image_input && !vision_fallback);
}
}  // namespace

bool AttachmentNeedsPreparation(const json& part,
                                const ProviderCapabilities& capabilities,
                                bool vision_fallback) {
  const std::string type = JsonValue(part, "type", "");
  return type == "attachment" ||
         HiddenPart(type, capabilities, vision_fallback);
}

bool PrepareAttachments(json& messages,
                        const ProviderCapabilities& capabilities,
                        bool vision_fallback, const std::string& route,
                        std::string& error, json* deliveries) {
  bool changed = false;
  const uintmax_t limit = MiB(static_cast<size_t>(AttachmentLimitMb()));
  uintmax_t remaining = limit;
  if (deliveries) *deliveries = json::array();
  // Fingerprints of parts already prepared in this request: an unchanged file
  // seen again references the first copy instead of duplicating its payload.
  std::map<std::string, std::string> delivered;
  for (size_t index = 0; index < messages.size(); ++index) {
    json& message = messages[index];
    if (!message.contains("content") || !message["content"].is_array()) {
      continue;
    }
    // A message with nothing to prepare keeps its parts where they are.
    if (std::none_of(message["content"].begin(), message["content"].end(),
                     [&](const json& part) {
                       return AttachmentNeedsPreparation(part, capabilities,
                                                         vision_fallback);
                     })) {
      continue;
    }
    json prepared = json::array();
    for (const json& part : message["content"]) {
      const std::string type = JsonValue(part, "type", "");
      if (type != "attachment") {
        if (HiddenPart(type, capabilities, vision_fallback)) {
          prepared.push_back({{"type", "text"},
                              {"text",
                               "[attachment not visible to this model; use the "
                               "original file path]"}});
          changed = true;
        } else {
          prepared.push_back(part);
        }
        continue;
      }
      changed = true;
      const std::string path = JsonValue(part, "path", ""),
                        name = JsonValue(part, "name", "attachment"),
                        stored_mime = JsonValue(part, "mime", "");
      std::string delivery = "File reference", detail;
      Attachment attachment;
      const bool processed =
          JsonValue(part, "processed_route", "") == route && !route.empty();
      if (!processed && InspectAttachment(path, attachment, detail)) {
        const std::string fingerprint = AttachmentFingerprint(attachment);
        if (!fingerprint.empty() && delivered.contains(fingerprint)) {
          prepared.push_back(
              {{"type", "text"},
               {"text", "[File reference: " + path + "; earlier attachment]"}});
          continue;
        }
        if (attachment.bytes > remaining) {
          detail = "request attachment budget exceeded";
        } else {
          remaining -= attachment.bytes;
        }
      }
      if (!processed && detail.empty()) {
        if (attachment.mime == kOctetStreamMime) {
          attachment.mime = stored_mime;
        }
        if (TextMime(attachment.mime)) {
          std::string text;
          if (ReadRegularFile(path, kAttachedTextBytes, text, detail, true) &&
              text.find('\0') == std::string::npos) {
            prepared.push_back(
                {{"type", "text"},
                 {"text",
                  "[Attached text: " + name + "]\n" +
                      Utf8Prefix(std::move(text), kAttachedTextBytes) +
                      (attachment.bytes > kAttachedTextBytes
                           ? "\n[truncated; read the original file for more]"
                           : "")}});
            delivery = "Text";
          }
        } else if (attachment.image &&
                   (capabilities.image_input || vision_fallback)) {
          std::string mime;
          std::string data = PreparedImage(attachment, mime, detail);
          if (!data.empty()) {
            prepared.push_back({{"type", "image_url"},
                                {"image_url", {{"url", std::move(data)}}}});
            delivery = capabilities.image_input ? "Image" : "Via vision model";
          }
        } else if (attachment.mime == "application/pdf" &&
                   capabilities.file_input) {
          std::string header;
          if (ReadRegularFile(path, 5, header, detail, true) &&
              header == "%PDF-") {
            std::string data = EncodedFile(attachment, limit, detail,
                                           "data:application/pdf;base64,");
            if (detail.empty()) {
              prepared.push_back(
                  {{"type", "file"},
                   {"file",
                    {{"filename", name}, {"file_data", std::move(data)}}}});
              delivery = "Document";
            }
          } else {
            detail = "invalid PDF signature";
          }
        } else if (IsAudioMime(attachment.mime) && capabilities.audio_input) {
          // OpenRouter takes raw base64 plus a format word, never a data
          // URI, and no audio URLs at all.
          std::string data = EncodedFile(attachment, limit, detail, "");
          if (detail.empty()) {
            prepared.push_back({{"type", "input_audio"},
                                {"input_audio",
                                 {{"data", std::move(data)},
                                  {"format", AudioFormat(attachment.mime)}}}});
            delivery = "Audio";
          }
        } else if (IsVideoMime(attachment.mime) && capabilities.video_input) {
          // Local files ride as base64 data URLs, as image_url does.
          std::string data =
              EncodedFile(attachment, limit, detail,
                          "data:" + attachment.mime + ";base64,");
          if (detail.empty()) {
            prepared.push_back({{"type", "video_url"},
                                {"video_url", {{"url", std::move(data)}}}});
            delivery = "Video";
          }
        }
      }
      if (!detail.empty()) {
        if (!error.empty()) error += "\n";
        error += name + ": " + detail;
      }
      if (delivery == "File reference") {
        // With the reason, where there is one: the model can then act on it.
        const std::string why = processed ? "; earlier attachment"
                                : detail.empty()
                                    ? "; contents not included"
                                    : "; contents not included: " + detail;
        prepared.push_back({{"type", "text"},
                            {"text", "[File reference: " + path + why + "]"}});
      } else if (detail.empty()) {
        // Where it is kept, so a tool can copy it (write_file's `from`).
        prepared.push_back(
            {{"type", "text"}, {"text", "[Attached: " + path + "]"}});
        const std::string fingerprint = AttachmentFingerprint(attachment);
        if (!fingerprint.empty()) delivered[fingerprint] = name;
      }
      if (deliveries && !processed) {
        deliveries->push_back({{"message_index", index},
                               {"id", JsonValue(part, "id", "")},
                               {"name", name},
                               {"delivery", delivery},
                               {"path", path}});
      }
    }
    message["content"] = std::move(prepared);
  }
  return changed;
}

ToolResult AttachmentQueue::Add(const std::string& path,
                                std::string source_call_id) {
  Attachment attachment;
  std::string error;
  if (!InspectAttachment(path, attachment, error)) {
    return ToolFailure(ToolErrorCode::kInvalidArguments, error);
  }
  attachment.source_call_id = std::move(source_call_id);
  return Add(std::move(attachment));
}

ToolResult AttachmentQueue::Add(Attachment attachment) {
  std::string result =
      "attached " + attachment.name + "; queued for the next request";
  std::lock_guard<std::mutex> lock(mutex_);
  // MCP servers queue images without a model call to budget against, so the
  // ceiling lives here rather than only on read_path.
  if (pending_.size() >= MaxPendingAttachments()) {
    return ToolFailure(ToolErrorCode::kLimitExceeded,
                       "too many attachments pending for one step (" +
                           std::to_string(MaxPendingAttachments()) + ")");
  }
  pending_.push_back(std::move(attachment));
  return ToolSuccess(std::move(result));
}

std::vector<Attachment> AttachmentQueue::Take() {
  std::lock_guard<std::mutex> lock(mutex_);
  return std::exchange(pending_, {});
}

std::vector<Attachment> AttachmentQueue::TakeForCall(
    const std::string& call_id) {
  std::lock_guard lock(mutex_);
  std::vector<Attachment> result;
  for (auto it = pending_.begin(); it != pending_.end();) {
    if (it->source_call_id == call_id) {
      result.push_back(std::move(*it));
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
  return result;
}

AttachmentQueue& Attachments() {
  static AttachmentQueue attachments;
  return attachments;
}

}  // namespace uagent
