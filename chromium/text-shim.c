// LD_PRELOAD shim for Chromium-family apps (browsers, Electron, CEF, AppImages):
//  - adds --text-contrast/--text-gamma to a browser's own command line (browser UI, see
//    __libc_start_main) and injects them into renderers (Chromium does not forward these
//    Skia switches to renderers), via both the zygote fork socket and no-zygote exec*.
//  - sets FONTCONFIG_FILE to ~/.config/fontlab/chromium-fonts.conf (when present and not
//    already set), so CSS system-ui works even when an app is launched from a keybind, a
//    terminal or the app launcher. Only the Chromium process that loaded the shim reads it:
//    every exec*/posix_spawn from it drops the variable again, so a terminal, editor or
//    helper the app starts keeps the desktop's own fontconfig.
//  - with DARKEN=<amount>, hooks SkScalerContext::generateImageFromPath and widens each
//    glyph outline horizontally before Skia rasterizes it, the way FreeType's stem
//    darkening does (FT_Outline_EmboldenXY, size curve from af_loader_compute_darkening).
//    The shim then stays in LD_PRELOAD so every Chromium process patches its own Skia.
//  - with UI_DARKEN=<amount>, a browser's own process (tabs, address bar, menus; BROWSER_EXES
//    without --type=) widens outlines by that much more, on the lucidglyph curve. Web pages
//    and Electron apps are not affected.
// Safe to load session-wide via LD_PRELOAD: non-Chromium processes exit shim_init() after
// a single access() check and hit a one-branch fast path in every hooked call. All real_*
// symbols are resolved in shim_init() so forked children never call dlsym(). REAL() still
// resolves one on first use, because constructors of the program's own libraries run
// before shim_init() and may spawn or exec (fork() comes later, when all are set).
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

// Stem darkening: total x widening in pixels =
//   darken_amount * curve(STEM_PER_1000 * ppem) / 400 * ppem / 16.
// curve() is FreeType's darkening-parameters (4 points, x = stem width scaled to 1000 units
// at that ppem, y = darkening in 1/1000 em). Default: FreeType's own default.
static double darken_amount = 0.0;
static double darken_params[8] = {500, 400, 1000, 275, 1667, 275, 2333, 0};
// Extra darkening for the browser UI: ui_extra from the conf, ui_amount = ui_extra in a
// browser process (set in shim_init), else 0.
static double ui_extra = 0.0, ui_amount = 0.0;
static const double UI_PARAMS[8] = {500, 400, 1000, 400, 2500, 400, 4000, 0};   // lucidglyph
#define STEM_PER_1000 90.0   // Inter's vertical stems (180 of 2048 units); FreeType measures per font

static void load_conf(void) {
  have_extra = 0;
  darken_amount = 0.0;
  ui_extra = 0.0;
  char path[512], line[160], c[32] = "", g[32] = "", d[32] = "", u[32] = "";
  const char *own = getenv("FONTLAB_TEXT_CONF");
  const char *home = getenv("HOME");
  if (own && *own) snprintf(path, sizeof path, "%s", own);
  else if (home) snprintf(path, sizeof path, "%s/.config/fontlab/chromium-text.conf", home);
  else return;
  FILE *f = fopen(path, "r");
  if (!f) return;
  while (fgets(line, sizeof line, f)) {
    double q[8];
    sscanf(line, "CONTRAST=%31[0-9.]", c);
    sscanf(line, "GAMMA=%31[0-9.]", g);
    sscanf(line, "DARKEN=%31[0-9.]", d);
    sscanf(line, "UI_DARKEN=%31[0-9.]", u);
    if (sscanf(line, "DARKEN_PARAMS=%lf,%lf,%lf,%lf,%lf,%lf,%lf,%lf",
               q, q + 1, q + 2, q + 3, q + 4, q + 5, q + 6, q + 7) == 8 &&
        q[0] <= q[2] && q[2] <= q[4] && q[4] <= q[6])
      memcpy(darken_params, q, sizeof q);
  }
  fclose(f);
  if (*c && *g) {
    snprintf(extra[0], sizeof extra[0], "--text-contrast=%s", c);
    snprintf(extra[1], sizeof extra[1], "--text-gamma=%s", g);
    have_extra = 1;
  }
  if (*d) {
    double v = strtod(d, NULL);
    if (v > 0.0 && v <= 2.0) darken_amount = v;
  }
  if (*u) {
    double v = strtod(u, NULL);
    if (v > 0.0 && v <= 2.0) ui_extra = v;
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

// ---- Locating SkScalerContext::generateImageFromPath ----
// pack4xHToMask() in SkScalerContext.cpp is the only code that reads Skia's compiled-in
// LCD filter table (uint32[36]). The shim finds the table by content in the read-only
// segments of the main executable (Chromium, Electron) or libcef.so / libelectron*.so,
// then the one instruction that loads its address, then the function around it, and its
// single caller, generateImageFromPath. Any mismatch leaves Skia untouched.
static const uint32_t LCD_STOCK[36] = {
  3, 11, 28, 51, 64, 57, 36, 16, 5, 1, 0, 0,
  0, 2, 8, 22, 43, 61, 61, 43, 22, 8, 2, 0,
  0, 0, 1, 5, 16, 36, 57, 64, 51, 28, 11, 3};

#if defined(__x86_64__)
// The hook passes 7 integer arguments through, so it forwards both known signatures:
//   current Skia:  void SkScalerContext::generateImageFromPath(const SkGlyph&, void* image)
//   older Skia:    static GenerateImageFromPath(SkMaskBuilder&, const SkPath&, PreBlend&, 4 x bool)
// Only the first is darkened; the second is passed through unchanged.
typedef void (*gen_img_fn)(void *, void *, void *, long, long, long, long);
static gen_img_fn orig_gen_img = NULL;
static uintptr_t skia_lo, skia_hi;   // mapped range of the object holding Skia

// Layouts checked on Skia in Chromium 139 to 158 (x86-64):
//   SkScalerContext: vtable, then fRec: fTextSize at +12, fPost2x2[1][1] at +36.
//   SkGlyph: u16 width, u16 height, i16 top, i16 left, void* fImage at +8, PathData* at +16.
//   SkGlyph::PathData: SkPath at +8, whose first field is sk_sp<SkPathData>.
//   SkPathData: spans {ptr, count} for points +48, conics +64, verbs +80; float bounds[4]
//   at +96; header 128 bytes, then the points, then the verbs, stored inline.
#define SPD_HEADER 128
#define MAX_POINTS 8192

typedef struct { float x, y; } Pt;

static double sqrt_pos(double x) {   // no libm in the session-wide preload
  double r = x > 1.0 ? x : 1.0;
  for (int i = 0; i < 40; i++) r = 0.5 * (r + x / r);
  return r;
}

static double darken_curve(const double *p, double stem) {
  if (stem < p[0]) return p[1];
  for (int i = 0; i < 3; i++)
    if (stem < p[2 * i + 2]) {
      double x0 = p[2 * i], y0 = p[2 * i + 1], x1 = p[2 * i + 2], y1 = p[2 * i + 3];
      return x1 > x0 ? y0 + (stem - x0) * (y1 - y0) / (x1 - x0) : y1;
    }
  return p[7];
}

// FreeType FT_Outline_EmboldenXY for one closed contour, x only, y-up coordinates. Grows
// the outline by 2*xs: the left edge stays, the right edge moves by 2*xs.
static void embolden_x(Pt *p, int first, int last, double xs, int truetype) {
  double inx = 0, iny = 0, ax = 0, ay = 0, l_in = 0, l_anchor = 0;
  int i, j, k;
  for (i = last, j = first, k = -1; j != i && i != k; j = j < last ? j + 1 : first) {
    double ox, oy, l_out;
    if (j != k) {
      ox = (double)p[j].x - p[i].x;
      oy = (double)p[j].y - p[i].y;
      l_out = sqrt_pos(ox * ox + oy * oy);
      if (l_out < 1e-6) continue;
      ox /= l_out;
      oy /= l_out;
    } else {
      ox = ax; oy = ay; l_out = l_anchor;
    }
    if (l_in != 0) {
      if (k < 0) { k = i; ax = inx; ay = iny; l_anchor = l_in; }
      double d = inx * ox + iny * oy, sx = 0;
      if (d > -0.9375) {   // skip near-reversals, like FreeType
        d += 1.0;
        sx = iny + oy;
        double q = ox * iny - oy * inx;
        if (truetype) { sx = -sx; q = -q; }
        double l = l_in < l_out ? l_in : l_out;
        sx = (xs * q <= l * d) ? sx * xs / d : sx * l / q;
      }
      for (; i != j; i = i < last ? i + 1 : first) p[i].x += (float)(xs + sx);
    } else {
      i = j;
    }
    inx = ox; iny = oy; l_in = l_out;
  }
}

static int verb_points(uint8_t v) {   // SkPathVerb: Move, Line, Quad, Conic, Cubic, Close
  static const int n[6] = {1, 1, 2, 2, 3, 0};
  return v < 6 ? n[v] : -1;
}

// Calls fn(first, last) for each contour. Returns 0 on an unknown verb or a count mismatch.
#define FOR_CONTOURS(verbs, nv, np, BODY) do {                         \
  size_t pi_ = 0; int first = -1;                                      \
  for (size_t v_ = 0; v_ < (nv); v_++) {                               \
    int n_ = verb_points((verbs)[v_]);                                 \
    if (n_ < 0) return 0;                                              \
    if ((verbs)[v_] == 0) first = (int)pi_;                            \
    pi_ += (size_t)n_;                                                 \
    if (pi_ > (np)) return 0;                                          \
    if (first >= 0 && (v_ + 1 == (nv) || (verbs)[v_ + 1] == 0)) {      \
      int last = (int)pi_ - 1;                                         \
      BODY                                                             \
      first = -1;                                                      \
    }                                                                  \
  }                                                                    \
  if (pi_ != (np)) return 0;                                           \
} while (0)

// Widens the outline in pts by amount px, centred on the original, kept inside [lo, hi]
// (the mask Skia already sized from the original outline). Returns 0 if the path is not
// one it understands; pts may then be partly changed.
static int darken_points(Pt *pts, size_t np, const uint8_t *verbs, size_t nv,
                         double amount, float lo, float hi, float *mnx, float *mxx) {
  for (size_t i = 0; i < np; i++) pts[i].y = -pts[i].y;   // y-up, as in FreeType
  double area = 0;
  FOR_CONTOURS(verbs, nv, np, {
    for (int a = first, b = last; a <= last; b = a, a++)
      area += ((double)pts[a].y - pts[b].y) * ((double)pts[a].x + pts[b].x);
  });
  int truetype = area < 0;   // FT_Outline_Get_Orientation
  FOR_CONTOURS(verbs, nv, np, {
    int closed = last > first && pts[last].x == pts[first].x && pts[last].y == pts[first].y;
    if (closed) last--;
    if (last - first >= 2) embolden_x(pts, first, last, amount / 2, truetype);
    if (closed) pts[last + 1] = pts[first];
  });
  float a = 1e30f, b = -1e30f;
  for (size_t i = 0; i < np; i++) {
    pts[i].y = -pts[i].y;
    pts[i].x -= (float)(amount / 2);   // grow both sides by half, not just the right
    if (pts[i].x < a) a = pts[i].x;
    if (pts[i].x > b) b = pts[i].x;
  }
  float dx = 0;
  if (b - a >= hi - lo) dx = ((lo + hi) - (a + b)) / 2;   // wider than the mask: centre it
  else if (a < lo) dx = lo - a;
  else if (b > hi) dx = hi - b;
  if (dx != 0)
    for (size_t i = 0; i < np; i++) pts[i].x += dx;
  *mnx = a + dx;
  *mxx = b + dx;
  return 1;
}

static int readable_ptr(const void *p) {
  uintptr_t a = (uintptr_t)p;
  return a >= 4096 && !(a & 7) && a < ((uintptr_t)1 << 47);
}

// Builds a darkened copy of the glyph's SkPathData in buf and points pd_copy (a copy of
// the glyph's PathData) at it. The original path is never written: other threads may
// share it. Returns 0 when the glyph does not match the expected layout.
static int darkened_path(void *ctx, uint8_t *glyph, uint8_t *pd_copy,
                         uint8_t **buf_out) {
  if (!readable_ptr(ctx) || !readable_ptr(glyph)) return 0;
  uintptr_t vtbl = *(uintptr_t *)ctx;
  if (vtbl < skia_lo || vtbl >= skia_hi) return 0;   // not a C++ object: older signature
  if (*(uintptr_t *)(glyph + 8) < 4096) return 0;   // fImage: the mask being filled (A8: any alignment)
  const uint8_t *rec = (const uint8_t *)ctx + 8;
  float size, yy;
  memcpy(&size, rec + 4, 4);
  memcpy(&yy, rec + 28, 4);
  double ppem = (double)size * (yy < 0 ? -yy : yy);
  if (!(ppem > 1.0 && ppem < 512.0)) return 0;
  double stem = STEM_PER_1000 * ppem;
  double amount = (darken_amount * darken_curve(darken_params, stem) +
                   ui_amount * darken_curve(UI_PARAMS, stem)) / 400.0 * ppem / 16.0;
  if (amount < 0.005) return 0;
  uint8_t *pd = *(uint8_t **)(glyph + 16);
  if (!readable_ptr(pd)) return 0;
  uint8_t *sp = *(uint8_t **)(pd + 8);
  if (!readable_ptr(sp)) return 0;
  Pt *pts = *(Pt **)(sp + 48);
  size_t np = *(size_t *)(sp + 56), nc = *(size_t *)(sp + 72), nv = *(size_t *)(sp + 88);
  const uint8_t *verbs = *(const uint8_t **)(sp + 80);
  if ((uint8_t *)pts != sp + SPD_HEADER || verbs != (uint8_t *)(pts + np) || nc != 0 ||
      np < 3 || np > MAX_POINTS || nv < 2 || nv > MAX_POINTS) return 0;
  uint16_t w, h;
  int16_t top, left;
  memcpy(&w, glyph, 2); memcpy(&h, glyph + 2, 2);
  memcpy(&top, glyph + 4, 2); memcpy(&left, glyph + 6, 2);
  const float *bounds = (const float *)(sp + 96);
  if (!w || !h || bounds[0] < left - 2 || bounds[2] > left + w + 2 ||
      bounds[1] < top - 2 || bounds[3] > top + h + 2) return 0;

  size_t used = SPD_HEADER + np * sizeof(Pt) + nv;
  uint8_t *buf = malloc((used + 15) & ~(size_t)15);
  if (!buf) return 0;
  memcpy(buf, sp, used);
  intptr_t shift = buf - sp;
  for (int off = 48; off <= 80; off += 16) {   // spans that point inside the inline storage
    uint8_t *p = *(uint8_t **)(sp + off);
    if (p >= sp && p <= sp + used) *(uint8_t **)(buf + off) = p + shift;
  }
  for (int off = 8; off < 48; off += 8) {      // listener array: inline storage pointer
    uint8_t *p = *(uint8_t **)(sp + off);
    if (p >= sp && p < sp + SPD_HEADER) *(uint8_t **)(buf + off) = p + shift;
  }
  *(int32_t *)buf = 1 << 24;   // refcount nobody can drop to zero: Skia never frees it
  float mnx, mxx;
  if (!darken_points((Pt *)(buf + SPD_HEADER), np, buf + SPD_HEADER + np * sizeof(Pt), nv,
                     amount, (float)left, (float)(left + w), &mnx, &mxx)) {
    free(buf);
    return 0;
  }
  float *nb = (float *)(buf + 96);
  nb[0] = mnx;
  nb[2] = mxx;
  memcpy(pd_copy, pd, 32);
  *(uint8_t **)(pd_copy + 8) = buf;
  *buf_out = buf;
  return 1;
}

static void hook_generate_image_from_path(void *a0, void *a1, void *a2, long a3, long a4,
                                          long a5, long a6) {
  uint8_t pd_copy[32] __attribute__((aligned(16)));
  uint8_t *buf = NULL;
  if ((darken_amount > 0.0 || ui_amount > 0.0) && darkened_path(a0, a1, pd_copy, &buf)) {
    // The glyph is being filled in by this thread under its strike's lock; point it at
    // the copy for this call only.
    void **slot = (void **)((uint8_t *)a1 + 16);
    void *saved = *slot;
    *slot = pd_copy;
    orig_gen_img(a0, a1, a2, a3, a4, a5, a6);
    *slot = saved;
    if (*(int32_t *)buf == 1 << 24) free(buf);   // else Skia kept a reference: leak it
    return;
  }
  orig_gen_img(a0, a1, a2, a3, a4, a5, a6);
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
  // pack4xHToMask, when not inlined, has exactly one direct caller: GenerateImageFromPath.
  // Otherwise the lea already sits in it, and it has callers in several scaler backends.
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
  uintptr_t exec_start, exec_end;   // largest executable segment of that object
  uintptr_t lo, hi;                 // whole mapped image of that object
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
  uintptr_t ex_s = 0, ex_e = 0, lo = UINTPTR_MAX, hi = 0;
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD) continue;
    uintptr_t a = info->dlpi_addr + ph->p_vaddr;
    if (a < lo) lo = a;
    if (a + ph->p_memsz > hi) hi = a + ph->p_memsz;
    if ((ph->p_flags & PF_X) && ph->p_filesz > (ex_e - ex_s)) {
      ex_s = a;
      ex_e = a + ph->p_filesz;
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
        s->lo = lo;
        s->hi = hi;
      }
    }
  }
  return 0;
}

static void patch_skia(void) {
#if defined(__x86_64__)
  struct skia_scan s = {0};
  dl_iterate_phdr(scan_object, &s);
  if (s.hits != 1) return;
  skia_lo = s.lo;
  skia_hi = s.hi;
  install_gen_img_hook(s.exec_start, s.exec_end, (uintptr_t)s.hit);
#endif
}

// The login session preloads this .so into every process (~/.config/uwsm/env and
// systemd --user, written by fontlab); launch scripts and AppImage runtimes pass it on.
// The first Chromium binary (its folder holds icudtl.dat) keeps the hook, sets
// FONTCONFIG_FILE if needed, and drops the .so from LD_PRELOAD, so zygote, GPU, renderers
// and anything the app opens (a terminal inside an editor, say) do not load it.
// With DARKEN set it stays in LD_PRELOAD, so each exec'd Chromium process (the zygote
// too) hooks its own Skia; renderers forked from the zygote inherit the hook. UI_DARKEN
// alone hooks only the browser process and still drops the .so for its children.
static int file_in_dir(const char *dir, const char *name) {
  char p[1024];
  snprintf(p, sizeof p, "%s/%s", dir, name);
  return access(p, F_OK) == 0;
}

// Executable names of browsers whose own process gets --text-contrast/--text-gamma (the
// browser UI: tabs, menus, omnibox). Electron and CEF apps draw everything in renderers,
// and some read unknown arguments as files to open, so their command line is left alone.
static const char *const BROWSER_EXES[] = {"chrome", "chromium", "brave", "vivaldi-bin", "msedge", 0};

// glibc passes main()'s argc/argv/envp to constructors, preloaded libraries included.
__attribute__((constructor)) static void shim_init(int argc, char **argv, char **envp) {
  (void)envp;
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
  if (is_browser && ui_extra > 0.0 && argv) {   // the browser process: no --type=
    int child = 0;
    for (int i = 1; i < argc && argv[i]; i++)
      if (!strncmp(argv[i], "--type=", 7)) child = 1;
    if (!child) ui_amount = ui_extra;
  }
  if (darken_amount > 0.0 || ui_amount > 0.0) patch_skia();
  if (darken_amount > 0.0) return;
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
