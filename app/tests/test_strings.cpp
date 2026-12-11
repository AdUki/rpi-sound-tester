#include "util/strings.h"

#include <cstdint>
#include <string>
#include <vector>

#include "check.h"

using namespace st;

void test_parse_num_is_strict() {
  unsigned u = 7;
  CHECK(parse_num("42", &u));
  CHECK_EQ(u, 42u);
  // Each of these is refused and leaves the value alone.
  for (const char* bad : {"", " 3", "+3", "3 ", "3x", "abc", "-1", "0x10", "99999999999"}) {
    u = 7;
    CHECK(!parse_num(bad, &u));
    CHECK_EQ(u, 7u);
  }
  int i = 0;
  CHECK(parse_num("-5", &i));
  CHECK_EQ(i, -5);
  uint64_t big = 0;
  CHECK(parse_num("18446744073709551615", &big));
  CHECK(!parse_num("18446744073709551616", &big));
}

void test_parse_num_floats() {
  double d = 0.0;
  CHECK(parse_num("-60.5", &d));
  CHECK_EQ(d, -60.5);
  CHECK(parse_num("1e3", &d));
  CHECK_EQ(d, 1000.0);
  for (const char* bad : {"", "inf", "nan", "-60dB", " 1", "+1", "1e999"}) CHECK(!parse_num(bad, &d));
}

void test_split_keeps_empty_items() {
  CHECK_EQ(split("a,,b", ',').size(), 3u);
  CHECK_EQ(split("", ',').size(), 1u);
  const std::vector<std::string> v = split("1,22", ',');
  CHECK(v.size() == 2 && v[0] == "1" && v[1] == "22");
}

void test_lower_and_digits() {
  CHECK(ascii_lower("HDMI 0") == "hdmi 0");
  CHECK(all_digits("0123"));
  CHECK(all_digits(""));
  CHECK(!all_digits("12a"));
}

int main() {
  test_parse_num_is_strict();
  test_parse_num_floats();
  test_split_keeps_empty_items();
  test_lower_and_digits();
  return report("strings");
}
