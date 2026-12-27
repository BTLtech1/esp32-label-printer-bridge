// BTL Print Bridge - saved fliers in the other printer language (1.37.0).
// A saved flier is a finished print job: ZPL from one printer's driver, TSPL from another's. When the printer
// plugged in now uses the other language, the flier's pictures are read out of the job, laid out on a label in
// memory and written again in the language this printer wants. The saved flier itself is never changed.
// Only picture jobs can be translated (that's what label drivers and this bridge's own page make). Anything that
// needs the printer's own fonts, barcodes or an unknown command is refused with a reason, never half printed.
// No Arduino types in here, so it can be tested on a computer.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <string>

#ifndef FL_ALLOC
#define FL_ALLOC(n) malloc(n)
#define FL_REALLOC(p, n) realloc(p, n)
#endif

enum FlLang { FL_UNKNOWN, FL_ZPL, FL_TSPL };
typedef bool (*FlInflate)(const uint8_t *in, size_t inLen, uint8_t *out, size_t outLen);   // zlib data; true = all of out filled

struct FlOut {                               // the translated job, growing in PSRAM
  uint8_t *p = nullptr; size_t n = 0, cap = 0; bool bad = false;
  void add(const void *s, size_t l) {
    if (bad) return;
    if (n + l > cap) {
      size_t c = (n + l) * 3 / 2 + 4096; uint8_t *q = (uint8_t *)FL_REALLOC(p, c);
      if (!q) { bad = true; return; }
      p = q; cap = c;
    }
    memcpy(p + n, s, l); n += l;
  }
  void str(const char *s) { add(s, strlen(s)); }
};

struct FlPic { std::string name; uint8_t *d = nullptr; int rowb = 0, h = 0; };

struct FlConv {
  const uint8_t *in; size_t len; FlInflate inflate; FlLang to;
  FlOut out; std::string why; int labels = 0;
  uint8_t *cv = nullptr; int W = 0, H = 0; bool ink = false;
  int dpi = 203; bool flip = false;
  static const int NPIC = 8; FlPic pic[NPIC];

  ~FlConv() { free(cv); free(out.p); for (auto &p : pic) free(p.d); }
  bool fail(const std::string &s) { if (why.empty()) why = s; return false; }

  bool canvas(int w, int h) {                // a blank label
    w = (w + 7) / 8 * 8;
    if (w < 8 || h < 8 || w > 4096 || h > 12000) return fail("its label size can't be read");
    if (!cv || w != W || h != H) { free(cv); cv = (uint8_t *)FL_ALLOC((size_t)(w / 8) * h); if (!cv) return fail("not enough memory"); W = w; H = h; }
    memset(cv, 0, (size_t)(W / 8) * H); ink = false;
    return true;
  }
  // Puts a picture (1 = black) on the label. mode 0 = replace what's under it, 1 = add, 2 = invert.
  void blit(const uint8_t *d, int rowb, int h, int x, int y, int mode, uint8_t inv, int mx = 1, int my = 1) {
    int cb = W / 8;
    for (int r = 0; r < h * my; r++) {
      int yy = y + r; if (yy < 0 || yy >= H) continue;
      const uint8_t *s = d + (size_t)(r / my) * rowb; uint8_t *t = cv + (size_t)yy * cb;
      if (mx == 1 && !(x & 7)) {
        for (int i = 0; i < rowb; i++) {
          int b = x / 8 + i; if (b < 0 || b >= cb) continue;
          uint8_t v = s[i] ^ inv; t[b] = mode == 0 ? v : mode == 1 ? t[b] | v : t[b] ^ v;
          if (v) ink = true;
        }
        continue;
      }
      for (int i = 0; i < rowb * 8 * mx; i++) {
        int xx = x + i; if (xx < 0 || xx >= W) continue;
        int c = i / mx; bool on = ((s[c >> 3] ^ inv) >> (7 - (c & 7))) & 1; uint8_t m = 0x80 >> (xx & 7);
        if (on) ink = true;
        if (mode == 2) { if (on) t[xx >> 3] ^= m; }
        else if (on) t[xx >> 3] |= m;
        else if (mode == 0) t[xx >> 3] &= ~m;
      }
    }
  }

  void turn() {                              // 180 degrees, about the label's real width
    int w = labelW ? labelW : W, cb = W / 8;
    for (int y = 0; y < (H + 1) / 2; y++) {
      uint8_t *a = cv + (size_t)y * cb, *b = cv + (size_t)(H - 1 - y) * cb;
      for (int x = 0; x < (a == b ? w / 2 : w); x++) {
        int u = w - 1 - x; uint8_t ma = 0x80 >> (x & 7), mb = 0x80 >> (u & 7); bool p = a[x >> 3] & ma, q = b[u >> 3] & mb;
        if (p != q) { a[x >> 3] ^= ma; b[u >> 3] ^= mb; }
      }
    }
  }

  // Writes the label out in the new language, in bands of 32 rows with blank bands left out (as everywhere
  // else in the bridge: small pieces are easy on a cheap printer's memory).
  bool emit(int copies) {
    if (copies < 1) copies = 1;
    if (copies > 99) copies = 99;
    int cb = W / 8; char s[160];
    if (flip) turn();
    if (to == FL_TSPL) {
      // The width is given as the label's real width; a last byte of padding isn't part of it.
      snprintf(s, sizeof s, "SIZE %.1f mm,%.1f mm\r\nGAP 3 mm,0 mm\r\nDIRECTION 0\r\nCLS\r\n", (labelW ? labelW : W) * 25.4 / dpi, H * 25.4 / dpi);
    } else {
      int w = labelW ? labelW : W;
      if (!labels) { snprintf(s, sizeof s, "^XA^SZ2^JMA^MCY^PMN^PW%d^MNW^LL%d~JSN^JZY^LH0,0^LRN^XZ", w, H); out.str(s); }
      snprintf(s, sizeof s, "^XA^PW%d^LL%d^LH0,0", w, H);
    }
    out.str(s);
    static const char HX[] = "0123456789ABCDEF";
    for (int y = 0; y < H; y += 32) {
      int r = H - y < 32 ? H - y : 32, n = r * cb; const uint8_t *b = cv + (size_t)y * cb; bool any = false;
      for (int i = 0; i < n && !any; i++) any = b[i];
      if (!any) continue;
      if (to == FL_TSPL) snprintf(s, sizeof s, "BITMAP 0,%d,%d,%d,0,", y, cb, r);
      else snprintf(s, sizeof s, "^FO0,%d^GFA,%d,%d,%d,", y, n, n, cb);
      out.str(s);
      uint8_t t[256]; int k = 0;
      for (int i = 0; i < n; i++) {
        if (to == FL_TSPL) t[k++] = ~b[i]; else { t[k++] = HX[b[i] >> 4]; t[k++] = HX[b[i] & 15]; }
        if (k == 256 || i == n - 1) { out.add(t, k); k = 0; }
      }
      out.str(to == FL_TSPL ? "\r\n" : "^FS");
    }
    if (to == FL_TSPL) snprintf(s, sizeof s, "PRINT 1,%d\r\n", copies);
    else snprintf(s, sizeof s, "^PQ%d,0,1,Y^XZ", copies);
    out.str(s); labels++;
    return !out.bad || fail("not enough memory");
  }
  int labelW = 0;

  // ---------------------------------------------------------------- reading ZPL
  static int hx(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
  static int b64(int c) { return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1; }
  // Picture data at p: plain hex, hex with ZPL's repeat letters, or base64 (packed or not). Moves p past it.
  uint8_t *zData(size_t &p, long total, int rowb) {
    if (total <= 0 || rowb <= 0 || total > 4000000 || rowb > 1024 || total % rowb) { fail("a picture in it can't be read"); return nullptr; }
    uint8_t *d = (uint8_t *)FL_ALLOC(total); if (!d) { fail("not enough memory"); return nullptr; }
    memset(d, 0, total);
    while (p < len && (in[p] == '\r' || in[p] == '\n' || in[p] == ' ')) p++;
    if (p + 5 < len && in[p] == ':') if (!memcmp(in + p, ":Z64:", 5) || !memcmp(in + p, ":B64:", 5)) {
      bool z = in[p + 1] == 'Z'; p += 5;
      size_t e = p; while (e < len && in[e] != ':' && in[e] != '^' && in[e] != '~') e++;
      uint8_t *raw = (uint8_t *)FL_ALLOC((e - p) * 3 / 4 + 4); size_t n = 0; uint32_t acc = 0; int bits = 0;
      if (!raw) { free(d); fail("not enough memory"); return nullptr; }
      for (; p < e; p++) { int v = b64(in[p]); if (v < 0) continue; acc = acc << 6 | v; bits += 6; if (bits >= 8) { bits -= 8; raw[n++] = acc >> bits; } }
      bool ok = z ? inflate(raw, n, d, total) : n >= (size_t)total;
      if (ok && !z) memcpy(d, raw, total);
      free(raw);
      if (!ok) { free(d); fail("a picture in it is damaged"); return nullptr; }
      while (p < len && in[p] != '^' && in[p] != '~') p++;      // the checksum
      return d;
    }
    long nib = 0, all = total * 2, row = rowb * 2; int rep = 0;
    auto put = [&](int v, long k) { while (k-- > 0 && nib < all) { if (v) d[nib >> 1] |= nib & 1 ? v : v << 4; nib++; } };
    for (; p < len && in[p] != '^' && in[p] != '~'; p++) {
      int c = in[p], v;
      if (c >= 'G' && c <= 'Y') rep += c - 'F';
      else if (c >= 'g' && c <= 'z') rep += (c - 'f') * 20;
      else if ((v = hx(c)) >= 0) { put(v, rep ? rep : 1); rep = 0; }
      else if (c == ',') { if (nib < all) put(0, row - nib % row); rep = 0; }
      else if (c == '!') { if (nib < all) put(15, row - nib % row); rep = 0; }
      else if (c == ':') { if (nib >= row && nib + row <= all && !(nib % row)) { memcpy(d + nib / 2, d + nib / 2 - rowb, rowb); nib += row; } rep = 0; }
      else if (c != '\r' && c != '\n' && c != ' ') { free(d); fail("a picture in it can't be read"); return nullptr; }
    }
    return d;
  }
  static std::string picName(std::string s) {           // "R:NAME.GRF" and "NAME" are the same picture
    size_t a = s.find(':'); if (a != std::string::npos) s = s.substr(a + 1);
    a = s.find('.'); if (a != std::string::npos) s = s.substr(0, a);
    while (s.size() && (uint8_t)s.back() <= ' ') s.pop_back();
    return s;
  }
  // The next comma-separated value, up to the next command.
  std::string arg(size_t &p) {
    std::string s; while (p < len && in[p] != ',' && in[p] != '^' && in[p] != '~') { if (in[p] >= ' ') s += (char)in[p]; p++; }
    if (p < len && in[p] == ',') p++;
    return s;
  }
  static int num(const std::string &s, int def) { return s.size() && (s[0] == '-' || (s[0] >= '0' && s[0] <= '9')) ? atoi(s.c_str()) : def; }

  bool zpl() {
    int pw = 812, ll = 1218, lhx = 0, lhy = 0, fx = 0, fy = 0, copies = 1; bool ft = false, open = false;
    auto ensure = [&]() { return open || (labelW = pw, dpi = pw > 880 ? 300 : 203, open = canvas(pw, ll)); };
    size_t p = 0;
    while (p < len) {
      if (in[p] != '^' && in[p] != '~') { p++; continue; }
      if (p + 2 >= len) break;
      char c0 = in[p], c1 = in[p + 1] & ~0x20, c2 = in[p + 2]; if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
      p += 3;
      auto is = [&](const char *k) { return c1 == k[0] && c2 == k[1]; };
      if (c0 == '^') {
        if (is("XA")) { open = false; copies = 1; fx = lhx; fy = lhy; ft = false; continue; }
        if (is("XZ")) { if (open && ink && !emit(copies)) return false; open = false; continue; }
        if (is("PW")) { pw = num(arg(p), pw); if (open && ink) return fail("its label size changes half way"); open = false; continue; }
        if (is("LL")) { ll = num(arg(p), ll); if (open && ink) return fail("its label size changes half way"); open = false; continue; }
        if (is("LH")) { lhx = num(arg(p), lhx); lhy = num(arg(p), lhy); continue; }
        if (is("FO") || is("FT")) { ft = c2 == 'T'; fx = lhx + num(arg(p), 0); fy = lhy + num(arg(p), 0); continue; }
        if (is("PQ")) { copies = num(arg(p), 1); continue; }
        if (is("GF")) {
          std::string f = arg(p); arg(p); long tot = num(arg(p), 0); int rb = num(arg(p), 0); uint8_t *d;
          if (f == "A" || f == "a") d = zData(p, tot, rb);
          else if ((f == "B" || f == "b") && tot > 0 && rb > 0 && tot % rb == 0 && p + tot <= len) { d = (uint8_t *)FL_ALLOC(tot); if (d) { memcpy(d, in + p, tot); p += tot; } }
          else return fail("a picture in it can't be read");
          if (!d) return fail("not enough memory");
          if (!ensure()) { free(d); return false; }
          int h = tot / rb; blit(d, rb, h, fx, ft ? fy - h : fy, 1, 0); free(d);
          continue;
        }
        if (is("XG") || is("IM")) {
          std::string nm = picName(arg(p)); int mx = 1, my = 1; if (is("XG")) { mx = num(arg(p), 1); my = num(arg(p), 1); }
          FlPic *g = nullptr; for (auto &q : pic) if (q.d && q.name == nm) g = &q;
          if (!g || mx < 1 || my < 1 || mx > 10 || my > 10) return fail("it uses a picture stored in the old printer");
          if (!ensure()) return false;
          blit(g->d, g->rowb, g->h, fx, ft ? fy - g->h * my : fy, 1, 0, mx, my);
          continue;
        }
        if (is("PO")) { flip = in[p < len ? p : len - 1] == 'I'; continue; }
        if (is("PM") || is("LR")) { if (p < len && in[p] == 'Y') return fail("it's printed mirrored or inverted"); continue; }
        if (is("JM")) { if (p < len && in[p] == 'B') return fail("it's in half resolution"); continue; }
        static const char *const OK[] = {"FS", "FX", "FW", "CI", "CF", "BY", "SZ", "MC", "MN", "MM", "MT", "MD", "MF", "PR", "PF", "JZ", "JU", "JS", "ID", "EG", "LT", "LS", "XB", "PP", "MU", "ST", "KD", "SL", "SE", "ML", "SS", "TO"};
        bool ok = false; for (auto k : OK) ok = ok || is(k);
        if (!ok) { char t[100]; snprintf(t, sizeof t, "it uses the old printer's own fonts, barcodes or lines (^%c%c)", c1 >= ' ' && c1 < 127 ? c1 : '?', c2 >= ' ' && c2 < 127 ? c2 : '?'); return fail(t); }
      } else {
        if (is("DG")) {
          std::string nm = picName(arg(p)); long tot = num(arg(p), 0); int rb = num(arg(p), 0);
          uint8_t *d = zData(p, tot, rb); if (!d) return false;
          FlPic *g = nullptr; for (auto &q : pic) if (q.d && q.name == nm) g = &q;
          if (!g) for (auto &q : pic) if (!q.d) { g = &q; break; }
          if (!g) { free(d); return fail("it has too many pictures"); }
          free(g->d); g->d = d; g->name = nm; g->rowb = rb; g->h = tot / rb;
        } else if (is("CC") || is("CT") || is("CD") || is("DY") || is("DB")) return fail("it uses commands the bridge can't read");
        // other ~ commands are printer settings (darkness, tear-off, sensors): not needed
      }
    }
    return labels || fail("no picture was found in it");
  }

  // ---------------------------------------------------------------- reading TSPL
  // "101.6 mm", "4" (inches) or "812 dot" in dots
  static int dots(const char *s) {
    double v = atof(s); if (strstr(s, "dot") || strstr(s, "DOT")) return (int)v;
    return (int)lround(strstr(s, "mm") || strstr(s, "MM") ? v * 203 / 25.4 : v * 203);
  }
  bool tspl() {
    int w = 812, h = 1218, rx = 0, ry = 0; bool open = false; size_t p = 0;
    auto ensure = [&](int need) {
      if (open) return true;
      dpi = need > w + 16 ? 300 : 203;       // the picture is wider than the label at 203 dots an inch: a 300 dpi one
      labelW = dpi == 300 ? (int)lround(w * 300 / 203.0) : w;
      return open = canvas(labelW, dpi == 300 ? (int)lround(h * 300 / 203.0) : h);
    };
    while (p < len) {
      while (p < len && in[p] <= ' ') p++;
      if (p >= len) break;
      size_t a = p; while (p < len && in[p] >= 'A' && in[p] <= 'Z') p++;
      std::string k((const char *)in + a, p - a);
      if (k == "BITMAP") {
        int v[5]; bool ok = true;
        for (int i = 0; i < 5 && ok; i++) {
          while (p < len && in[p] == ' ') p++;
          size_t s = p; v[i] = 0; bool neg = p < len && in[p] == '-'; if (neg) { p++; s++; }
          while (p < len && in[p] >= '0' && in[p] <= '9' && p - s < 7) v[i] = v[i] * 10 + in[p++] - '0';
          if (neg) v[i] = -v[i];
          ok = p > s && p < len && in[p] == ','; p++;
        }
        if (!ok || v[2] < 1 || v[3] < 1 || v[2] > 1024 || v[3] > 12000) return fail("a picture in it can't be read");
        if (v[4] < 0 || v[4] > 2) return fail("its pictures are packed in a way the bridge can't read");
        size_t n = (size_t)v[2] * v[3]; if (p + n > len) return fail("a picture in it is cut short");
        if (!ensure(rx + v[0] + v[2] * 8)) return false;
        blit(in + p, v[2], v[3], rx + v[0], ry + v[1], v[4], 0xFF); p += n;
        continue;
      }
      size_t e = p; while (e < len && in[e] != '\r' && in[e] != '\n') e++;
      if (e - p > 200) return fail("it uses commands the bridge can't read");
      std::string r((const char *)in + p, e - p); p = e;
      size_t c = r.find(',');
      if (k == "SIZE") { int nw = dots(r.c_str()), nh = c == std::string::npos ? h : dots(r.c_str() + c + 1); if (r.find("mm") != std::string::npos && c != std::string::npos && r.find("mm") > c) nw = dots((r.substr(0, c) + " mm").c_str()); if (nw != w || nh != h) { if (open && ink) return fail("its label size changes half way"); open = false; } w = nw; h = nh; }
      else if (k == "CLS") { if (open && !canvas(W, H)) return false; }
      else if (k == "DIRECTION") { flip = atoi(r.c_str()) == 1; if (c != std::string::npos && atoi(r.c_str() + c + 1)) return fail("it's printed mirrored or inverted"); }
      else if (k == "REFERENCE") { rx = atoi(r.c_str()); ry = c == std::string::npos ? 0 : atoi(r.c_str() + c + 1); }
      else if (k == "PRINT") {
        int m = atoi(r.c_str()), n = c == std::string::npos ? 1 : atoi(r.c_str() + c + 1);
        if (open && ink) { if (!emit((m < 1 ? 1 : m) * (n < 1 ? 1 : n))) return false; if (flip) turn(); }   // the picture stays until CLS
      }
      else {
        static const char *const OK[] = {"GAP", "BLINE", "OFFSET", "SPEED", "DENSITY", "SET", "SHIFT", "CODEPAGE", "COUNTRY", "HOME", "SOUND", "CUT", "LIMITFEED", "GAPDETECT", "BLINEDETECT", "AUTODETECT", "SELFTEST", "EOP", "INITIALPRINTER", "DELAY"};
        bool ok = false; for (auto q : OK) ok = ok || k == q;
        if (!ok) return fail("it uses the old printer's own fonts, barcodes or lines (" + (k.size() ? k.substr(0, 12) : std::string("?")) + ")");
      }
    }
    return labels || fail("no picture was found in it");
  }
};

// Which language is this job in? Looks at its first bytes only.
static FlLang flLang(const uint8_t *b, size_t n) {
  if (n > 1024) n = 1024;
  auto line = [&](const char *k) { size_t l = strlen(k); for (size_t i = 0; i + l <= n; i++) if ((!i || b[i - 1] <= ' ') && !memcmp(b + i, k, l)) return true; return false; };
  for (size_t i = 0; i + 3 <= n; i++) {
    if (b[i] == '^' && (b[i + 1] | 32) == 'x' && (b[i + 2] | 32) == 'a') return FL_ZPL;
    if (b[i] == '~' && (b[i + 1] | 32) == 'd' && (b[i + 2] | 32) == 'g') return FL_ZPL;
    if (b[i] > 126) break;                   // picture data: the commands before it have been seen
  }
  if (line("SIZE ") || line("CLS\r") || line("CLS\n") || line("BITMAP ")) return FL_TSPL;
  return FL_UNKNOWN;
}
