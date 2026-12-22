#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "hft/md/mold.hpp"
#include "hft/md/wire.hpp"

namespace hft {

struct FileCloser {
  void operator()(std::FILE* f) const noexcept { std::fclose(f); }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

// Capture files hold a two-byte big-endian length before each message, the same
// framing as Nasdaq's downloadable ITCH files.
class CaptureWriter {
 public:
  explicit CaptureWriter(const std::string& path) : file_(std::fopen(path.c_str(), "wb")) {}
  [[nodiscard]] bool ok() const noexcept { return file_ != nullptr && !std::ferror(file_.get()); }

  void write_packet(Bytes pkt) {
    const auto h = mold::read_header(pkt);
    if (!h || !file_) return;
    mold::for_each_block(pkt, h->count, [this](std::uint16_t, Bytes msg) {
      std::array<std::byte, 2> len;
      store_be(len.data(), static_cast<std::uint16_t>(msg.size()));
      std::fwrite(len.data(), 1, len.size(), file_.get());
      std::fwrite(msg.data(), 1, msg.size(), file_.get());
    });
  }

 private:
  FilePtr file_;
};

// Loads a whole capture into memory, then walks it.
class Capture {
 public:
  [[nodiscard]] bool load(const std::string& path) {
    const FilePtr f(std::fopen(path.c_str(), "rb"));
    if (!f) return false;
    data_.clear();
    std::array<std::byte, 1U << 16> buf;
    for (std::size_t n; (n = std::fread(buf.data(), 1, buf.size(), f.get())) > 0;) {
      data_.insert(data_.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
    }
    return !std::ferror(f.get());
  }

  // Calls fn(message) for each message. Returns how many there were, or -1 if the
  // file ends in the middle of one.
  template <class Fn>
  std::int64_t for_each(Fn&& fn) const {
    std::int64_t count = 0;
    std::size_t pos = 0;
    while (pos < data_.size()) {
      if (pos + 2 > data_.size()) return -1;
      const std::size_t len = load_be<std::uint16_t>(data_.data() + pos);
      pos += 2;
      if (pos + len > data_.size()) return -1;
      fn(Bytes(data_.data() + pos, len));
      pos += len;
      ++count;
    }
    return count;
  }
  [[nodiscard]] std::size_t bytes() const noexcept { return data_.size(); }

 private:
  std::vector<std::byte> data_;
};

}  // namespace hft
