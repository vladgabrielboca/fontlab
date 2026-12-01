// LD_PRELOAD shim for Chromium-family apps (browsers, Electron, CEF, AppImages):
//  - adds --text-contrast/--text-gamma to a browser's own command line (browser UI, see
//    __libc_start_main) and injects them into renderers (Chromium does not forward these
//    Skia switches to renderers), via both the zygote fork socket and no-zygote exec*.
//  - sets FONTCONFIG_FILE to ~/.config/fontlab/chromium-fonts.conf (when present and not
//    already set), so CSS system-ui and Windows web fonts work even when an app is launched
//    from a keybind, a terminal or the app launcher. Only the Chromium process that loaded
//    the shim reads it: every exec*/posix_spawn from it drops the variable again, so a
//    terminal, editor or helper the app starts keeps the desktop's own fontconfig.
// Safe to load session-wide via LD_PRELOAD: non-Chromium processes exit shim_init() after
// a single access() check and hit a one-branch fast path in every hooked call. All real_*
// symbols are resolved in shim_init() so forked children never call dlsym(). REAL() still
// resolves one on first use, because constructors of the program's own libraries run
// before shim_init() and may spawn or exec (fork() comes later, when all are set).
//  - with LCD_FILTER=box|ft-default|cleartype, swaps Skia's subpixel (LCD) filter table in
//    memory in every Chromium process (see patch_skia), and stays in LD_PRELOAD so zygote,
//    GPU and utility processes load it too.
//  - with GRAY_GAMMA/GRAY_CONTRAST or STEM_DARKEN, hooks SkScalerContext::GenerateImageFromPath
//    (located dynamically from the unique LCD_STOCK table reference, failing safely to no-op on
//    unrecognized builds) to give grayscale (kA8) text its own linear-light gamma/contrast LUT
//    (fixing Electron apps and composited dark layers) and/or apply size-aware, grid-preserving
//    stem darkening to every font including web fonts.
// Values: ~/.config/fontlab/chromium-text.conf, written by fontlab, or $FONTLAB_TEXT_CONF.
// Missing file = no change.
// Fork message (base::Pickle): u32 payload_size | i32 cmd | str process_type | i32 argc | argc x str | rest
// str = i32 len + bytes, padded to 4.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static ssize_t (*real_sendmsg)(int, const struct msghdr *, int);
static int (*real_execve)(const char *, char *const[], char *const[]);
static int (*real_execv)(const char *, char *const[]);
static int (*real_execvp)(const char *, char *const[]);
static int (*real_execvpe)(const char *, char *const[], char *const[]);
static int (*real_posix_spawn)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                               const posix_spawnattr_t *, char *const[], char *const[]);
static int (*real_posix_spawnp)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                                const posix_spawnattr_t *, char *const[], char *const[]);
typedef int (*main_fn)(int, char **, char **);
typedef int (*start_fn)(main_fn, int, char **, void (*)(void), void (*)(void), void (*)(void), void *);
static start_fn real_start;
#define REAL(name) ({ \
  if (!real_##name) real_##name = (__typeof__(real_##name))dlsym(RTLD_NEXT, #name); \
  real_##name; })
static char extra[2][64];
static int have_extra = 0;
static int is_chromium = 0;
static int is_browser = 0;   // a web browser (BROWSER_EXES), not an Electron or CEF app
static char fc_env[600];     // "FONTCONFIG_FILE=<path>" when the shim set it, else empty

enum lcd_mode { LCD_STOCK_MODE = 0, LCD_BOX_MODE = 1, LCD_FT_DEFAULT_MODE = 2, LCD_CLEARTYPE_MODE = 3 };
static int lcd_mode = LCD_STOCK_MODE;
static double cfg_contrast = 0.2;
static double cfg_gamma = 1.2;
static int have_gray_override = 0;
static double gray_contrast = 0.2;
static double gray_gamma = 1.2;
static double stem_boost = 0.0;

static void load_conf(void) {
  have_extra = 0;
  lcd_mode = LCD_STOCK_MODE;
  cfg_contrast = 0.2;
  cfg_gamma = 1.2;
  have_gray_override = 0;
  stem_boost = 0.0;
  char path[512], line[128], c[32] = "", g[32] = "", lf[32] = "";
  char gc[32] = "", gg[32] = "", sd[32] = "";
  const char *own = getenv("FONTLAB_TEXT_CONF");
  const char *home = getenv("HOME");
  if (own && *own) snprintf(path, sizeof path, "%s", own);
  else if (home) snprintf(path, sizeof path, "%s/.config/fontlab/chromium-text.conf", home);
  else return;
  FILE *f = fopen(path, "r");
  if (!f) return;
  while (fgets(line, sizeof line, f)) {
    sscanf(line, "CONTRAST=%31[0-9.]", c);
    sscanf(line, "GAMMA=%31[0-9.]", g);
    sscanf(line, "LCD_FILTER=%31[a-z-]", lf);
    sscanf(line, "GRAY_CONTRAST=%31[0-9.]", gc);
    sscanf(line, "GRAY_GAMMA=%31[0-9.]", gg);
    sscanf(line, "STEM_DARKEN=%31[0-9.]", sd);
  }
  fclose(f);
  if (!strcmp(lf, "box")) lcd_mode = LCD_BOX_MODE;
  else if (!strcmp(lf, "ft-default")) lcd_mode = LCD_FT_DEFAULT_MODE;
  else if (!strcmp(lf, "cleartype")) lcd_mode = LCD_CLEARTYPE_MODE;
  if (*c && *g) {
    cfg_contrast = strtod(c, NULL);
    cfg_gamma = strtod(g, NULL);
    snprintf(extra[0], sizeof extra[0], "--text-contrast=%s", c);
    snprintf(extra[1], sizeof extra[1], "--text-gamma=%s", g);
    have_extra = 1;
  }
  if (*gc || *gg) {
    gray_contrast = *gc ? strtod(gc, NULL) : cfg_contrast;
    gray_gamma = *gg ? strtod(gg, NULL) : cfg_gamma;
    have_gray_override = 1;
  }
  if (*sd) {
    double v = strtod(sd, NULL);
    if (v > 0.0 && v <= 1.5) stem_boost = v;
  }
}

static void load_fontconfig(void) {
  if (getenv("FONTCONFIG_FILE")) return;
  const char *home = getenv("HOME");
  if (!home || !*home) return;
  char path[512];
  int n = snprintf(path, sizeof path, "%s/.config/fontlab/chromium-fonts.conf", home);
  if (n > 0 && (size_t)n < sizeof path && access(path, R_OK) == 0 &&
      setenv("FONTCONFIG_FILE", path, 0) == 0) {
    snprintf(fc_env, sizeof fc_env, "FONTCONFIG_FILE=%s", path);
  }
}

// ---- Math helpers without libm (keeps the session-wide preload free of libm.so) ----
static double clamp01(double x) { return x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x); }

static double pow01(double x, double p) {
  if (x <= 0.0) return 0.0;
  if (x >= 1.0) return 1.0;
  // Range-reduced natural log: x = m * 2^e, m in [0.5, 1.0], then log(m) via atanh series.
  int e = 0;
  double m = x;
  while (m < 0.5) { m *= 2.0; e--; }
  while (m > 1.0) { m *= 0.5; e++; }
  double t = (m - 1.0) / (m + 1.0), t2 = t * t;
  double lnm = 2.0 * t * (1.0 + t2 * (1.0/3.0 + t2 * (1.0/5.0 + t2 * (1.0/7.0 + t2 * (1.0/9.0 + t2 * (1.0/11.0))))));
  double y = p * (lnm + (double)e * 0.69314718055994530942);
  // exp(y) = 2^k * exp(r), |r| <= ln(2)/2
  double kf = y * 1.44269504088896340736;
  int k = (int)(kf >= 0.0 ? kf + 0.5 : kf - 0.5);
  double r = y - (double)k * 0.69314718055994530942;
  double er = 1.0 + r * (1.0 + r * (0.5 + r * (1.0/6.0 + r * (1.0/24.0 + r * (1.0/120.0 + r * (1.0/720.0 + r / 5040.0))))));
  while (k > 0) { er *= 2.0; k--; }
  while (k < 0) { er *= 0.5; k++; }
  return clamp01(er);
}

static uint8_t round_u8(double v, int maxv) {
  long n = (long)(clamp01(v) * (double)maxv + 0.5);
  return (uint8_t)(n < 0 ? 0 : (n > maxv ? maxv : n));
}

// Exact port of Skia's SkTMaskGamma_build_correcting_lut (src/core/SkMaskGamma.cpp).
static void build_gamma_lut(uint8_t lut[256], double src, double contrast, double gamma) {
  double dst = 1.0 - src;
  double lin_src = pow01(src, gamma);
  double lin_dst = pow01(dst, gamma);
  double adj_c = contrast * lin_dst;
  double diff = src - dst;
  int near_mid = (diff > -1e-4 && diff < 1e-4);
  for (int i = 0; i < 256; i++) {
    double raw = (double)i / 255.0;
    double a = raw + (1.0 - raw) * adj_c * raw;
    double lin_out = lin_src * a + (1.0 - a) * lin_dst;
    double out = pow01(lin_out, 1.0 / gamma);
    double res = near_mid ? a : (out - dst) / diff;
    lut[i] = round_u8(res, 255);
  }
}

// ---- Skia LCD filter + GenerateImageFromPath hook ----
// Skia renders subpixel glyphs from outlines (Chromium uses Fontations, so all of them)
// with pack4xHToMask() in SkScalerContext.cpp: 4 samples per pixel, then a 12-tap FIR per
// colour channel from a compiled-in uint32[36] table (a Gaussian, sigma 5/3 sample). That
// is wider than ClearType, so text looks soft. The shim finds the table by content in the
// read-only segments of the main executable (Chromium, Electron) and of libcef.so /
// libelectron*.so (CEF apps such as Spotify), and overwrites it in this process only
// (copy-on-write page). Renderers forked from the zygote inherit the patched page.
// Measurements: docs/research/experiments.md, Experiments 5 and 13.
static const uint32_t LCD_STOCK[36] = {
  3, 11, 28, 51, 64, 57, 36, 16, 5, 1, 0, 0,
  0, 2, 8, 22, 43, 61, 61, 43, 22, 8, 2, 0,
  0, 0, 1, 5, 16, 36, 57, 64, 51, 28, 11, 3};
// Each table has 3 rows of 12 taps summing to 0x110 (272), B = reversed(R), G symmetric.
// box: 1-pixel box filter (sharpest, exact Windows chroma 0.415 with hinting=none).
static const uint32_t LCD_BOX[36] = {
  0, 0, 23, 68, 68, 68, 45, 0, 0, 0, 0, 0,
  0, 0, 0, 0, 68, 68, 68, 68, 0, 0, 0, 0,
  0, 0, 0, 0, 0, 45, 68, 68, 68, 23, 0, 0};
// ft-default: FreeType FT_LCD_FILTER_DEFAULT [8, 77, 86, 77, 8]/256 on Skia's 4x grid.
static const uint32_t LCD_FT_DEFAULT[36] = {
  0, 4, 25, 61, 69, 64, 43, 6, 0, 0, 0, 0,
  0, 0, 2, 6, 61, 67, 67, 61, 6, 2, 0, 0,
  0, 0, 0, 0, 6, 43, 64, 69, 61, 25, 4, 0};
// cleartype: tight 5-tap [1, 3, 4, 3, 1]/12 — lower R/B fringe peak, curbs 3D pop-out.
static const uint32_t LCD_CLEARTYPE[36] = {
  0, 11, 28, 51, 68, 57, 40, 17, 0, 0, 0, 0,
  0, 0, 6, 17, 51, 62, 62, 51, 17, 6, 0, 0,
  0, 0, 0, 0, 17, 40, 57, 68, 51, 28, 11, 0};

// Precomputed tables for hook_generate_image_from_path (zero float math on hot path).
// 9 luminance buckets match Skia's SkMaskGamma<3, 3, 3> quantization (src = b / 8.0).
static uint8_t gray_luts[9][256];
static uint8_t ref_mid[9];
static uint8_t ref_q1[9];
// 6 size-taper levels: idx 0 = off (size >= 15), idx 5 = full (size <= 10).
static uint8_t darken_a8[6][256];
static uint8_t darken_r5[6][32];
static uint8_t darken_g6[6][64];

static void init_hook_tables(void) {
  if (have_gray_override) {
    uint8_t tmp[256];
    for (int b = 0; b < 9; b++) {
      double src = (double)b / 8.0;
      build_gamma_lut(tmp, src, cfg_contrast, cfg_gamma);
      ref_mid[b] = tmp[128];
      ref_q1[b] = tmp[64];
      build_gamma_lut(gray_luts[b], src, gray_contrast, gray_gamma);
    }
  }
  if (stem_boost > 0.0) {
    for (int idx = 0; idx < 6; idx++) {
      double k = stem_boost * ((double)idx / 5.0);
      for (int i = 0; i < 256; i++) {
        double a = (double)i / 255.0;
        darken_a8[idx][i] = round_u8(a + k * a * (1.0 - a), 255);
      }
      for (int i = 0; i < 32; i++) {
        double a = (double)i / 31.0;
        darken_r5[idx][i] = round_u8(a + k * a * (1.0 - a), 31);
      }
      for (int i = 0; i < 64; i++) {
        double a = (double)i / 63.0;
        darken_g6[idx][i] = round_u8(a + k * a * (1.0 - a), 63);
      }
    }
  }
}

#if defined(__x86_64__)
// Exact ABI layouts of SkMaskBuilder (same prefix as SkMask) and SkMaskGamma::PreBlend.
typedef struct {
  uint8_t *fImage;
  int32_t fLeft, fTop, fRight, fBottom;
  uint32_t fRowBytes;
  uint8_t fFormat;   // 1 = kA8_Format, 4 = kLCD16_Format
} SkMaskView;

typedef struct {
  const void *fParent;
  const uint8_t *fR;
  const uint8_t *fG;
  const uint8_t *fB;
} SkPreBlendView;

typedef void (*gen_img_fn)(const SkMaskView *mask, const void *path,
                           const SkPreBlendView *preBlend,
                           int doBGR, int doVert, int a8LCD, int hairline);
static gen_img_fn orig_gen_img = NULL;

static int pick_lum_bucket(const SkPreBlendView *pb) {
  int mid = (pb && pb->fG) ? pb->fG[128] : 128;
  int q1  = (pb && pb->fG) ? pb->fG[64]  : 64;
  int best = 4, best_err = 1000000;
  for (int b = 0; b < 9; b++) {
    int dm = mid - (int)ref_mid[b];
    int dq = q1  - (int)ref_q1[b];
    int err = dm * dm * 4 + dq * dq;
    if (err < best_err) { best_err = err; best = b; }
  }
  return best;
}

static void hook_generate_image_from_path(const SkMaskView *mask, const void *path,
                                          const SkPreBlendView *preBlend,
                                          int doBGR, int doVert, int a8LCD, int hairline) {
  SkPreBlendView custom;
  const SkPreBlendView *use_pb = preBlend;
  if (have_gray_override && mask && mask->fFormat == 1 && preBlend) {
    int b = pick_lum_bucket(preBlend);
    custom.fParent = preBlend->fParent;
    custom.fR = gray_luts[b];
    custom.fG = gray_luts[b];
    custom.fB = gray_luts[b];
    use_pb = &custom;
  }
  orig_gen_img(mask, path, use_pb, doBGR, doVert, a8LCD, hairline);
  if (stem_boost > 0.0 && mask && mask->fImage && (mask->fFormat == 1 || mask->fFormat == 4)) {
    int w = mask->fRight - mask->fLeft;
    int h = mask->fBottom - mask->fTop;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    if (h <= 3 && w <= 4) return;   // skip tiny punctuation
    int size_est = (mask->fTop < 0) ? -mask->fTop : h;
    if (size_est >= 15) return;
    int idx = (size_est <= 10) ? 5 : (15 - size_est);
    if (mask->fFormat == 1) {
      if (mask->fRowBytes < (uint32_t)w) return;
      const uint8_t *lut = darken_a8[idx];
      for (int y = 0; y < h; y++) {
        uint8_t *row = mask->fImage + (size_t)y * mask->fRowBytes;
        for (int x = 0; x < w; x++) row[x] = lut[row[x]];
      }
    } else if (mask->fFormat == 4) {
      if (mask->fRowBytes < (uint32_t)w * 2) return;
      const uint8_t *lr = darken_r5[idx];
      const uint8_t *lg = darken_g6[idx];
      for (int y = 0; y < h; y++) {
        uint16_t *row = (uint16_t *)(mask->fImage + (size_t)y * mask->fRowBytes);
        for (int x = 0; x < w; x++) {
          uint16_t v = row[x];
          if (!v || v == 0xffff) continue;
          row[x] = (uint16_t)(((uint16_t)lr[v >> 11] << 11) |
                              ((uint16_t)lg[(v >> 5) & 63] << 5) |
                              (uint16_t)lr[v & 31]);
        }
      }
    }
  }
}

// Decode only safe, position-independent x86-64 prologue instructions. Returns total
// instruction-aligned byte count >= 14, or 0 if any instruction is unrecognized/RIP-relative.
static size_t safe_prologue_len(const uint8_t *p) {
  size_t off = 0;
  while (off < 14 && off < 48) {
    uint8_t b = p[off];
    if (b == 0xf3 && p[off + 1] == 0x0f && p[off + 2] == 0x1e && p[off + 3] == 0xfa) {
      off += 4;   // endbr64
    } else if (b >= 0x50 && b <= 0x57) {
      off += 1;   // push r64
    } else if (b == 0x41 && p[off + 1] >= 0x50 && p[off + 1] <= 0x57) {
      off += 2;   // push r8..r15
    } else if (b == 0x48 && p[off + 1] == 0x89 && p[off + 2] == 0xe5) {
      off += 3;   // mov %rsp, %rbp
    } else if (b == 0x48 && p[off + 1] == 0x83 && p[off + 2] == 0xec) {
      off += 4;   // sub $imm8, %rsp
    } else if (b == 0x48 && p[off + 1] == 0x81 && p[off + 2] == 0xec) {
      off += 7;   // sub $imm32, %rsp
    } else if ((b == 0x48 || b == 0x4c || b == 0x44 || b == 0x49) && p[off + 1] == 0x89) {
      uint8_t modrm = p[off + 2];
      uint8_t mod = modrm >> 6, rm = modrm & 7;
      if (mod == 3) off += 3;
      else if (mod == 1 && rm == 5) off += 4;       // mov reg, disp8(%rbp)
      else if (mod == 2 && rm == 5) off += 7;       // mov reg, disp32(%rbp)
      else return 0;
    } else if (b == 0x89) {
      uint8_t modrm = p[off + 1];
      uint8_t mod = modrm >> 6, rm = modrm & 7;
      if (mod == 3) off += 2;
      else if (mod == 1 && rm == 5) off += 3;
      else if (mod == 2 && rm == 5) off += 6;
      else return 0;
    } else {
      return 0;
    }
  }
  return (off >= 14 && off <= 48) ? off : 0;
}

// Walk backwards from pc inside [exec_start, exec_end) to find the enclosing function's
// `push %rbp; mov %rsp, %rbp` preceded by `int3` padding (0xcc) and aligned to 16 bytes.
static uint8_t *find_enclosing_prologue(uintptr_t exec_start, uintptr_t pc) {
  uintptr_t lo = (pc > exec_start + 8192) ? pc - 8192 : exec_start;
  for (uintptr_t a = pc & ~(uintptr_t)15; a > lo; a -= 16) {
    const uint8_t *p = (const uint8_t *)a;
    if (p[-1] != 0xcc) continue;
    if (p[0] == 0x55 && p[1] == 0x48 && p[2] == 0x89 && p[3] == 0xe5)
      return (uint8_t *)a;
    if (p[0] == 0xf3 && p[1] == 0x0f && p[2] == 0x1e && p[3] == 0xfa &&
        p[4] == 0x55 && p[5] == 0x48 && p[6] == 0x89 && p[7] == 0xe5)
      return (uint8_t *)a;
  }
  return NULL;
}

static uintptr_t find_unique_call(uintptr_t start, uintptr_t end, uintptr_t target, int *count) {
  const uint8_t *b = (const uint8_t *)start;
  size_t len = end - start;
  uintptr_t hit = 0;
  int n = 0;
  for (size_t i = 0; i + 5 <= len; i++) {
    if (b[i] != 0xe8) continue;
    int32_t disp;
    memcpy(&disp, b + i + 1, 4);
    if ((uintptr_t)(start + i + 5 + (intptr_t)disp) == target) {
      hit = start + i;
      n++;
    }
  }
  *count = n;
  return hit;
}

static void install_gen_img_hook(uintptr_t exec_start, uintptr_t exec_end, uintptr_t lcd_table_addr) {
  if (orig_gen_img || exec_end <= exec_start + 16) return;
  const uint8_t *b = (const uint8_t *)exec_start;
  size_t len = exec_end - exec_start;
  uintptr_t lea_pc = 0;
  int lea_hits = 0;
  for (size_t i = 0; i + 7 <= len; i++) {
    uint8_t b0 = b[i];
    if ((b0 != 0x48 && b0 != 0x4c) || b[i + 1] != 0x8d || (b[i + 2] & 0xc7) != 0x05) continue;
    int32_t disp;
    memcpy(&disp, b + i + 3, 4);
    if ((uintptr_t)(exec_start + i + 7 + (intptr_t)disp) == lcd_table_addr) {
      lea_pc = exec_start + i;
      lea_hits++;
    }
  }
  if (lea_hits != 1) return;
  uint8_t *fn = find_enclosing_prologue(exec_start, lea_pc);
  if (!fn) return;
  // Distinguish non-inlined pack4xHToMask (exactly 1 direct caller: GenerateImageFromPath)
  // from inlined GenerateImageFromPath (>= 2 callers across SkScalerContext backends).
  int callers = 0;
  uintptr_t call_pc = find_unique_call(exec_start, exec_end, (uintptr_t)fn, &callers);
  if (callers == 1) {
    fn = find_enclosing_prologue(exec_start, call_pc);
    if (!fn) return;
    int parent_callers = 0;
    find_unique_call(exec_start, exec_end, (uintptr_t)fn, &parent_callers);
    if (parent_callers < 1) return;
  } else if (callers < 2) {
    return;
  }
  size_t plen = safe_prologue_len(fn);
  if (!plen) return;
  long pg = sysconf(_SC_PAGESIZE);
  if (pg <= 0) return;
  uint8_t *tramp = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (tramp == MAP_FAILED) return;
  memcpy(tramp, fn, plen);
  tramp[plen]     = 0xff;
  tramp[plen + 1] = 0x25;
  memset(tramp + plen + 2, 0, 4);
  uintptr_t ret_addr = (uintptr_t)fn + plen;
  memcpy(tramp + plen + 6, &ret_addr, 8);
  if (mprotect(tramp, (size_t)pg, PROT_READ | PROT_EXEC)) {
    munmap(tramp, (size_t)pg);
    return;
  }
  uintptr_t pa = (uintptr_t)fn & ~(uintptr_t)(pg - 1);
  uintptr_t pe = ((uintptr_t)fn + plen + (uintptr_t)pg - 1) & ~(uintptr_t)(pg - 1);
  if (mprotect((void *)pa, pe - pa, PROT_READ | PROT_WRITE)) {
    munmap(tramp, (size_t)pg);
    return;
  }
  orig_gen_img = (gen_img_fn)tramp;
  fn[0] = 0xff;
  fn[1] = 0x25;
  memset(fn + 2, 0, 4);
  uintptr_t hook_addr = (uintptr_t)&hook_generate_image_from_path;
  memcpy(fn + 6, &hook_addr, 8);
  for (size_t i = 14; i < plen; i++) fn[i] = 0x90;
  mprotect((void *)pa, pe - pa, PROT_READ | PROT_EXEC);
}
#endif

struct skia_scan {
  uint32_t *hit;
  int hits;
  uintptr_t exec_start;
  uintptr_t exec_end;
};

static int skia_object(const char *name) {
  if (!name || !*name) return 1;   // the main executable
  const char *b = strrchr(name, '/');
  b = b ? b + 1 : name;
  return !strncmp(b, "libcef.so", 9) || !strncmp(b, "libelectron", 11);
}

static int scan_object(struct dl_phdr_info *info, size_t size, void *data) {
  (void)size;
  struct skia_scan *s = data;
  if (!skia_object(info->dlpi_name)) return 0;
  uintptr_t ex_s = 0, ex_e = 0;
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
    if (ph->p_type == PT_LOAD && (ph->p_flags & PF_X) && ph->p_filesz > (ex_e - ex_s)) {
      ex_s = info->dlpi_addr + ph->p_vaddr;
      ex_e = ex_s + ph->p_filesz;
    }
  }
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD || ph->p_flags != PF_R || ph->p_filesz < sizeof LCD_STOCK) continue;
    uintptr_t start = (info->dlpi_addr + ph->p_vaddr + 3) & ~(uintptr_t)3;
    uintptr_t end = info->dlpi_addr + ph->p_vaddr + ph->p_filesz - sizeof LCD_STOCK;
    for (const uint32_t *w = (const uint32_t *)start; (uintptr_t)w <= end; w++) {
      if (w[0] == 3 && w[1] == 11 && w[2] == 28 && !memcmp(w, LCD_STOCK, sizeof LCD_STOCK)) {
        s->hit = (uint32_t *)w;
        s->hits++;
        s->exec_start = ex_s;
        s->exec_end = ex_e;
      }
    }
  }
  return 0;
}

static void patch_skia(void) {
  struct skia_scan s = {0, 0, 0, 0};
  dl_iterate_phdr(scan_object, &s);
  if (s.hits != 1) return;
#if defined(__x86_64__)
  if (have_gray_override || stem_boost > 0.0) {
    init_hook_tables();
    install_gen_img_hook(s.exec_start, s.exec_end, (uintptr_t)s.hit);
  }
#endif
  if (lcd_mode != LCD_STOCK_MODE) {
    const uint32_t *tbl = (lcd_mode == LCD_BOX_MODE) ? LCD_BOX :
                          (lcd_mode == LCD_FT_DEFAULT_MODE) ? LCD_FT_DEFAULT : LCD_CLEARTYPE;
    long pg = sysconf(_SC_PAGESIZE);
    if (pg <= 0) return;
    uintptr_t a = (uintptr_t)s.hit & ~(uintptr_t)(pg - 1);
    uintptr_t e = ((uintptr_t)s.hit + sizeof LCD_BOX + (uintptr_t)pg - 1) & ~(uintptr_t)(pg - 1);
    if (mprotect((void *)a, e - a, PROT_READ | PROT_WRITE)) return;
    memcpy(s.hit, tbl, sizeof LCD_BOX);
    mprotect((void *)a, e - a, PROT_READ);
  }
}

// The login session preloads this .so into every process (~/.config/uwsm/env and
// systemd --user, written by fontlab); launch scripts and AppImage runtimes pass it on.
// The first Chromium binary (its folder holds icudtl.dat) keeps the hook, sets
// FONTCONFIG_FILE if needed, and drops the .so from LD_PRELOAD, so zygote, GPU, renderers
// and anything the app opens (a terminal inside an editor, say) do not load it.
// With an in-memory Skia patch active (LCD_FILTER, GRAY_GAMMA/GRAY_CONTRAST, or STEM_DARKEN)
// it stays in LD_PRELOAD so each exec'd Chromium process (including the zygote) patches its own copy.
static int file_in_dir(const char *dir, const char *name) {
  char p[1024];
  snprintf(p, sizeof p, "%s/%s", dir, name);
  return access(p, F_OK) == 0;
}

// Executable names of browsers whose own process gets --text-contrast/--text-gamma (the
// browser UI: tabs, menus, omnibox). Electron and CEF apps draw everything in renderers,
// and some read unknown arguments as files to open, so their command line is left alone.
static const char *const BROWSER_EXES[] = {"chrome", "chromium", "brave", "vivaldi-bin", "msedge", 0};

__attribute__((constructor)) static void shim_init(void) {
  // Resolve all wrapped libc functions up front (single-threaded) so forked children never
  // call dlsym() between fork() and exec*().
  real_sendmsg = dlsym(RTLD_NEXT, "sendmsg");
  real_execve = dlsym(RTLD_NEXT, "execve");
  real_execv = dlsym(RTLD_NEXT, "execv");
  real_execvp = dlsym(RTLD_NEXT, "execvp");
  real_execvpe = dlsym(RTLD_NEXT, "execvpe");
  real_posix_spawn = dlsym(RTLD_NEXT, "posix_spawn");
  real_posix_spawnp = dlsym(RTLD_NEXT, "posix_spawnp");
  real_start = (start_fn)dlsym(RTLD_NEXT, "__libc_start_main");

  char exe[512];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n <= 0) return;
  exe[n] = 0;
  char *slash = strrchr(exe, '/');
  if (!slash) return;
  for (int i = 0; BROWSER_EXES[i]; i++)
    if (!strcmp(slash + 1, BROWSER_EXES[i])) is_browser = 1;
  *slash = 0;
  int chromium = file_in_dir(exe, "icudtl.dat") &&
                 (file_in_dir(exe, "resources.pak") || file_in_dir(exe, "v8_context_snapshot.bin"));
  if (!chromium) return;
  is_chromium = 1;
  load_conf();   // now, not after fork: fopen allocates, a forked child must not
  load_fontconfig();
  if (lcd_mode != LCD_STOCK_MODE || have_gray_override || stem_boost > 0.0) {
    patch_skia();
    return;
  }
  const char *lp = getenv("LD_PRELOAD");
  if (!lp) return;
  char keep[4096] = "", item[1024];
  const char *p = lp;
  while (*p) {
    size_t k = strcspn(p, ": ");
    if (k && k < sizeof item) {
      memcpy(item, p, k); item[k] = 0;
      if (!strstr(item, "fontlab-text-shim.so") && strlen(keep) + k + 2 < sizeof keep) {
        if (*keep) strcat(keep, ":");
        strcat(keep, item);
      }
    }
    p += k; if (*p) p++;
  }
  if (*keep) setenv("LD_PRELOAD", keep, 1); else unsetenv("LD_PRELOAD");
}

// ---- browser process: add the flags to its own command line ----
// Chromium reads its switches from main()'s argv, so the shim hands main() a longer one.
// ld.so runs shim_init() before the executable's _start calls this, so the config is loaded.
// Only the browser process itself (no --type=) of a BROWSER_EXES binary, and only once.
int __libc_start_main(main_fn main, int argc, char **argv, void (*init)(void), void (*fini)(void),
                      void (*rtld_fini)(void), void *stack_end) {
  if (!real_start) real_start = (start_fn)dlsym(RTLD_NEXT, "__libc_start_main");
  if (!real_start) _exit(127);
  if (!is_browser || !have_extra || !argv || argc < 1)
    return real_start(main, argc, argv, init, fini, rtld_fini, stack_end);
  int at = argc;   // before a "--", after which Chromium reads no switches
  for (int i = 1; i < argc; i++) {
    if (!strncmp(argv[i], "--type=", 7) || !strncmp(argv[i], "--text-contrast", 15))
      return real_start(main, argc, argv, init, fini, rtld_fini, stack_end);
    if (!strcmp(argv[i], "--") && at == argc) at = i;
  }
  char **out = malloc(sizeof *out * (size_t)(argc + 3));
  if (!out) return real_start(main, argc, argv, init, fini, rtld_fini, stack_end);
  int n = 0;
  for (int i = 0; i < at; i++) out[n++] = argv[i];
  out[n++] = extra[0];
  out[n++] = extra[1];
  for (int i = at; i < argc; i++) out[n++] = argv[i];
  out[n] = NULL;
  return real_start(main, n, out, init, fini, rtld_fini, stack_end);
}

static size_t pad4(size_t n) { return (n + 3) & ~(size_t)3; }

// Returns offset just past a pickle string at off, or 0 if malformed.
static size_t skip_str(const uint8_t *b, size_t len, size_t off, const char **s, int32_t *slen) {
  if (off + 4 > len) return 0;
  int32_t n; memcpy(&n, b + off, 4);
  if (n < 0 || off + 4 + pad4((size_t)n) > len) return 0;
  if (s) *s = (const char *)b + off + 4;
  if (slen) *slen = n;
  return off + 4 + pad4((size_t)n);
}

static size_t put_str(uint8_t *o, const char *s) {
  int32_t n = (int32_t)strlen(s);
  memcpy(o, &n, 4);
  memset(o + 4, 0, pad4((size_t)n));
  memcpy(o + 4, s, (size_t)n);
  return 4 + pad4((size_t)n);
}

ssize_t sendmsg(int fd, const struct msghdr *m, int flags) {
  if (!is_chromium || !have_extra || !m || m->msg_iovlen != 1 || m->msg_iov[0].iov_len < 32)
    return REAL(sendmsg)(fd, m, flags);
  const uint8_t *b = m->msg_iov[0].iov_base;
  size_t len = m->msg_iov[0].iov_len;
  uint32_t payload; memcpy(&payload, b, 4);
  if ((size_t)payload + 4 != len) return REAL(sendmsg)(fd, m, flags);
  const char *pt; int32_t ptlen;
  size_t off = skip_str(b, len, 8, &pt, &ptlen);  // after header + cmd
  if (!off || ptlen != 8 || memcmp(pt, "renderer", 8)) return REAL(sendmsg)(fd, m, flags);
  if (off + 4 > len) return REAL(sendmsg)(fd, m, flags);
  int32_t argc; memcpy(&argc, b + off, 4);
  if (argc < 1 || argc > 4096) return REAL(sendmsg)(fd, m, flags);
  size_t argc_off = off, p = off + 4;
  for (int32_t i = 0; i < argc; i++) {
    const char *s; int32_t n;
    p = skip_str(b, len, p, &s, &n);
    if (!p) return REAL(sendmsg)(fd, m, flags);
    if (n > 15 && !memcmp(s, "--text-contrast", 15)) return REAL(sendmsg)(fd, m, flags);
  }
  size_t add = 4 + pad4(strlen(extra[0])) + 4 + pad4(strlen(extra[1]));
  uint8_t *o = malloc(len + add);
  if (!o) return REAL(sendmsg)(fd, m, flags);
  memcpy(o, b, p);
  size_t q = p;
  q += put_str(o + q, extra[0]);
  q += put_str(o + q, extra[1]);
  memcpy(o + q, b + p, len - p);
  uint32_t np = payload + (uint32_t)add; memcpy(o, &np, 4);
  int32_t nargc = argc + 2; memcpy(o + argc_off, &nargc, 4);
  struct iovec iov = { o, len + add };
  struct msghdr mm = *m; mm.msg_iov = &iov; mm.msg_iovlen = 1;
  ssize_t r = REAL(sendmsg)(fd, &mm, flags);
  free(o);
  if (r == (ssize_t)(len + add)) return (ssize_t)len;
  return r < 0 ? r : -1;
}

// ---- no-zygote path: renderers exec'd straight from the browser process ----
// Runs in the forked child between fork and exec, so no allocation: argv is copied to the stack.

#define MAX_ARGS 1024

static int needs_flags(char *const argv[]) {
  if (!is_chromium || !have_extra || !argv) return 0;
  int renderer = 0;
  for (int i = 0; argv[i]; i++) {
    if (i >= MAX_ARGS - 3) return 0;
    if (!strcmp(argv[i], "--type=renderer")) renderer = 1;
    if (!strncmp(argv[i], "--text-contrast", 15)) return 0;
  }
  return renderer;
}

static void with_flags(char *const argv[], char *out[]) {
  int n = 0;
  for (; argv[n]; n++) out[n] = argv[n];
  out[n++] = extra[0];
  out[n++] = extra[1];
  out[n] = NULL;
}

// FONTCONFIG_FILE as set by load_fontconfig() is for this process only. Renderers get
// fonts from the browser process over IPC, so no child needs it, and children that are not
// Chromium (a shell in an editor, xdg-open, a helper) must keep the desktop fontconfig.
// Also runs between fork and exec: the copy lives on the stack. A value the user set
// themselves (fc_env empty) is passed on untouched.
#define MAX_ENV 2048

static char *const *child_env(char *const envp[], char *out[]) {
  if (!*fc_env || !envp) return envp;
  int n = 0, dropped = 0;
  for (int i = 0; envp[i]; i++) {
    if (!strcmp(envp[i], fc_env)) { dropped = 1; continue; }
    if (n >= MAX_ENV - 1) return envp;
    out[n++] = envp[i];
  }
  out[n] = NULL;
  return dropped ? out : envp;
}

static char *const *child_argv(char *const argv[], char *out[]) {
  if (!needs_flags(argv)) return argv;
  with_flags(argv, out);
  return out;
}

int execve(const char *path, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(execve)(path, child_argv(argv, a), child_env(envp, e));
}

int execv(const char *path, char *const argv[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  char *const *env = child_env(environ, e);
  if (env != environ) return REAL(execve)(path, child_argv(argv, a), env);
  return REAL(execv)(path, child_argv(argv, a));
}

int execvp(const char *file, char *const argv[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  char *const *env = child_env(environ, e);
  if (env != environ && REAL(execvpe)) return REAL(execvpe)(file, child_argv(argv, a), env);
  return REAL(execvp)(file, child_argv(argv, a));
}

int execvpe(const char *file, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(execvpe)(file, child_argv(argv, a), child_env(envp, e));
}

int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
                const posix_spawnattr_t *at, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(posix_spawn)(pid, path, fa, at, child_argv(argv, a), child_env(envp, e));
}

int posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa,
                 const posix_spawnattr_t *at, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(posix_spawnp)(pid, file, fa, at, child_argv(argv, a), child_env(envp, e));
}
