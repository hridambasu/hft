#pragma once

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>

namespace hft::cli {

// Minimal "--key value" parser. "--flag" with no value means "1". Unknown keys
// are an error, so a typo cannot silently run with defaults.
class Args {
 public:
  Args(int argc, char** argv, std::string_view usage) : usage_(usage) {
    for (int i = 1; i < argc; ++i) {
      const std::string_view a = argv[i];
      if (a == "--help" || a == "-h") {
        std::fputs(usage_.data(), stdout);
        std::exit(0);
      }
      if (!a.starts_with("--")) fail("unexpected argument", a);
      const std::string key(a.substr(2));
      const bool has_value = i + 1 < argc && !std::string_view(argv[i + 1]).starts_with("--");
      values_[key] = has_value ? argv[++i] : "1";
    }
  }

  [[nodiscard]] std::string str(const std::string& key, std::string fallback) {
    const auto it = values_.find(key);
    if (it == values_.end()) return fallback;
    std::string v = it->second;
    values_.erase(it);
    return v;
  }
  [[nodiscard]] double num(const std::string& key, double fallback) {
    const std::string v = str(key, "");
    if (v.empty()) return fallback;
    char* end = nullptr;
    const double d = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || *end != '\0') fail("not a number", "--" + key + " " + v);
    return d;
  }
  [[nodiscard]] bool flag(const std::string& key) { return str(key, "0") != "0"; }

  // Call once every option has been read.
  void done() const {
    if (!values_.empty()) fail("unknown option", "--" + values_.begin()->first);
  }
  [[noreturn]] void fail(std::string_view what, std::string_view detail) const {
    std::fprintf(stderr, "error: %.*s: %.*s\n\n%.*s", static_cast<int>(what.size()), what.data(),
                 static_cast<int>(detail.size()), detail.data(), static_cast<int>(usage_.size()),
                 usage_.data());
    std::exit(2);
  }

 private:
  std::string_view usage_;
  std::map<std::string, std::string> values_;
};

}  // namespace hft::cli
