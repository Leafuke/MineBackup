#pragma once
#include <filesystem>
#include <fstream>
#include <utility>

// Public paths stay logical. Extended Windows syntax exists only at I/O
// boundaries.
namespace NativePath {
inline std::filesystem::path Logical(const std::filesystem::path &path) {
#ifdef _WIN32
  auto value = path.native();
  if (value.size() >= 8 && value.rfind(L"\\\\?\\", 0) == 0 &&
      (value[4] == L'U' || value[4] == L'u') &&
      (value[5] == L'N' || value[5] == L'n') &&
      (value[6] == L'C' || value[6] == L'c') && value[7] == L'\\')
    return L"\\\\" + value.substr(8);
  if (value.rfind(L"\\\\?\\", 0) == 0 && value.size() > 6 && value[5] == L':')
    return value.substr(4);
#endif
  return path;
}
inline std::filesystem::path Io(const std::filesystem::path &path) {
#ifdef _WIN32
  if (path.empty())
    return path;
  auto logical = Logical(path);
  auto value = logical.native();
  if (value.rfind(L"\\\\?\\", 0) == 0 || value.rfind(L"\\\\.\\", 0) == 0)
    return path;
  const auto absolute = std::filesystem::absolute(logical).lexically_normal();
  value = absolute.native();
  if (value.rfind(L"\\\\", 0) == 0)
    return L"\\\\?\\UNC\\" + value.substr(2);
  return L"\\\\?\\" + value;
#else
  return path;
#endif
}
} // namespace NativePath

// Preserve std::filesystem types and logical iterator paths while centralizing
// I/O.
namespace NativeFs {
using namespace std::filesystem;
// clang-format off
#define MB_FS_ONE(name) \
inline auto name(const path& p) { return std::filesystem::name(NativePath::Io(p)); } \
inline auto name(const path& p, std::error_code& e) { \
    try { return std::filesystem::name(NativePath::Io(p), e); } \
    catch(const std::filesystem::filesystem_error& x) { e=x.code(); return decltype(std::filesystem::name(p,e)){}; } \
}
MB_FS_ONE(exists)
MB_FS_ONE(is_directory)
MB_FS_ONE(is_regular_file)
MB_FS_ONE(is_symlink)
MB_FS_ONE(create_directories)
MB_FS_ONE(remove)
MB_FS_ONE(remove_all)
MB_FS_ONE(file_size)
MB_FS_ONE(hard_link_count)
MB_FS_ONE(status)
MB_FS_ONE(symlink_status)
MB_FS_ONE(last_write_time)
#undef MB_FS_ONE
// clang-format on
inline bool exists(file_status s) noexcept {
  return std::filesystem::exists(s);
}
inline bool is_directory(file_status s) noexcept {
  return std::filesystem::is_directory(s);
}
inline bool is_regular_file(file_status s) noexcept {
  return std::filesystem::is_regular_file(s);
}
inline bool is_symlink(file_status s) noexcept {
  return std::filesystem::is_symlink(s);
}
inline path absolute(const path &p) {
  return NativePath::Logical(std::filesystem::absolute(NativePath::Logical(p)));
}
inline path absolute(const path &p, std::error_code &e) {
  return NativePath::Logical(
      std::filesystem::absolute(NativePath::Logical(p), e));
}
inline path canonical(const path &p) {
  return NativePath::Logical(std::filesystem::canonical(NativePath::Io(p)));
}
inline path canonical(const path &p, std::error_code &e) {
  return NativePath::Logical(std::filesystem::canonical(NativePath::Io(p), e));
}
inline path weakly_canonical(const path &p) {
  return NativePath::Logical(
      std::filesystem::weakly_canonical(NativePath::Io(p)));
}
inline path weakly_canonical(const path &p, std::error_code &e) {
  return NativePath::Logical(
      std::filesystem::weakly_canonical(NativePath::Io(p), e));
}
inline path relative(const path &p, const path &b) {
  return std::filesystem::relative(NativePath::Io(p), NativePath::Io(b));
}
inline path relative(const path &p, const path &b, std::error_code &e) {
  return std::filesystem::relative(NativePath::Io(p), NativePath::Io(b), e);
}
inline bool equivalent(const path &a, const path &b, std::error_code &e) {
  return std::filesystem::equivalent(NativePath::Io(a), NativePath::Io(b), e);
}
inline bool equivalent(const path &a, const path &b) {
  return std::filesystem::equivalent(NativePath::Io(a), NativePath::Io(b));
}
inline bool create_directory(const path &p) {
  return std::filesystem::create_directory(NativePath::Io(p));
}
inline bool create_directory(const path &p, std::error_code &e) {
  return std::filesystem::create_directory(NativePath::Io(p), e);
}
inline bool create_directory(const path &p, const path &attributes) {
  return std::filesystem::create_directory(NativePath::Io(p),
                                           NativePath::Io(attributes));
}
inline bool create_directory(const path &p, const path &attributes,
                             std::error_code &e) {
  return std::filesystem::create_directory(NativePath::Io(p),
                                           NativePath::Io(attributes), e);
}
inline void rename(const path &a, const path &b) {
  std::filesystem::rename(NativePath::Io(a), NativePath::Io(b));
}
inline void rename(const path &a, const path &b, std::error_code &e) {
  std::filesystem::rename(NativePath::Io(a), NativePath::Io(b), e);
}
inline bool copy_file(const path &a, const path &b,
                      copy_options o = copy_options::none) {
  return std::filesystem::copy_file(NativePath::Io(a), NativePath::Io(b), o);
}
inline bool copy_file(const path &a, const path &b, copy_options o,
                      std::error_code &e) {
  return std::filesystem::copy_file(NativePath::Io(a), NativePath::Io(b), o, e);
}
inline void copy(const path &a, const path &b, copy_options o) {
  std::filesystem::copy(NativePath::Io(a), NativePath::Io(b), o);
}
inline void copy(const path &a, const path &b, copy_options o,
                 std::error_code &e) {
  std::filesystem::copy(NativePath::Io(a), NativePath::Io(b), o, e);
}
inline void permissions(const path &p, perms m, perm_options o) {
  std::filesystem::permissions(NativePath::Io(p), m, o);
}
inline void permissions(const path &p, perms m, perm_options o,
                        std::error_code &e) {
  std::filesystem::permissions(NativePath::Io(p), m, o, e);
}
inline void last_write_time(const path &p, file_time_type t) {
  std::filesystem::last_write_time(NativePath::Io(p), t);
}
inline void last_write_time(const path &p, file_time_type t,
                            std::error_code &e) {
  std::filesystem::last_write_time(NativePath::Io(p), t, e);
}

class directory_entry {
  std::filesystem::directory_entry value_;
  std::filesystem::path logical_;

public:
  directory_entry() = default;
  explicit directory_entry(const std::filesystem::directory_entry &value)
      : value_(value), logical_(NativePath::Logical(value.path())) {}
  const std::filesystem::path &path() const noexcept { return logical_; }
  auto status() const { return value_.status(); }
  auto status(std::error_code &e) const noexcept { return value_.status(e); }
  auto symlink_status() const { return value_.symlink_status(); }
  auto symlink_status(std::error_code &e) const noexcept {
    return value_.symlink_status(e);
  }
  bool is_directory() const { return value_.is_directory(); }
  bool is_directory(std::error_code &e) const noexcept {
    return value_.is_directory(e);
  }
  bool is_regular_file() const { return value_.is_regular_file(); }
  bool is_regular_file(std::error_code &e) const noexcept {
    return value_.is_regular_file(e);
  }
  bool is_symlink() const { return value_.is_symlink(); }
  auto file_size() const { return value_.file_size(); }
  auto file_size(std::error_code &e) const noexcept {
    return value_.file_size(e);
  }
  auto last_write_time() const { return value_.last_write_time(); }
  auto last_write_time(std::error_code &e) const noexcept {
    return value_.last_write_time(e);
  }
};
template <class Base> class DirectoryIterator {
  Base value_;
  mutable directory_entry entry_;

public:
  using value_type = directory_entry;
  using difference_type = std::ptrdiff_t;
  using pointer = const directory_entry *;
  using reference = const directory_entry &;
  using iterator_category = std::input_iterator_tag;
  DirectoryIterator() = default;
  explicit DirectoryIterator(const std::filesystem::path &p)
      : value_(NativePath::Io(p)) {}
  DirectoryIterator(const std::filesystem::path &p, std::error_code &e)
      : value_(NativePath::Io(p), e) {}
  DirectoryIterator(const std::filesystem::path &p, directory_options o)
      : value_(NativePath::Io(p), o) {}
  DirectoryIterator(const std::filesystem::path &p, directory_options o,
                    std::error_code &e)
      : value_(NativePath::Io(p), o, e) {}
  reference operator*() const {
    entry_ = directory_entry(*value_);
    return entry_;
  }
  pointer operator->() const { return &operator*(); }
  DirectoryIterator &operator++() {
    ++value_;
    return *this;
  }
  DirectoryIterator operator++(int) {
    auto old = *this;
    ++*this;
    return old;
  }
  DirectoryIterator &increment(std::error_code &e) {
    value_.increment(e);
    return *this;
  }
  friend bool operator==(const DirectoryIterator &a,
                         const DirectoryIterator &b) {
    return a.value_ == b.value_;
  }
  void disable_recursion_pending() { value_.disable_recursion_pending(); }
  auto depth() const { return value_.depth(); }
  void pop() { value_.pop(); }
};
using directory_iterator =
    DirectoryIterator<std::filesystem::directory_iterator>;
using recursive_directory_iterator =
    DirectoryIterator<std::filesystem::recursive_directory_iterator>;
template <class B> DirectoryIterator<B> begin(DirectoryIterator<B> value) {
  return value;
}
template <class B> DirectoryIterator<B> end(const DirectoryIterator<B> &) {
  return {};
}

template <class Char> class InputFile : public std::basic_ifstream<Char> {
public:
  InputFile() = default;
  explicit InputFile(const path &p, std::ios::openmode m = std::ios::in)
      : std::basic_ifstream<Char>(NativePath::Io(p), m) {}
  void open(const path &p, std::ios::openmode m = std::ios::in) {
    std::basic_ifstream<Char>::open(NativePath::Io(p), m);
  }
};
template <class Char> class OutputFile : public std::basic_ofstream<Char> {
public:
  OutputFile() = default;
  explicit OutputFile(const path &p, std::ios::openmode m = std::ios::out)
      : std::basic_ofstream<Char>(NativePath::Io(p), m) {}
  void open(const path &p, std::ios::openmode m = std::ios::out) {
    std::basic_ofstream<Char>::open(NativePath::Io(p), m);
  }
};
using ifstream = InputFile<char>;
using ofstream = OutputFile<char>;
using wifstream = InputFile<wchar_t>;
using wofstream = OutputFile<wchar_t>;
} // namespace NativeFs
