// Spoken numbers to digits for voice labels: "bin twenty three" -> "bin 23", "one hundred and five" -> "105",
// "two thousand" -> "2000", "one two three" -> "1 2 3". Words that aren't numbers are left as they are.
#include <string>
#include <vector>
#include <cctype>
static int numWord(const std::string &w, int &kind) {   // kind: 1 unit, 2 teen, 3 tens, 4 hundred, 5 thousand
  static const char *units[] = {"zero","one","two","three","four","five","six","seven","eight","nine"};
  static const char *teens[] = {"ten","eleven","twelve","thirteen","fourteen","fifteen","sixteen","seventeen","eighteen","nineteen"};
  static const char *tens[] = {"twenty","thirty","forty","fifty","sixty","seventy","eighty","ninety"};
  for (int i = 0; i < 10; i++) if (w == units[i]) { kind = 1; return i; }
  for (int i = 0; i < 10; i++) if (w == teens[i]) { kind = 2; return 10 + i; }
  for (int i = 0; i < 8; i++) if (w == tens[i]) { kind = 3; return 20 + 10 * i; }
  if (w == "hundred") { kind = 4; return 100; }
  if (w == "thousand") { kind = 5; return 1000; }
  kind = 0; return -1;
}
static std::string spokenNumbersToDigits(const std::string &in) {
  std::vector<std::string> t;   // words, with hyphenated number words split ("twenty-three")
  std::string cur;
  for (size_t i = 0; i <= in.size(); i++) {
    char c = i < in.size() ? in[i] : ' ';
    if (c == ' ' || c == '-') { if (cur.size()) t.push_back(cur); cur.clear(); if (c == '-') t.push_back("-"); }
    else cur += c;
  }
  auto low = [](std::string s) { for (auto &c : s) c = tolower((unsigned char)c); while (s.size() && ispunct((unsigned char)s.back())) s.pop_back(); return s; };
  auto isNum = [&](size_t i) { int k; return i < t.size() && numWord(low(t[i]), k) >= 0; };
  std::string out; long total = 0, part = 0; int last = 0; bool in_num = false;
  auto put = [&](const std::string &w) { if (w == "-") { out += "-"; return; } if (out.size() && out.back() != '-') out += ' '; out += w; };
  auto flush = [&]() { if (in_num) put(std::to_string(total + part)); total = part = 0; last = 0; in_num = false; };
  for (size_t i = 0; i < t.size(); i++) {
    std::string w = low(t[i]);
    if (t[i] == "-") { if (in_num && isNum(i + 1)) continue; flush(); put("-"); continue; }
    int k, v = numWord(w, k);
    if (v < 0) {
      // "a hundred", "one hundred and five": keep going through "a"/"and" inside a number
      if (w == "a" && !in_num && i + 1 < t.size()) { int k2; numWord(low(t[i + 1]), k2); if (k2 >= 4) { in_num = true; part = 1; last = 1; continue; } }
      if (w == "and" && in_num && last >= 4 && isNum(i + 1)) continue;
      flush(); put(t[i]); continue;
    }
    bool small_done = last == 1 || last == 2 || (last == 3 && part % 10 != 0);
    if (k == 1) { if (in_num && (small_done)) flush(); part += v; }
    else if (k == 2 || k == 3) { if (in_num && (small_done || last == 3)) flush(); part += v; }
    else if (k == 4) { if (in_num && last == 4) flush(); part = (part ? part : 1) * 100; }
    else { if (in_num && last == 5) flush(); total += (part ? part : 1) * 1000; part = 0; }
    in_num = true; last = k;
  }
  flush();
  return out;
}
