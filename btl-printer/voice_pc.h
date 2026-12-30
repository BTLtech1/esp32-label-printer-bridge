// The recording an ear board sends for a PC to turn into text: collecting its pieces, and reading the PC's answer.
// Plain C++ without Arduino parts, so it can be tested on a computer. How the ear sends it is described in btl-ear's ear/patch.py.
#pragma once
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include "btl_adpcm.h"

#define AUD_PIECE 240
#define AUD_MAX_BYTES 80000          // 10 seconds
#define AUD_MAX_PIECES ((AUD_MAX_BYTES + AUD_PIECE - 1) / AUD_PIECE)
enum { AUD_FREE = 0, AUD_GETTING, AUD_READY, AUD_AT_PC, AUD_DONE };

struct AudSlot {
  volatile int state = AUD_FREE;
  uint8_t mac[6] = {0}, id = 0;
  uint8_t *buf = nullptr;            // AUD_MAX_BYTES, set once by the bridge
  int pieces = 0, bytes = 0, got = 0;
  uint32_t samples = 0, at = 0;      // at: when it last changed (ms)
  uint8_t have[(AUD_MAX_PIECES + 7) / 8] = {0};
  bool mine(const uint8_t *m, uint8_t i) const { return i == id && !memcmp(m, mac, 6); }

  // "BTLW" id 0 pieces(2) samples(4): room for a recording from this ear?
  bool offer(const uint8_t *m, const uint8_t *d, int len, uint32_t now) {
    if (!buf || len < 12) return false;
    if (state == AUD_AT_PC || state == AUD_DONE) return false;
    if (state != AUD_FREE && memcmp(m, mac, 6) && now - at < 3000) return false;   // another ear is sending one
    if (state == AUD_GETTING && mine(m, d[4])) return true;                        // asked again: our answer got lost
    uint32_t smp; memcpy(&smp, d + 8, 4);
    int p = d[6] | d[7] << 8;
    if (!smp || smp > AUD_MAX_BYTES * 2 || p != (int)(((smp + 1) / 2 + AUD_PIECE - 1) / AUD_PIECE)) return false;
    memcpy(mac, m, 6); id = d[4]; pieces = p; samples = smp; bytes = (smp + 1) / 2; got = 0; at = now;
    memset(have, 0, sizeof have);
    state = AUD_GETTING;
    return true;
  }
  // "BTLS" id piece(2) data
  void piece(const uint8_t *m, const uint8_t *d, int len, uint32_t now) {
    if (state != AUD_GETTING || len < 8 || !mine(m, d[4])) return;
    int i = d[5] | d[6] << 8, n = len - 7;
    if (i >= pieces) return;
    if (n != (i == pieces - 1 ? bytes - i * AUD_PIECE : AUD_PIECE)) return;
    at = now;
    if (have[i / 8] >> (i % 8) & 1) return;
    memcpy(buf + i * AUD_PIECE, d + 7, n);
    have[i / 8] |= 1 << (i % 8); got++;
  }
  // "BTLZ" id: writes the answer (up to 226 bytes) and returns its length
  int finish(const uint8_t *m, const uint8_t *d, int len, uint32_t now, uint8_t *out) {
    memcpy(out, "BTLN", 4); out[4] = len >= 5 ? d[4] : 0;
    if (len < 5 || !mine(m, d[4]) || (state != AUD_GETTING && state != AUD_READY)) return 5;
    out[3] = 'R'; out[5] = 0; at = now;
    if (state == AUD_GETTING)
      for (int i = 0; i < pieces && out[5] < 110; i++)
        if (!(have[i / 8] >> (i % 8) & 1)) { out[6 + 2 * out[5]] = i; out[7 + 2 * out[5]] = i >> 8; out[5]++; }
    if (!out[5]) state = AUD_READY;
    return 6 + 2 * out[5];
  }
};

// The label font has plain letters only: curly quotes, dashes and accents become their plain forms, emoji are dropped.
static inline void plainLetter(uint32_t u, std::string &t) {
  static const char *latin = "AAAAAA\1CEEEEIIIIDNOOOOOxOUUUUY\2\3aaaaaa\4ceeeeiiiidnooooo/ouuuuy\2y";   // U+00C0 to U+00FF
  if (u < 128) t += u < 32 && u != '\n' ? ' ' : (char)u;
  else if (u == 0x2019 || u == 0x2018) t += '\'';
  else if (u == 0x201C || u == 0x201D) t += '"';
  else if (u >= 0x2010 && u <= 0x2014) t += '-';
  else if (u == 0x2026) t += "...";
  else if (u == 0xA0) t += ' ';
  else if (u >= 0xC0 && u <= 0xFF) { char c = latin[u - 0xC0]; if (c == 1) t += "AE"; else if (c == 2) t += "th"; else if (c == 3) t += "ss"; else if (c == 4) t += "ae"; else t += c; }
  }
static inline void plainLetters(const std::string &s, std::string &o) {   // UTF-8 in, plain letters out
  for (size_t i = 0; i < s.size(); i++) {
    unsigned char c = s[i];
    if (c < 0x80) { plainLetter(c, o); continue; }
    if (c < 0xC0) continue;
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1; uint32_t u = c & (0x3F >> n);
    while (n-- && i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80) u = u << 6 | (s[++i] & 0x3F);
    plainLetter(u, o);
  }
}

// The PC's answer: the first "text":"..." in the JSON body, made fit for a label. false = no text field in it.
static inline bool voicePcText(const std::string &r, std::string &o) {
  o.clear();
  size_t k = r.find("\"text\"");
  if (k == std::string::npos || (k = r.find(':', k)) == std::string::npos || (k = r.find('"', k)) == std::string::npos) return false;
  std::string t;
  auto put = [&](uint32_t u) { plainLetter(u, t); };
  bool closed = false;
  for (size_t i = k + 1; i < r.size(); i++) {
    unsigned char c = r[i];
    if (c == '"') { closed = true; break; }
    if (c == '\\' && i + 1 < r.size()) {
      char e = r[++i];
      if (e == 'n' || e == 't' || e == 'r') t += ' ';
      else if (e == 'u' && i + 4 < r.size()) { put(strtoul(r.substr(i + 1, 4).c_str(), nullptr, 16)); i += 4; }
      else t += e;
    } else if (c >= 0xC0) {   // UTF-8
      int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1; uint32_t u = c & (0x3F >> n);
      while (n-- && i + 1 < r.size()) u = u << 6 | (r[++i] & 0x3F);
      put(u);
    } else put(c);
  }
  if (!closed) return false;
  // Whisper's extras: [BLANK_AUDIO], (music), *sighs*: drop them, squeeze spaces, drop the full stop at the end
  char until = 0;
  for (char c : t) {
    if (until) { if (c == until) until = 0; continue; }
    if (c == '[') { until = ']'; continue; }
    if (c == '(') { until = ')'; continue; }
    if (c == '*') { until = '*'; continue; }
    if (c == ' ' && (o.empty() || o.back() == ' ')) continue;
    o += c;
  }
  while (!o.empty() && strchr(" .!?,;:-", o.back())) o.pop_back();
  size_t a = 0; while (a < o.size() && strchr(" .!?,;:-", o[a])) a++;
  o.erase(0, a);
  return true;
}

// Splits an HTTP answer. true once all of it is here (ended = the other side closed the connection).
static inline bool httpAnswer(const std::string &r, bool ended, int &code, std::string &body) {
  code = 0; body.clear();
  size_t b = r.find("\r\n\r\n");
  if (r.compare(0, 5, "HTTP/") || b == std::string::npos) return false;
  size_t sp = r.find(' '); if (sp < b) code = atoi(r.c_str() + sp + 1);
  std::string h = r.substr(0, b); b += 4;
  for (char &c : h) if (c >= 'A' && c <= 'Z') c += 32;
  size_t c = h.find("\r\ntransfer-encoding:");
  if (c != std::string::npos && h.substr(c + 20, 20).find("chunked") != std::string::npos) {
    for (size_t i = b;;) {
      size_t e = r.find("\r\n", i); if (e == std::string::npos) return ended;
      unsigned long n = strtoul(r.c_str() + i, nullptr, 16);
      if (!n) return true;
      if (n > 65536) return ended;
      i = e + 2; body.append(r, i, n);
      if (r.size() < i + n + 2) return ended;
      i += n + 2;
    }
  }
  body = r.substr(b);
  c = h.find("\r\ncontent-length:");
  if (c != std::string::npos) return body.size() >= strtoul(h.c_str() + c + 17, nullptr, 10) || ended;
  return ended;
}
// A key for an online speech service: one word of plain characters, so it can't break the request it's put in.
static inline bool goodKey(const char *k) {
  size_t n = strlen(k); if (n < 10 || n > 200) return false;
  for (size_t i = 0; i < n; i++) if (k[i] <= ' ' || k[i] > '~') return false;
  return true;
}
