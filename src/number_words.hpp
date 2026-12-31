#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace cardie {
namespace detail {

inline constexpr std::array<std::string_view, 20> kOnesWords = {
    "zero",     "one",       "two",      "three",    "four",
    "five",     "six",       "seven",    "eight",    "nine",
    "ten",      "eleven",    "twelve",   "thirteen", "fourteen",
    "fifteen",  "sixteen",   "seventeen", "eighteen", "nineteen",
};

inline constexpr std::array<std::string_view, 10> kTensWords = {
    "",      "",      "twenty",  "thirty", "forty",
    "fifty", "sixty", "seventy", "eighty", "ninety",
};

constexpr void append_under_1000(std::string& out, int n) {
  if (n >= 100) {
    out += kOnesWords[static_cast<std::size_t>(n / 100)];
    out += " hundred";
    n %= 100;
    if (n == 0) return;
    out += ' ';
  }

  if (n < 20) {
    out += kOnesWords[static_cast<std::size_t>(n)];
  } else {
    out += kTensWords[static_cast<std::size_t>(n / 10)];
    if (const int ones = n % 10; ones != 0) {
      out += '-';
      out += kOnesWords[static_cast<std::size_t>(ones)];
    }
  }
}

constexpr int round_to_tenths(float value) noexcept {
  const double scaled = static_cast<double>(value) * 10.0;
  return static_cast<int>(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

}  // namespace detail

// Converts an integer in [-999, 999] to spoken English words (e.g. 28 -> "twenty-eight").
constexpr std::string int_to_words(int value) {
  std::string out;
  if (value < 0) {
    out += "minus ";
    value = -value;
  }
  if (value > 999) value = 999;
  detail::append_under_1000(out, value);
  return out;
}

// Converts a floating-point value (rounded to 1 decimal place, in [-999.9, 999.9]) to spoken
// English words for TTS.
// Examples:
//   28.5f  -> "twenty-eight point five"
//   28.0f  -> "twenty-eight" (or "twenty-eight point zero" when omit_point_zero == false)
//   28.96f -> "twenty-nine"
//   -3.2f  -> "minus three point two"
constexpr std::string decimal_to_words(float value, bool omit_point_zero = true) {
  if (!(value >= -999.9f && value <= 999.9f)) {
    return "unknown";
  }

  const int tenths = detail::round_to_tenths(value);
  std::string out;
  int abs_tenths = tenths;
  if (tenths < 0) {
    out += "minus ";
    abs_tenths = -tenths;
  }

  const int whole = abs_tenths / 10;
  const int frac = abs_tenths % 10;
  detail::append_under_1000(out, whole);

  if (frac != 0 || !omit_point_zero) {
    out += " point ";
    out += detail::kOnesWords[static_cast<std::size_t>(frac)];
  }
  return out;
}

static_assert(decimal_to_words(0.0f) == "zero");
static_assert(decimal_to_words(0.5f) == "zero point five");
static_assert(decimal_to_words(1.0f) == "one");
static_assert(decimal_to_words(11.4f) == "eleven point four");
static_assert(decimal_to_words(19.9f) == "nineteen point nine");
static_assert(decimal_to_words(20.0f) == "twenty");
static_assert(decimal_to_words(28.5f) == "twenty-eight point five");
static_assert(decimal_to_words(28.0f, false) == "twenty-eight point zero");
static_assert(decimal_to_words(28.96f) == "twenty-nine");
static_assert(decimal_to_words(40.0f) == "forty");
static_assert(decimal_to_words(-0.04f) == "zero");
static_assert(decimal_to_words(-3.2f) == "minus three point two");
static_assert(int_to_words(100) == "one hundred");
static_assert(int_to_words(105) == "one hundred five");

}  // namespace cardie
