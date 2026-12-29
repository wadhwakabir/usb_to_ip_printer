// AirUSB, GPL-3.0. Apple Raster to the ESC/P-R data stream used by the L3210.
#include "airprint_raster.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

namespace esphome::usbip::airprint {
namespace {
static constexpr int PAPER_W = 2976, PAPER_H = 4209;  // Epson A4 at 360 dpi
static constexpr int PRINT_W = 2892, PRINT_H = 4125;
static constexpr int MARGIN_L = 42, MARGIN_T = 42;     // 3 mm
static constexpr size_t STAGE_CAP = 4096;

struct Job {
  Write write;
  void *arg;
  RasterResult result;
  size_t sfill{};
  uint8_t stage[STAGE_CAP];
  uint8_t line[PAPER_W * 3 + 64];
  uint8_t orow[PRINT_W * 3];
  uint8_t rle[PRINT_W * 3];
  uint16_t sxm[PRINT_W];
};

static void flush(Job &j) {
  if (!j.sfill || j.result.error) return;
  if (j.write(j.arg, j.stage, j.sfill))
    j.result.bytes += j.sfill;
  else
    j.result.error = "USB write failed";
  j.sfill = 0;
}

static void emit(Job &j, const uint8_t *p, size_t n) {
  while (n && !j.result.error) {
    size_t k = std::min(n, STAGE_CAP - j.sfill);
    memcpy(j.stage + j.sfill, p, k);
    j.sfill += k;
    p += k;
    n -= k;
    if (j.sfill == STAGE_CAP) flush(j);
  }
}

static void put_be16(uint8_t *b, uint16_t v) { b[0] = v >> 8; b[1] = v; }
static void put_be32(uint8_t *b, uint32_t v) { b[0] = v >> 24; b[1] = v >> 16; b[2] = v >> 8; b[3] = v; }
static void put_le32(uint8_t *b, uint32_t v) { b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24; }

static void emit_cmd(Job &j, char cls, const char *name, const uint8_t *data, size_t len) {
  uint8_t hh[10]; hh[0] = 0x1b; hh[1] = (uint8_t)cls; put_le32(hh + 2, (uint32_t)len); memcpy(hh + 6, name, 4);
  emit(j, hh, 10);
  if (len) emit(j, data, len);
}
static void emit_remote(Job &j, const char *tag, const uint8_t *data, size_t len) {
  uint8_t h[4]; h[0] = tag[0]; h[1] = tag[1]; h[2] = len; h[3] = len >> 8;
  emit(j, h, 4);
  if (len) emit(j, data, len);
}
static void emit_lit(Job &j, const char *s, size_t n) { emit(j, (const uint8_t *)s, n); }

static void job_header(Job &j, int quality) {
  time_t now = time(nullptr); struct tm t; localtime_r(&now, &t);
  int year = t.tm_year + 1900, mon = t.tm_mon + 1;
  if (year < 2020) { year = 2020; mon = 1; t.tm_mday = 1; t.tm_hour = t.tm_min = t.tm_sec = 0; }
  emit_lit(j, "\x00\x00\x00\x1b\x01@EJL 1284.4\n@EJL     \n", 3 + 2 + 12 + 10);
  emit_lit(j, "\x1b@", 2);
  emit_lit(j, "\x1b(R\x08\x00\x00REMOTE1", 3 + 2 + 1 + 7);
  uint8_t ti[8] = {0, (uint8_t)(year >> 8), (uint8_t)year, (uint8_t)mon, (uint8_t)t.tm_mday,
                   (uint8_t)t.tm_hour, (uint8_t)t.tm_min, (uint8_t)t.tm_sec};
  emit_remote(j, "TI", ti, 8);
  emit_remote(j, "JS", (const uint8_t *)"\x00\x00\x00\x00", 4);
  emit_remote(j, "JH", (const uint8_t *)"\x00\x00\x00\x00\x00\x00" "ESCPRLib", 14);
  emit_remote(j, "HD", (const uint8_t *)"\x00\x03\x04", 3);
  emit_remote(j, "PP", (const uint8_t *)"\x00\x01\xff", 3);
  emit_remote(j, "US", (const uint8_t *)"\x00\x05\x00", 3);
  emit_remote(j, "US", (const uint8_t *)"\x00\x08\x00", 3);
  emit_lit(j, "\x1b\x00\x00\x00", 4);
  emit_lit(j, "\x1b(R\x06\x00\x00" "ESCPR", 3 + 2 + 1 + 5);
  uint8_t setq[9] = {0, (uint8_t)quality, 0, 0, 0, 0, 0, 0, 0};
  emit_cmd(j, 'q', "setq", setq, 9);
  uint8_t seti[10] = {0};
  emit_cmd(j, 'q', "seti", seti, 10);
  uint8_t setj[22];
  put_be32(setj, PAPER_W); put_be32(setj + 4, PAPER_H);
  put_be16(setj + 8, MARGIN_T); put_be16(setj + 10, MARGIN_L);
  put_be32(setj + 12, PRINT_W); put_be32(setj + 16, PRINT_H);
  setj[20] = 0; setj[21] = 0;                    // 360x360 dpi, bidirectional
  emit_cmd(j, 'j', "setj", setj, 22);
  emit_cmd(j, 'p', "sttp", nullptr, 0);
}
static void page_end(Job &j, bool more_pages) {
  uint8_t m = more_pages ? 1 : 0;
  emit_cmd(j, 'p', "endp", &m, 1);
}
static void job_end(Job &j) {
  emit_cmd(j, 'j', "endj", nullptr, 0);
  emit_lit(j, "\x1b@", 2);
  emit_lit(j, "\x1b(R\x08\x00\x00REMOTE1", 3 + 2 + 1 + 7);
  emit_remote(j, "JE", (const uint8_t *)"\x00", 1);
  emit_lit(j, "\x1b\x00\x00\x00", 4);
}

// Epson row RLE over 3-byte pixels. Returns the
// compressed length, or 0 when raw is not larger (then send raw).
static size_t rle_row(const uint8_t *row, uint8_t *out) {
  const int npx = PRINT_W, rawlen = PRINT_W * 3;
  size_t o = 0; int i = 0;
  auto eq = [&](int a, int b) { return row[3*a] == row[3*b] && row[3*a+1] == row[3*b+1] && row[3*a+2] == row[3*b+2]; };
  while (i < npx) {
    int n;
    if (i + 1 < npx && eq(i, i + 1)) {
      n = 2;
      while (i + n < npx && n < 0x81 && eq(i + n, i)) n++;
      if ((int)o + 4 > rawlen) return 0;
      out[o] = (uint8_t)(0xFF - n + 2); memcpy(out + o + 1, row + 3*i, 3); o += 4;
    } else {
      n = 1;
      while (i + n + 1 < npx && n < 0x80 && !eq(i + n, i + n + 1)) n++;
      if ((int)o + 1 + 3*n > rawlen) return 0;
      out[o] = (uint8_t)(n - 1); memcpy(out + o + 1, row + 3*i, 3*n); o += 1 + 3*n;
    }
    i += n;
  }
  return o;
}
static void send_row(Job &j, int y, size_t rle_len, bool white) {
  if (white) return;
  const uint8_t *data = rle_len ? j.rle : j.orow;
  size_t dl = rle_len ? rle_len : (size_t)PRINT_W * 3;
  uint8_t pre[10 + 7];
  pre[0] = 0x1b; pre[1] = 'd'; put_le32(pre + 2, (uint32_t)(7 + dl)); memcpy(pre + 6, "dsnd", 4);
  put_be16(pre + 10, 0); put_be16(pre + 12, (uint16_t)y); pre[14] = rle_len ? 1 : 0; put_be16(pre + 15, (uint16_t)dl);
  emit(j, pre, 17);
  emit(j, data, dl);
  j.result.rows++;
}

// URF uses one repeat count per scanline, then PackBits-style groups of
// whole pixels. 0x80 fills the remaining pixels with white.
struct Input {
  const uint8_t *p;
  size_t left;

  const uint8_t *take(size_t n) {
    if (n > left) return nullptr;
    auto *out = p;
    p += n;
    left -= n;
    return out;
  }
};

static uint32_t be32(const uint8_t *p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

static bool decode_row(Input &in, uint8_t *dst, size_t width, size_t stride) {
  while (width) {
    const uint8_t *code = in.take(1);
    if (!code) return false;
    if (*code == 128) {
      if (dst) memset(dst, 0xff, width * stride);
      return true;
    }
    const bool repeat = *code < 128;
    const size_t count = repeat ? 1 + *code : 257 - *code;
    if (count > width) return false;
    const auto *pixels = in.take(repeat ? stride : count * stride);
    if (!pixels) return false;
    if (dst) {
      if (!repeat) memcpy(dst, pixels, count * stride);
      else if (stride == 1) memset(dst, pixels[0], count);
      else for (size_t i = 0; i < count; i++) memcpy(dst + i * stride, pixels, stride);
      dst += count * stride;
    }
    width -= count;
  }
  return true;
}

static void render(Job &j, int stride, int y, int count, int dpi) {
  // Expand W8 or pass sRGB through. Scale and crop a repeated row only once.
  bool white = true;
  for (int x = 0; x < PRINT_W; ++x) {
    const uint8_t *src = j.line + j.sxm[x] * stride;
    uint8_t *out = j.orow + x * 3;
    out[0] = src[0];
    out[1] = src[stride == 1 ? 0 : 1];
    out[2] = src[stride == 1 ? 0 : 2];
    if ((out[0] & out[1] & out[2]) != 255) white = false;
  }
  if (white) return;
  auto scaled = [dpi](int row) { return (row * 360 + dpi / 2) / dpi - MARGIN_T; };
  const int end = std::min(PRINT_H, scaled(y + count));
  const size_t len = rle_row(j.orow, j.rle);
  for (int row = std::max(0, scaled(y)); row < end && !j.result.error; ++row)
    send_row(j, row, len, false);
}

static const char *walk(Input in, Job &j, bool output) {
  const auto *header = in.take(12);
  if (!header || memcmp(header, "UNIRAST\0", 8)) return "expected Apple Raster";
  const uint32_t count = be32(header + 8);
  const bool unspecified = count == 0 || count == UINT32_MAX;
  uint32_t page = 0;
  while (in.left) {
    if ((!unspecified && page >= count) || page >= 200) return "unexpected page count";
    const auto *ph = in.take(32);
    if (!ph) return "incomplete page header";
    const uint32_t width = be32(ph + 12), height = be32(ph + 16), dpi = be32(ph + 20);
    if (!((ph[0] == 8 && ph[1] == 0) || (ph[0] == 24 && ph[1] == 1))) return "expected W8 or sRGB24";
    if (ph[2] > 1) return "expected one-sided raster";
    if (dpi != 300 && dpi != 360) return "expected 300 or 360 dpi";
    // Allow a few pixels for the different rounding used by CUPS and iOS.
    const uint32_t w = (2100 * dpi + 127) / 254, h = (2970 * dpi + 127) / 254;
    if (width < w - 6 || width > w + 6 || height < h - 6 || height > h + 6)
      return "expected A4 portrait raster";
    if (output) {
      if (page == 0) job_header(j, 1);
      else emit_cmd(j, 'p', "sttp", nullptr, 0);
      for (int x = 0; x < PRINT_W; ++x) j.sxm[x] = (x + MARGIN_L) * dpi / 360;
    }
    const int stride = ph[0] / 8;
    uint32_t y = 0;
#ifdef ESP_PLATFORM
    uint32_t groups = 0;
#endif
    while (y < height) {
      const auto *encoded = in.take(1);
      if (!encoded || *encoded + 1u > height - y ||
          !decode_row(in, output ? j.line : nullptr, width, stride)) return "incomplete raster row";
      const int repeat = *encoded + 1;
      if (output) render(j, stride, y, repeat, dpi);
      if (j.result.error) return j.result.error;
      y += repeat;
#ifdef ESP_PLATFORM
      if ((++groups & (output ? 7u : 127u)) == 0) vTaskDelay(1);
#endif
    }
    ++page;
    if (output) page_end(j, in.left != 0);
  }
  if (!page || (!unspecified && count != page)) return "missing page";
  if (output) {
    job_end(j);
    flush(j);
    if (!j.result.error) j.result.pages = page;
  }
  return j.result.error;
}
}  // namespace

RasterResult print_raster(const uint8_t *data, size_t size, Write write, void *arg) {
  if (!data || !write) return {0, 0, 0, "missing document or USB sink"};
  // The supplied ESP-IDF configuration puts these large allocations in PSRAM.
  std::unique_ptr<Job> j(new (std::nothrow) Job);
  if (!j) return {0, 0, 0, "no raster workspace"};
  j->write = write;
  j->arg = arg;
  j->result.error = walk({data, size}, *j, false);
  if (!j->result.error) j->result.error = walk({data, size}, *j, true);
  return j->result;
}

}  // namespace esphome::usbip::airprint
