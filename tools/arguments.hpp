// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// Command line handling shared by the tools: a value is used exactly as it was
// written or the command is refused before it changes anything.

#ifndef QOSFABRIC_TOOLS_ARGUMENTS_HPP
#define QOSFABRIC_TOOLS_ARGUMENTS_HPP

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace qosfabric_tools {

// The arguments after the program name in UTF-8, the encoding of every path in
// the library. On Windows the plain arguments are in the system code page,
// where another folder name can take the place of the one that was meant.
[[nodiscard]] inline std::optional<std::vector<std::string>> utf8_arguments(int argc,
                                                                            char** argv) {
  std::vector<std::string> out;
#ifdef _WIN32
  (void)argc;
  (void)argv;
  int count = 0;
  wchar_t** wide = ::CommandLineToArgvW(::GetCommandLineW(), &count);
  if (wide == nullptr) {
    return std::nullopt;
  }
  bool ok = true;
  for (int i = 1; ok && i < count; ++i) {
    // The length includes the terminating zero.
    const int length = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, nullptr, 0,
                                             nullptr, nullptr);
    std::string text(length > 0 ? static_cast<std::size_t>(length) : 1u, '\0');
    ok = length > 0 && ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1,
                                             text.data(), length, nullptr, nullptr) == length;
    text.pop_back();
    out.push_back(text);
  }
  ::LocalFree(wide);
  if (!ok) {
    return std::nullopt;
  }
#else
  for (int i = 1; i < argc; ++i) {
    out.emplace_back(argv[i]);
  }
#endif
  return out;
}

// The whole text as a decimal number of at most `maximum`, or nothing.
[[nodiscard]] inline std::optional<std::uint64_t> parse_number(
    std::string_view text, std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max()) {
  std::uint64_t value = 0;
  const char* const end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value, 10);
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end || value > maximum) {
    return std::nullopt;
  }
  return value;
}

// The exit code of a command whose result is its output: output that never
// reached its destination is a failure.
[[nodiscard]] inline int finish_output(int code) {
  if (std::fflush(stdout) != 0 || std::ferror(stdout) != 0) {
    std::fputs("error: the output could not be written\n", stderr);
    return code == 0 ? 1 : code;
  }
  return code;
}

}  // namespace qosfabric_tools

#endif  // QOSFABRIC_TOOLS_ARGUMENTS_HPP
