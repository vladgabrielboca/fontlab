// LD_PRELOAD shim for Chromium-family apps (browsers, Electron, CEF, AppImages):
//  - adds --text-contrast/--text-gamma to a browser's own command line (browser UI, see
//    __libc_start_main) and injects them into renderers (Chromium does not forward these
//    Skia switches to renderers), via both the zygote fork socket and no-zygote exec*.
//  - sets FONTCONFIG_FILE to ~/.config/fontlab/chromium-fonts.conf (when present and not
//    already set), so CSS system-ui works even when an app is launched from a keybind, a
//    terminal or the app launcher. Only the Chromium process that loaded the shim reads it:
//    every exec*/posix_spawn from it drops the variable again, so a terminal, editor or
//    helper the app starts keeps the desktop's own fontconfig.
//  - with FREETYPE=1 (or DARKEN=<nonzero>), loads the system libfreetype.so.6 in Chromium
//    processes only and hooks SkFontationsScalerContext::generateMetrics and generateImage
//    so grayscale outline glyphs (local and @font-face web fonts, static and variable) are
//    hinted, stem-darkened, and rasterized by real FreeType (FT_Load_Glyph + FT_Render_Glyph).
//    The shim then stays in LD_PRELOAD so every Chromium process patches its own Skia.
//  - with UI_WEIGHT=500 (or UI_DARKEN=<nonzero>), a browser's own process (tabs, address bar,
//    menus; BROWSER_EXES without --type=) promotes Regular variable UI fonts (e.g. Adwaita
//    Sans) to Medium (wght=500) in FreeType, or uses strong_small darkening on static fonts.
//    Web pages and Electron apps are not affected.
// Safe to load session-wide via LD_PRELOAD: non-Chromium processes exit shim_init() after
// a single access() check (never dlopen'ing libfreetype) and hit a one-branch fast path in
// every hooked call. All real_* symbols are resolved in shim_init() so forked children never
// call dlsym(). REAL() still resolves one on first use, because constructors of the program's
// own libraries run before shim_init() and may spawn or exec (fork() comes later).
// Values: ~/.config/fontlab/chromium-text.conf, written by fontlab, or $FONTLAB_TEXT_CONF.
// Missing file = no change.
// Fork message (base::Pickle): u32 payload_size | i32 cmd | str process_type | i32 argc | argc x str | rest
// str = i32 len + bytes, padded to 4.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/socket.h>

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

// FreeType stem darkening configuration read from chromium-text.conf.
// darken_params defaults to FreeType's own autofitter curve; kept in sync with settings.py.
static int use_ft = 0;          // enable FreeType glyph rasterization in all Chromium processes
static int ft_darken = 0;       // enable autofitter + CFF stem darkening in FreeType
static int darken_params[8] = {500, 400, 1000, 275, 1667, 275, 2333, 0};
static int ui_weight_cfg = 0;   // requested browser UI weight (e.g. 475/500/550) from conf
static int ui_weight = 0;       // active in a browser process (no --type=), else 0
static char ui_var_font_path[512];  // optional variable companion font for static UI families
static const int UI_STRONG_PARAMS[8] = {500, 500, 1000, 500, 2500, 400, 4000, 0};

// Live runtime telemetry mapped MAP_SHARED in $XDG_RUNTIME_DIR/fontlab/status-<pid>.bin
// during shim_init() (before Chromium's seccomp sandbox starts). After mmap + close(fd),
// all updates are lock-free atomic memory ops (zero syscalls inside the sandbox).
// Renderers forked from a zygote inherit the zygote's MAP_SHARED page and aggregate into it.
#define SHIM_STATUS_MAGIC "FLST"
#define SHIM_STATUS_VERSION 1

typedef struct {
  char     magic[4];         // "FLST"
  uint32_t version;          // SHIM_STATUS_VERSION
  int32_t  pid;              // host PID that created this file
  uint8_t  hooked;           // 1 = SkFontationsScalerContext vtable hooked
  uint8_t  use_ft;           // 1 = FREETYPE=1 active
  uint8_t  ft_darken;        // 1 = stem darkening enabled
  uint8_t  nc_layout;        // 0 = enum v1, 1 = smallvec
  uint16_t ui_weight;        // 0 or active browser UI weight (475/500/550)
  uint16_t bref_off;         // detected fBridgeFontRef offset on ctx
  uint16_t ncoords_off;      // detected fBridgeNormalizedCoords offset on ctx
  uint16_t nc_base;          // detected Location base offset inside BridgeNormalizedCoords
  char     exe[32];          // basename of /proc/self/exe (e.g. "brave", "vesktop")
  char     role[16];         // "browser", "main", "zygote", "renderer", "gpu", "utility", ...
  uint64_t ft_glyphs;        // A8 outline glyphs rasterized by FreeType
  uint64_t skia_fallback;    // A8 outline glyphs that fell back to Skia/Fontations
  uint64_t ui_var_glyphs;    // browser UI glyphs lifted via UI_WEIGHT
  uint64_t passthrough;      // non-A8/COLR/bitmap/stroked glyphs intentionally passed through
} ShimStatus;

static void copy_field(char *dst, size_t cap, const char *src) {
  size_t n = strlen(src);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = 0;
}

static ShimStatus *shim_status = NULL;

static int is_helper_exe(const char *base) {
  if (!base || !*base) return 0;
  size_t len = strlen(base);
  if (len >= 17 && !strcmp(base + len - 17, "_crashpad_handler")) return 1;
  return !strcmp(base, "nacl_helper") || !strcmp(base, "nacl_helper_bootstrap");
}

static void init_status(const char *exe_base, int argc, char **argv) {
  if (!exe_base || is_helper_exe(exe_base)) return;
  char dir[512];
  const char *override = getenv("FONTLAB_STATUS_DIR");
  if (override && override[0] == '/') {
    int n = snprintf(dir, sizeof dir, "%s", override);
    if (n <= 0 || (size_t)n >= sizeof dir) return;
  } else {
    if (getenv("FONTLAB_TEXT_CONF")) return;   // isolated test/preview run
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || xdg[0] != '/') return;
    int n = snprintf(dir, sizeof dir, "%s/fontlab", xdg);
    if (n <= 0 || (size_t)n >= sizeof dir) return;
  }
  if (mkdir(dir, 0700) != 0 && errno != EEXIST) return;
  char path[560];
  pid_t pid = getpid();
  int n = (pid == 1)
      ? snprintf(path, sizeof path, "%s/status-%s-zygote.bin", dir, exe_base)
      : snprintf(path, sizeof path, "%s/status-%d.bin", dir, (int)pid);
  if (n <= 0 || (size_t)n >= sizeof path) return;
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return;
  if (ftruncate(fd, (off_t)sizeof(ShimStatus)) != 0) {
    close(fd);
    return;
  }
  void *p = mmap(NULL, sizeof(ShimStatus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) return;
  ShimStatus *st = (ShimStatus *)p;
  memset(st, 0, sizeof *st);
  memcpy(st->magic, SHIM_STATUS_MAGIC, 4);
  st->version = SHIM_STATUS_VERSION;
  st->pid = (int32_t)pid;
  st->use_ft = (uint8_t)(use_ft ? 1 : 0);
  st->ft_darken = (uint8_t)(ft_darken ? 1 : 0);
  st->ui_weight = (uint16_t)ui_weight;
  copy_field(st->exe, sizeof st->exe, exe_base ? exe_base : "");
  const char *role = is_browser ? "browser" : "main";
  if (argv) {
    for (int i = 1; i < argc && argv[i]; i++) {
      if (!strncmp(argv[i], "--type=", 7)) {
        const char *v = argv[i] + 7;
        role = !strcmp(v, "gpu-process") ? "gpu" : v;
        break;
      }
    }
  }
  copy_field(st->role, sizeof st->role, role);
  shim_status = st;
}

static int config_path(char *out, size_t cap, const char *rel) {
  const char *xdg = getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0] == '/')
    return snprintf(out, cap, "%s/fontlab/%s", xdg, rel);
  const char *home = getenv("HOME");
  if (home && *home)
    return snprintf(out, cap, "%s/.config/fontlab/%s", home, rel);
  return -1;
}

static int parse_nonneg_double(const char *s, double *out) {
  if (!s || !*s || (*s < '0' || *s > '9')) return 0;
  char *end = NULL;
  double v = strtod(s, &end);
  if (!end || end == s || (*end != '\0' && *end != '\r' && *end != '\n')) return 0;
  if (!(v >= 0.0 && v <= 10.0)) return 0;
  *out = v;
  return 1;
}

static void load_conf(void) {
  have_extra = 0;
  use_ft = 0;
  ft_darken = 0;
  ui_weight_cfg = 0;
  ui_var_font_path[0] = 0;
  char path[512], line[640], c[32] = "", g[32] = "", d[32] = "", u[32] = "", ft[32] = "", uw[32] = "";
  const char *own = getenv("FONTLAB_TEXT_CONF");
  if (own && *own) snprintf(path, sizeof path, "%s", own);
  else {
    int n = config_path(path, sizeof path, "chromium-text.conf");
    if (n <= 0 || (size_t)n >= sizeof path) return;
  }
  FILE *f = fopen(path, "r");
  if (!f) return;
  double dv;
  while (fgets(line, sizeof line, f)) {
    size_t k = strcspn(line, "\r\n");
    line[k] = 0;
    int q[8];
    if (!strncmp(line, "CONTRAST=", 9)) {
      if (parse_nonneg_double(line + 9, &dv)) copy_field(c, sizeof c, line + 9);
      else c[0] = 0;
    } else if (!strncmp(line, "GAMMA=", 6)) {
      if (parse_nonneg_double(line + 6, &dv)) copy_field(g, sizeof g, line + 6);
      else g[0] = 0;
    } else if (!strncmp(line, "FREETYPE=", 9)) {
      copy_field(ft, sizeof ft, line + 9);
    } else if (!strncmp(line, "DARKEN=", 7)) {
      copy_field(d, sizeof d, line + 7);
    } else if (!strncmp(line, "UI_DARKEN=", 10)) {
      copy_field(u, sizeof u, line + 10);
    } else if (!strncmp(line, "UI_WEIGHT=", 10)) {
      copy_field(uw, sizeof uw, line + 10);
    } else if (!strncmp(line, "UI_VAR_FONT=", 12)) {
      const char *v = line + 12;
      size_t vlen = strlen(v);
      if (vlen > 0 && vlen < sizeof ui_var_font_path) {
        memcpy(ui_var_font_path, v, vlen + 1);
      }
    } else if (!strncmp(line, "DARKEN_PARAMS=", 14)) {
      char extra_ch = 0;
      if (sscanf(line + 14, "%d,%d,%d,%d,%d,%d,%d,%d%c",
                 q, q + 1, q + 2, q + 3, q + 4, q + 5, q + 6, q + 7, &extra_ch) == 8 &&
          q[0] >= 0 && q[0] <= q[2] && q[2] <= q[4] && q[4] <= q[6] &&
          q[1] >= 0 && q[1] <= 500 && q[3] >= 0 && q[3] <= 500 &&
          q[5] >= 0 && q[5] <= 500 && q[7] >= 0 && q[7] <= 500) {
        memcpy(darken_params, q, sizeof q);
        ft_darken = 1;
      }
    }
  }
  fclose(f);
  if (*c && *g) {
    snprintf(extra[0], sizeof extra[0], "--text-contrast=%s", c);
    snprintf(extra[1], sizeof extra[1], "--text-gamma=%s", g);
    have_extra = 1;
  }
  if (*ft && atoi(ft) > 0) use_ft = 1;
  if (*d && parse_nonneg_double(d, &dv) && dv > 0.0) {
    use_ft = 1;
    ft_darken = 1;
  }
  if (*uw) {
    int w = atoi(uw);
    if (w > 400 && w <= 900) ui_weight_cfg = w;
  } else if (*u && parse_nonneg_double(u, &dv) && dv > 0.0) {
    ui_weight_cfg = 500;
  }
}

static void load_fontconfig(void) {
  const char *existing = getenv("FONTCONFIG_FILE");
  if (existing) {
    if (getenv("FONTLAB_SHIM_DEBUG")) {
      fprintf(stderr, "[fontlab-shim] FONTCONFIG_FILE already set (%s); skipping chromium-fonts.conf\n", existing);
    }
    return;
  }
  char path[512];
  int n = config_path(path, sizeof path, "chromium-fonts.conf");
  if (n > 0 && (size_t)n < sizeof path && access(path, R_OK) == 0 &&
      setenv("FONTCONFIG_FILE", path, 0) == 0) {
    snprintf(fc_env, sizeof fc_env, "FONTCONFIG_FILE=%s", path);
  }
}

// ---- FreeType 2 minimal ABI (no compile-time freetype2 headers or -lfreetype needed) ----
// All offsets verified against libfreetype.so.6 (x86-64 SysV ABI, binary-stable since FT 2.0).
#if defined(__x86_64__)
typedef int FT_Error;
typedef unsigned int FT_UInt;
typedef int FT_Int;
typedef int32_t FT_Int32;
typedef long FT_Long;
typedef unsigned long FT_ULong;
typedef long FT_Pos;
typedef long FT_Fixed;
typedef long FT_F26Dot6;
typedef unsigned char FT_Byte;
typedef unsigned char FT_Bool;
typedef void *FT_Library;
typedef uint8_t *FT_Face;
typedef uint8_t *FT_GlyphSlot;

typedef struct { FT_Pos x, y; } FT_Vector;
typedef struct { FT_Fixed xx, xy, yx, yy; } FT_Matrix;

// Offsets inside FT_FaceRec, FT_GlyphSlotRec, FT_Bitmap, FT_MM_Var, FT_Var_Axis (x86-64):
#define FT_FACE_FLAGS_OFF       16
#define FT_FACE_STYLE_FLAGS_OFF 24
#define FT_FACE_NUM_GLYPHS_OFF  32
#define FT_FACE_FAMILY_OFF      40
#define FT_FACE_GLYPH_OFF       152
#define FT_SLOT_ADVANCE_OFF     128
#define FT_SLOT_FORMAT_OFF      144
#define FT_SLOT_BITMAP_OFF      152
#define FT_SLOT_BM_LEFT_OFF     192
#define FT_SLOT_BM_TOP_OFF      196
#define FT_SLOT_OUTLINE_OFF     200
#define FT_BM_ROWS_OFF          0
#define FT_BM_WIDTH_OFF         4
#define FT_BM_PITCH_OFF         8
#define FT_BM_BUFFER_OFF        16
#define FT_BM_PIXEL_MODE_OFF    26
#define FT_MM_NUM_AXIS_OFF      0
#define FT_MM_AXIS_PTR_OFF      16
#define FT_AXIS_SIZE            48
#define FT_AXIS_MIN_OFF         8
#define FT_AXIS_DEF_OFF         16
#define FT_AXIS_MAX_OFF         24
#define FT_AXIS_TAG_OFF         32
#define FT_SFNT_OS2             2
#define FT_OS2_WEIGHT_OFF       4

#define FT_GLYPH_FORMAT_OUTLINE 0x6f75746cu
#define FT_FACE_FLAG_MM         0x100L
#define FT_STYLE_FLAG_ITALIC    0x1L
#define FT_STYLE_FLAG_BOLD      0x2L
#define FT_LOAD_DEFAULT         0x0
#define FT_LOAD_NO_HINTING      0x2
#define FT_LOAD_NO_BITMAP       0x8
#define FT_LOAD_FORCE_AUTOHINT  0x20
#define FT_LOAD_IGNORE_GLOBAL   0x200
#define FT_LOAD_TARGET_LIGHT    (1 << 16)
#define FT_RENDER_MODE_NORMAL   0
#define FT_PIXEL_MODE_GRAY      2
#define FT_TAG_WGHT             0x77676874UL

static FT_Error (*pFT_Init_FreeType)(FT_Library *);
static FT_Error (*pFT_New_Memory_Face)(FT_Library, const FT_Byte *, FT_Long, FT_Long, FT_Face *);
static FT_Error (*pFT_Done_Face)(FT_Face);
static FT_Error (*pFT_Set_Char_Size)(FT_Face, FT_F26Dot6, FT_F26Dot6, FT_UInt, FT_UInt);
static void     (*pFT_Set_Transform)(FT_Face, FT_Matrix *, FT_Vector *);
static FT_Error (*pFT_Load_Glyph)(FT_Face, FT_UInt, FT_Int32);
static FT_Error (*pFT_Render_Glyph)(FT_GlyphSlot, int);
static FT_Error (*pFT_Property_Set)(FT_Library, const char *, const char *, const void *);
static FT_Error (*pFT_Outline_Embolden)(void *, FT_Pos);
static FT_Error (*pFT_Outline_EmboldenXY)(void *, FT_Pos, FT_Pos);
static void *   (*pFT_Get_Sfnt_Table)(FT_Face, int);
static FT_Error (*pFT_Set_Var_Blend_Coords)(FT_Face, FT_UInt, FT_Fixed *);
static FT_Error (*pFT_Get_MM_Var)(FT_Face, void **);
static FT_Error (*pFT_Done_MM_Var)(FT_Library, void *);
static FT_UInt  (*pFT_Get_Char_Index)(FT_Face, FT_ULong);
static FT_ULong (*pFT_Get_Next_Char)(FT_Face, FT_ULong, FT_UInt *);

static int ft_ready = 0;
static int shim_debug = 0;
static pthread_mutex_t ft_lock = PTHREAD_MUTEX_INITIALIZER;
static FT_Library ft_lib = NULL;
static FT_Library ft_lib_ui = NULL;     // strong_small library for static browser UI fallback faces
static FT_Library ft_lib_nodark = NULL; // no-darkening library for weight-lifted variable UI faces
static const uint8_t *ui_var_data = NULL;
static size_t ui_var_len = 0;
static FT_Long ui_var_num_glyphs = 0;
static char ui_var_family[64] = "";
static const FT_ULong UI_VAR_PROBES[] = {'A', 'a', '0', 'g', '@', 0x2014, 0x2192};
#define UI_VAR_NPROBES (sizeof(UI_VAR_PROBES) / sizeof(UI_VAR_PROBES[0]))
static FT_UInt ui_var_probe_gids[UI_VAR_NPROBES];
static int ui_var_have_probes = 0;

#define MAX_VAR_AXES 64
#define FACE_CACHE_N 256

typedef struct {
  FT_Face face;
  int cur_ncoords;        // last coords applied via FT_Set_Var_Blend_Coordinates
  int16_t cur_coords[MAX_VAR_AXES];
} VarFace;

typedef struct {
  const uint8_t *data;
  size_t len;
  uint32_t ttc;
  uint64_t hash;
  FT_Library lib;         // FT_Library owning primary.face (for FT_Done_MM_Var)
  VarFace primary;
  VarFace nodark;         // optional un-darkened copy for lifted native variable UI faces
  uint64_t lru;
  int has_mm;
  int is_icon;            // icon font family: skip autofitter darkening
  int ui_static_embolden; // static Regular browser UI face without a variable companion
  int naxis;              // number of variation axes on this face (0 if unknown / > MAX_VAR_AXES)
  int wght_idx;           // index of 'wght' axis in FT_MM_Var, or -1
  int16_t wght_ui_coord;  // normalized F2Dot14 coord for ui_weight on this face
} FaceEntry;

static FaceEntry face_cache[FACE_CACHE_N];
static uint64_t face_lru_tick = 0;

// 1-slot cache bridging generateMetrics -> generateImage (called back-to-back for the
// same glyph by SkScalerContext), avoiding a second FT_Load_Glyph + FT_Render_Glyph.
static struct {
  const void *ctx;
  const uint8_t *fdata;
  size_t flen;
  uint32_t ttc;
  uint32_t packed;
  uint16_t w, h;
  uint8_t *buf;
  size_t cap;
  int ui_lifted;
  int valid;
} last_glyph;

static int readable_ptr(const void *p) {
  uintptr_t a = (uintptr_t)p;
  return a >= 0x10000 && !(a & 7) && a < ((uintptr_t)1 << 47);
}

static int is_font_magic(const uint8_t *p) {
  return (p[0] == 0 && p[1] == 1 && p[2] == 0 && p[3] == 0) ||
         !memcmp(p, "OTTO", 4) || !memcmp(p, "ttcf", 4) || !memcmp(p, "true", 4);
}

static uint64_t font_fingerprint(const uint8_t *data, size_t len) {
  uint64_t h = 14695981039346656037ULL ^ (uint64_t)len;
  size_t head = len < 64 ? len : 64;
  for (size_t i = 0; i < head; i++) h = (h ^ data[i]) * 1099511628211ULL;
  if (len > 64) {
    for (size_t i = len - 64; i < len; i++) h = (h ^ data[i]) * 1099511628211ULL;
  }
  return h;
}

static int configure_ft_library(FT_Library lib, int want_dark, const int *params) {
  if (!lib) return 0;
  if (!pFT_Property_Set) return !want_dark;
  FT_Bool no_dark = want_dark ? 0 : 1;
  FT_Error err = pFT_Property_Set(lib, "autofitter", "no-stem-darkening", &no_dark);
  pFT_Property_Set(lib, "cff",        "no-stem-darkening", &no_dark);
  pFT_Property_Set(lib, "type1",      "no-stem-darkening", &no_dark);
  pFT_Property_Set(lib, "t1cid",      "no-stem-darkening", &no_dark);
  if (err != 0 && want_dark) return 0;
  if (want_dark && params) {
    err = pFT_Property_Set(lib, "autofitter", "darkening-parameters", params);
    pFT_Property_Set(lib, "cff",        "darkening-parameters", params);
    pFT_Property_Set(lib, "type1",      "darkening-parameters", params);
    pFT_Property_Set(lib, "t1cid",      "darkening-parameters", params);
    if (err != 0) return 0;
  }
  return 1;
}

static int is_icon_family(const char *fam) {
  if (!fam || !*fam) return 0;
  return strstr(fam, "Font Awesome") != NULL ||
         strstr(fam, "codicon") != NULL ||
         strstr(fam, "Symbols Nerd Font") != NULL ||
         strstr(fam, "Material Symbols") != NULL ||
         strstr(fam, "Material Icons") != NULL ||
         strstr(fam, "Google Symbols") != NULL ||
         strstr(fam, "Fluent Icons") != NULL ||
         strstr(fam, "Bootstrap Icons") != NULL ||
         strstr(fam, "RemixIcon") != NULL ||
         strstr(fam, "Phosphor") != NULL ||
         strstr(fam, "lucide") != NULL ||
         strstr(fam, "icomoon") != NULL;
}

static int is_icon_face(FT_Face face, const char *fam) {
  if (is_icon_family(fam)) return 1;
  if (face && pFT_Get_Next_Char) {
    // Pure PUA icon fonts have no characters between U+0021 and U+DFFF; their first
    // non-space codepoint lies in the Private Use Area (U+E000..U+F8FF). This avoids
    // misclassifying unicode-range @font-face subsets like latin-ext (U+00A0..U+024F).
    FT_UInt g = 0;
    FT_ULong ch = pFT_Get_Next_Char(face, 0x20, &g);
    if (g != 0 && ch >= 0xE000UL && ch <= 0xF8FFUL) return 1;
  }
  return 0;
}

static void load_ui_var_font(void) {
  if (ui_weight <= 0 || !ui_var_font_path[0] || !ft_lib) return;
  int fd = open(ui_var_font_path, O_RDONLY);
  if (fd < 0) return;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 128 || st.st_size > 32 * 1024 * 1024) {
    close(fd);
    return;
  }
  size_t len = (size_t)st.st_size;
  void *buf = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (buf == MAP_FAILED) return;
  if (!is_font_magic((const uint8_t *)buf)) {
    munmap(buf, len);
    return;
  }
  FT_Face probe = NULL;
  if (pFT_New_Memory_Face(ft_lib, (const FT_Byte *)buf, (FT_Long)len, 0, &probe) != 0 || !probe) {
    munmap(buf, len);
    return;
  }
  FT_Long fflags = 0, ng = 0;
  const char *fam = NULL;
  memcpy(&fflags, probe + FT_FACE_FLAGS_OFF, sizeof fflags);
  memcpy(&ng,     probe + FT_FACE_NUM_GLYPHS_OFF, sizeof ng);
  memcpy(&fam,    probe + FT_FACE_FAMILY_OFF, sizeof fam);
  int ok = (fflags & FT_FACE_FLAG_MM) && ng > 0 && fam && *fam;
  if (ok) {
    size_t flen = strlen(fam);
    if (flen > 9 && !strcmp(fam + flen - 9, " Variable")) flen -= 9;
    if (flen > 0 && flen < sizeof ui_var_family) {
      memcpy(ui_var_family, fam, flen);
      ui_var_family[flen] = 0;
      ui_var_data = (const uint8_t *)buf;
      ui_var_len = len;
      ui_var_num_glyphs = ng;
      ui_var_have_probes = 0;
      if (pFT_Get_Char_Index) {
        for (size_t i = 0; i < UI_VAR_NPROBES; i++)
          ui_var_probe_gids[i] = pFT_Get_Char_Index(probe, UI_VAR_PROBES[i]);
        ui_var_have_probes = 1;
      }
      if (shim_debug) {
        fprintf(stderr, "[fontlab-shim] loaded UI_VAR_FONT family=%s glyphs=%ld\n",
                ui_var_family, (long)ui_var_num_glyphs);
      }
    } else {
      ok = 0;
    }
  }
  pFT_Done_Face(probe);
  if (!ok) munmap(buf, len);
}

static void init_freetype(void) {
  if (ft_ready) return;
  void *h = dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_LOCAL);
  if (!h) return;
  pFT_Init_FreeType        = dlsym(h, "FT_Init_FreeType");
  pFT_New_Memory_Face      = dlsym(h, "FT_New_Memory_Face");
  pFT_Done_Face            = dlsym(h, "FT_Done_Face");
  pFT_Set_Char_Size        = dlsym(h, "FT_Set_Char_Size");
  pFT_Set_Transform        = dlsym(h, "FT_Set_Transform");
  pFT_Load_Glyph           = dlsym(h, "FT_Load_Glyph");
  pFT_Render_Glyph         = dlsym(h, "FT_Render_Glyph");
  pFT_Property_Set         = dlsym(h, "FT_Property_Set");
  pFT_Outline_Embolden     = dlsym(h, "FT_Outline_Embolden");
  pFT_Outline_EmboldenXY   = dlsym(h, "FT_Outline_EmboldenXY");
  pFT_Get_Sfnt_Table       = dlsym(h, "FT_Get_Sfnt_Table");
  pFT_Set_Var_Blend_Coords = dlsym(h, "FT_Set_Var_Blend_Coordinates");
  pFT_Get_MM_Var           = dlsym(h, "FT_Get_MM_Var");
  pFT_Done_MM_Var          = dlsym(h, "FT_Done_MM_Var");
  pFT_Get_Char_Index       = dlsym(h, "FT_Get_Char_Index");
  pFT_Get_Next_Char        = dlsym(h, "FT_Get_Next_Char");
  if (!pFT_Init_FreeType || !pFT_New_Memory_Face || !pFT_Done_Face ||
      !pFT_Set_Char_Size || !pFT_Set_Transform || !pFT_Load_Glyph ||
      !pFT_Render_Glyph) return;
  // FT_Init_FreeType parses FREETYPE_PROPERTIES from the environment (so properties like
  // truetype:interpreter-version=35 are inherited automatically).
  if (pFT_Init_FreeType(&ft_lib) != 0 || !ft_lib) return;
  // ft_lib strictly follows chromium_darkening (ft_darken / darken_params).
  if (!configure_ft_library(ft_lib, ft_darken, darken_params)) {
    if (shim_debug)
      fprintf(stderr, "[fontlab-shim] skip pid=%d: FT_Property_Set failed for autofitter darkening\n", (int)getpid());
    return;
  }
  if (ui_weight > 0) {
    // Dedicated strong_small library for static Regular browser UI fallback faces only.
    if (pFT_Init_FreeType(&ft_lib_ui) == 0 && ft_lib_ui) {
      if (!configure_ft_library(ft_lib_ui, 1, UI_STRONG_PARAMS)) ft_lib_ui = NULL;
    }
    // Dedicated un-darkened library for weight-lifted variable UI faces so autofitter
    // stem darkening is never stacked on top of the optical wght lift. (When ft_darken
    // is 0, ft_lib already has no-stem-darkening=1.)
    if (ft_darken && pFT_Init_FreeType(&ft_lib_nodark) == 0 && ft_lib_nodark) {
      if (!configure_ft_library(ft_lib_nodark, 0, NULL)) ft_lib_nodark = NULL;
    }
  }
  load_ui_var_font();
  ft_ready = 1;
}

static void inspect_face_mm_locked(FaceEntry *e) {
  e->has_mm = 0;
  e->naxis = 0;
  e->wght_idx = -1;
  e->wght_ui_coord = 0;
  FT_Long flags;
  memcpy(&flags, e->primary.face + FT_FACE_FLAGS_OFF, sizeof flags);
  if (!(flags & FT_FACE_FLAG_MM)) return;
  e->has_mm = 1;
  if (!pFT_Get_MM_Var || !pFT_Done_MM_Var) return;
  void *mm = NULL;
  if (pFT_Get_MM_Var(e->primary.face, &mm) != 0 || !mm) return;
  FT_UInt naxis;
  uint8_t *axes;
  memcpy(&naxis, (uint8_t *)mm + FT_MM_NUM_AXIS_OFF, sizeof naxis);
  memcpy(&axes,  (uint8_t *)mm + FT_MM_AXIS_PTR_OFF, sizeof axes);
  if (naxis > 0) e->naxis = (int)naxis;
  if (ui_weight && naxis > 0 && naxis <= MAX_VAR_AXES && axes) {
    for (FT_UInt i = 0; i < naxis; i++) {
      const uint8_t *ax = axes + (size_t)i * FT_AXIS_SIZE;
      FT_ULong tag;
      FT_Fixed amin, adef, amax;
      memcpy(&tag,  ax + FT_AXIS_TAG_OFF, sizeof tag);
      memcpy(&amin, ax + FT_AXIS_MIN_OFF, sizeof amin);
      memcpy(&adef, ax + FT_AXIS_DEF_OFF, sizeof adef);
      memcpy(&amax, ax + FT_AXIS_MAX_OFF, sizeof amax);
      if (tag == FT_TAG_WGHT) {
        FT_Fixed target = (FT_Fixed)ui_weight << 16;
        if (target > amax) target = amax;
        if (target < amin) target = amin;
        double norm = 0.0;
        if (target > adef && amax > adef)
          norm = (double)(target - adef) / (double)(amax - adef);
        else if (target < adef && adef > amin)
          norm = -(double)(adef - target) / (double)(adef - amin);
        int c = (int)(norm * 16384.0 + (norm >= 0 ? 0.5 : -0.5));
        if (c > 16384) c = 16384;
        if (c < -16384) c = -16384;
        e->wght_idx = (int)i;
        e->wght_ui_coord = (int16_t)c;
        break;
      }
    }
  }
  pFT_Done_MM_Var(e->lib, mm);
}

static FaceEntry *get_face_locked(const uint8_t *data, size_t len, uint32_t ttc) {
  uint64_t hash = font_fingerprint(data, len);
  int free_idx = -1, oldest_idx = 0;
  uint64_t oldest_lru = UINT64_MAX;
  for (int i = 0; i < FACE_CACHE_N; i++) {
    FaceEntry *e = &face_cache[i];
    if (e->primary.face && e->data == data && e->len == len && e->ttc == ttc && e->hash == hash) {
      e->lru = ++face_lru_tick;
      return e;
    }
    if (!e->primary.face && free_idx < 0) free_idx = i;
    if (e->primary.face && e->lru < oldest_lru) {
      oldest_lru = e->lru;
      oldest_idx = i;
    }
  }
  int slot = free_idx >= 0 ? free_idx : oldest_idx;
  FaceEntry *e = &face_cache[slot];
  if (e->primary.face) {
    // FT_New_Memory_Face uses a memory stream with close=NULL, so FT_Done_Face never
    // reads stream->base even if the original SkData was already unmapped.
    pFT_Done_Face(e->primary.face);
    if (e->nodark.face) pFT_Done_Face(e->nodark.face);
    memset(e, 0, sizeof *e);
  }
  FT_Library flib = ft_lib;
  FT_Face f = NULL;
  if (pFT_New_Memory_Face(flib, data, (FT_Long)len, (FT_Long)ttc, &f) != 0 || !f)
    return NULL;
  int static_embolden = 0, swapped = 0;
  const char *orig_fam = NULL;
  memcpy(&orig_fam, f + FT_FACE_FAMILY_OFF, sizeof orig_fam);
  int icon = is_icon_face(f, orig_fam);
  if (ui_weight > 0 && !icon) {
    FT_Long fflags = 0, sflags = 0, ng = 0;
    const char *fam = orig_fam;
    memcpy(&fflags, f + FT_FACE_FLAGS_OFF, sizeof fflags);
    memcpy(&sflags, f + FT_FACE_STYLE_FLAGS_OFF, sizeof sflags);
    memcpy(&ng,     f + FT_FACE_NUM_GLYPHS_OFF, sizeof ng);
    if (!(fflags & FT_FACE_FLAG_MM)) {
      int is_regular = !(sflags & FT_STYLE_FLAG_BOLD);
      if (is_regular && pFT_Get_Sfnt_Table) {
        const uint8_t *os2 = (const uint8_t *)pFT_Get_Sfnt_Table(f, FT_SFNT_OS2);
        if (os2) {
          uint16_t wclass = 0;
          memcpy(&wclass, os2 + FT_OS2_WEIGHT_OFF, 2);
          if (wclass < 350 || wclass > 450) is_regular = 0;
        }
      }
      if (is_regular) {
        int cmap_ok = 1;
        if (ui_var_have_probes && pFT_Get_Char_Index) {
          for (size_t i = 0; i < UI_VAR_NPROBES; i++) {
            if (pFT_Get_Char_Index(f, UI_VAR_PROBES[i]) != ui_var_probe_gids[i]) {
              cmap_ok = 0;
              break;
            }
          }
        }
        if (!(sflags & FT_STYLE_FLAG_ITALIC) && ui_var_data && ng == ui_var_num_glyphs &&
            cmap_ok && fam && !strcmp(fam, ui_var_family)) {
          FT_Library vlib = ft_lib_nodark ? ft_lib_nodark : ft_lib;
          FT_Face vf = NULL;
          if (pFT_New_Memory_Face(vlib, ui_var_data, (FT_Long)ui_var_len, 0, &vf) == 0 && vf) {
            pFT_Done_Face(f);
            f = vf;
            flib = vlib;
            swapped = 1;
            if (shim_debug) {
              fprintf(stderr, "[fontlab-shim] browser UI static %s -> UI_VAR_FONT (wght=%d, nodark)\n",
                      ui_var_family, ui_weight);
            }
          }
        }
        if (!swapped) {
          static_embolden = 1;
          if (ft_lib_ui) {
            FT_Face uf = NULL;
            if (pFT_New_Memory_Face(ft_lib_ui, data, (FT_Long)len, (FT_Long)ttc, &uf) == 0 && uf) {
              pFT_Done_Face(f);
              f = uf;
              flib = ft_lib_ui;
            }
          }
        }
      }
    }
  }
  e->data = data;
  e->len = len;
  e->ttc = ttc;
  e->hash = hash;
  e->lib = flib;
  e->primary.face = f;
  e->primary.cur_ncoords = -1;
  e->nodark.face = NULL;
  e->nodark.cur_ncoords = -1;
  e->lru = ++face_lru_tick;
  e->is_icon = icon;
  e->ui_static_embolden = icon ? 0 : static_embolden;
  inspect_face_mm_locked(e);
  // For native variable UI fonts (e.g. Adwaita Sans), open a companion un-darkened face so
  // lifted Regular glyphs skip autofitter stem darkening while Bold/Light keep ft_lib.
  if (!swapped && ui_weight > 0 && ft_lib_nodark && e->has_mm && e->wght_idx >= 0) {
    FT_Face nd = NULL;
    if (pFT_New_Memory_Face(ft_lib_nodark, data, (FT_Long)len, (FT_Long)ttc, &nd) == 0 && nd)
      e->nodark.face = nd;
  }
  return e;
}

static size_t ctx_bref_off = 0xb8;
static size_t ctx_ncoords_off = 0xc0;
#define NC_LAYOUT_ENUM_V1  0
#define NC_LAYOUT_SMALLVEC 1
static int ctx_nc_layout = NC_LAYOUT_ENUM_V1;
static size_t ctx_nc_base = 0;

// Read skrifa::instance::Location inside BridgeNormalizedCoords (ctx + ctx_ncoords_off).
// Supports both Skia layouts (auto-detected in detect_ctx_offsets):
//   NC_LAYOUT_ENUM_V1  (Chromium <= 158 / Electron): tag (u32) at +0;
//     tag==0 inline: len at +8, i16[8] at +16;
//     tag==1 heap:   ptr at +16, len at +24.
//   NC_LAYOUT_SMALLVEC (Chromium 159+): Location at +ctx_nc_base (e.g. +24 after Vec<DesignCoord>):
//     disc at +16: disc <= 8 -> inline i16[disc] at +0;
//                  disc >  8 -> heap ptr at +0, len at +8.
static int read_norm_coords(const uint8_t *ctx, int16_t out[MAX_VAR_AXES]) {
  const uint8_t *nc = *(const uint8_t *const *)(ctx + ctx_ncoords_off);
  if (!nc) return 0;
  if (!readable_ptr(nc)) return -1;
  const int16_t *src = NULL;
  size_t len = 0;
  if (ctx_nc_layout == NC_LAYOUT_SMALLVEC) {
    const uint8_t *loc = nc + ctx_nc_base;
    uint64_t disc;
    memcpy(&disc, loc + 16, 8);
    if (disc == 0) return 0;
    if (disc <= 8) {
      len = (size_t)disc;
      src = (const int16_t *)loc;
    } else {
      memcpy(&len, loc + 8, 8);
      if (len == 0) return 0;
      if (len > MAX_VAR_AXES) return -1;
      const void *p = *(const void *const *)loc;
      if (!readable_ptr(p)) return -1;
      src = (const int16_t *)p;
    }
  } else {
    uint32_t tag;
    memcpy(&tag, nc + 0, 4);
    if (tag == 0) {
      memcpy(&len, nc + 8, 8);
      if (len == 0) return 0;
      if (len > 8) return -1;
      src = (const int16_t *)(nc + 16);
    } else if (tag == 1) {
      const void *p = *(const void *const *)(nc + 16);
      memcpy(&len, nc + 24, 8);
      if (len == 0) return 0;
      if (len > MAX_VAR_AXES || !readable_ptr(p)) return -1;
      src = (const int16_t *)p;
    } else {
      return -1;
    }
  }
  for (size_t i = 0; i < len; i++) {
    int16_t v = src[i];
    if (v < -16384 || v > 16384) return -1;   // sanity check: F2Dot14 must lie in [-1, 1]
    out[i] = v;
  }
  return (int)len;
}

static FT_Face apply_var_coords_locked(FaceEntry *e, const uint8_t *ctx, int *out_lifted) {
  if (out_lifted) *out_lifted = 0;
  if (!e->has_mm) return e->primary.face;
  if (!pFT_Set_Var_Blend_Coords || e->naxis <= 0 || e->naxis > MAX_VAR_AXES) return NULL;
  int16_t coords[MAX_VAR_AXES];
  memset(coords, 0, sizeof coords);
  int n = read_norm_coords(ctx, coords);
  if (n < 0) return NULL;
  int lifted = 0;
  // In a browser's own UI process with ui_weight set (e.g. 500), lift Regular variable
  // UI fonts (wght near 0) to ui_weight while leaving Bold/Light instances untouched.
  if (ui_weight > 0 && !e->is_icon && e->wght_idx >= 0 && e->wght_idx < MAX_VAR_AXES) {
    int cur = (e->wght_idx < n) ? coords[e->wght_idx] : 0;
    if (cur > -1024 && cur < 1024) {
      if (n <= e->wght_idx) n = e->wght_idx + 1;
      coords[e->wght_idx] = e->wght_ui_coord;
      lifted = 1;
    }
  }
  if (out_lifted) *out_lifted = lifted;
  VarFace *vf = (lifted && e->nodark.face) ? &e->nodark : &e->primary;
  // Always pass explicit coordinates for every axis of the face (padding with 0s)
  // rather than calling FT_Set_Var_Blend_Coordinates(face, 0, NULL) or passing fewer
  // coords than naxis. In FreeType's tt_set_mm_blend, (0, NULL) clears face->doblend
  // without zeroing blend->normalizedcoords, so the next call with the previous
  // non-zero coords hits FreeType's "unchanged" early exit and silently renders the
  // default weight (which also breaks generateImage's w/h match against bold metrics).
  int count = e->naxis;
  if (n > count) return NULL;
  int all_zero = 1;
  for (int i = 0; i < count; i++)
    if (coords[i] != 0) { all_zero = 0; break; }
  if (vf->cur_ncoords < 0 && all_zero) {
    vf->cur_ncoords = count;
    memset(vf->cur_coords, 0, (size_t)count * sizeof(int16_t));
    return vf->face;
  }
  if (count == vf->cur_ncoords && !memcmp(coords, vf->cur_coords, (size_t)count * sizeof(int16_t)))
    return vf->face;
  FT_Fixed fixed[MAX_VAR_AXES];
  for (int i = 0; i < count; i++) fixed[i] = ((FT_Fixed)coords[i]) << 2;   // F2Dot14 -> 16.16
  if (pFT_Set_Var_Blend_Coords(vf->face, (FT_UInt)count, fixed) != 0)
    return NULL;
  vf->cur_ncoords = count;
  memcpy(vf->cur_coords, coords, (size_t)count * sizeof(int16_t));
  return vf->face;
}

// ---- Locating SkFontationsScalerContext via SkScalerContext's LCD table ----
// pack4xHToMask() in SkScalerContext.cpp is the only code that reads Skia's compiled-in
// LCD filter table (uint32[36]). From it we find generateImageFromPath, its caller
// SkScalerContext::getImage, and SkFontationsScalerContext::generateImage / vtable.
// Any mismatch leaves Skia untouched.
static const uint32_t LCD_STOCK[36] = {
  3, 11, 28, 51, 64, 57, 36, 16, 5, 1, 0, 0,
  0, 2, 8, 22, 43, 61, 61, 43, 22, 8, 2, 0,
  0, 0, 1, 5, 16, 36, 57, 64, 51, 28, 11, 3};

typedef void (*get_img_fn)(void *, void *, void *, long, long, long, long);
typedef void (*gen_metrics_fn)(void *, void *, const void *, void *);
typedef void (*gen_image_fn)(void *, const void *, void *);

static get_img_fn orig_get_img = NULL;
static gen_metrics_fn orig_gen_metrics = NULL;
static gen_image_fn orig_gen_image = NULL;
static uintptr_t skia_lo, skia_hi;
static uintptr_t fontations_vtbl = 0;
static pthread_mutex_t hook_lock = PTHREAD_MUTEX_INITIALIZER;

// Tag stored in GlyphMetrics.extraBits / SkGlyph.fScalerContextBits (Fontations uses 1..4).
#define FT_EXTRA_TAG 0x101u

static int extract_font_ref(const uint8_t *ctx, const uint8_t **data_out, size_t *len_out, uint32_t *ttc_out) {
  const uint8_t *bref = *(const uint8_t *const *)(ctx + ctx_bref_off);
  if (!readable_ptr(bref)) return 0;
  const uint8_t *fdata = *(const uint8_t *const *)(bref + 0);
  size_t flen = *(const size_t *)(bref + 8);
  uint32_t ttc = *(const uint32_t *)(bref + 32);
  if ((uintptr_t)fdata < 0x10000 || (uintptr_t)fdata >= ((uintptr_t)1 << 47)) return 0;
  if (flen < 128 || flen > 128 * 1024 * 1024 || ttc > 1024) return 0;
  if (!is_font_magic(fdata)) return 0;
  *data_out = fdata;
  *len_out = flen;
  *ttc_out = ttc;
  return 1;
}

// Returns 1 on FreeType render, -1 on intentional passthrough (non-A8/stroked/rotated/
// bitmap/huge), or 0 on FreeType/ABI failure (counted as skia_fallback in ShimStatus).
static int ft_render_glyph_locked(const uint8_t *ctx, const uint8_t *glyph,
                                  int *out_left, int *out_top, int *out_w, int *out_h,
                                  float *out_adv_x, int *out_have_adv,
                                  const uint8_t **out_buf, int *out_pitch,
                                  const uint8_t **out_fdata, size_t *out_flen, uint32_t *out_ttc,
                                  int *out_ui_lifted) {
  if (out_ui_lifted) *out_ui_lifted = 0;
  const uint8_t *rec = ctx + 8;
  float tsz, pre_sx, pre_skx, m00, m01, m10, m11, frame_w;
  memcpy(&tsz,     rec + 4,  4);
  memcpy(&pre_sx,  rec + 8,  4);
  memcpy(&pre_skx, rec + 12, 4);
  memcpy(&m00,     rec + 16, 4);
  memcpy(&m01,     rec + 20, 4);
  memcpy(&m10,     rec + 24, 4);
  memcpy(&m11,     rec + 28, 4);
  memcpy(&frame_w, rec + 32, 4);
  uint8_t fmt = rec[52];
  uint16_t flags;
  memcpy(&flags, rec + 54, 2);

  // Only grayscale A8 fill glyphs without path effects, mask filters, or rotations.
  if (fmt != 1) return -1;
  if (frame_w >= 0.0f) return -1;
  if (*(void *const *)(ctx + 0x48) != NULL) return -1;   // fPathEffect
  if (*(void *const *)(ctx + 0x50) != NULL) return -1;   // fMaskFilter
  if (m01 != 0.0f || m10 != 0.0f || m00 <= 0.0f || m11 <= 0.0f || pre_sx <= 0.0f) return -1;
  double sx = (double)tsz * (double)pre_sx * (double)m00;
  double sy = (double)tsz * (double)m11;
  if (!(sx >= 4.0 && sx <= 128.0 && sy >= 4.0 && sy <= 128.0)) return -1;

  const uint8_t *fdata;
  size_t flen;
  uint32_t ttc;
  if (!extract_font_ref(ctx, &fdata, &flen, &ttc)) return 0;

  FaceEntry *fe = get_face_locked(fdata, flen, ttc);
  if (!fe) return 0;
  int lifted = 0;
  FT_Face face = apply_var_coords_locked(fe, ctx, &lifted);
  if (!face) return 0;
  if (out_ui_lifted && (lifted || (!fe->is_icon && fe->ui_static_embolden && ui_weight > 400)))
    *out_ui_lifted = 1;

  uint32_t packed;
  memcpy(&packed, glyph + 0x2c, 4);
  uint16_t gid = (uint16_t)((packed >> 2) & 0xffffu);
  int subx = (int)(packed & 3u);
  int suby = (int)((packed >> 18) & 3u);

  unsigned hint = (flags >> 7) & 3u;
  FT_Int32 lflags = FT_LOAD_NO_BITMAP | FT_LOAD_IGNORE_GLOBAL;
  if (fe->is_icon) {
    lflags |= FT_LOAD_NO_HINTING;
  } else if (ft_darken) {
    // FreeType's autofitter only applies stem darkening in LIGHT mode. Chromium forces
    // hint=0 on HiDPI (device_scale_factor > 1) and text-rendering: geometricPrecision,
    // and hint=2 (bytecode) never darkens TrueType; always use LIGHT when darkening is on.
    lflags |= FT_LOAD_TARGET_LIGHT;
  } else {
    if (hint == 0)      lflags |= FT_LOAD_NO_HINTING;
    else if (hint == 1) lflags |= FT_LOAD_TARGET_LIGHT;
    else                lflags |= FT_LOAD_DEFAULT;
    if (flags & 0x0020) lflags |= FT_LOAD_FORCE_AUTOHINT;
  }

  FT_F26Dot6 cw = (FT_F26Dot6)(sx * 64.0 + 0.5);
  FT_F26Dot6 ch = (FT_F26Dot6)(sy * 64.0 + 0.5);
  if (pFT_Set_Char_Size(face, cw, ch, 0, 0) != 0) return 0;

  FT_Matrix mat = { 0x10000L, (FT_Fixed)(-pre_skx * 65536.0), 0, 0x10000L };
  FT_Vector delta = { (FT_Pos)(subx * 16), (FT_Pos)(-suby * 16) };
  pFT_Set_Transform(face, pre_skx != 0.0f ? &mat : NULL, &delta);

  if (pFT_Load_Glyph(face, gid, lflags) != 0) return 0;
  FT_GlyphSlot slot = *(FT_GlyphSlot *)(face + FT_FACE_GLYPH_OFF);
  if (!slot) return 0;
  uint32_t gfmt;
  memcpy(&gfmt, slot + FT_SLOT_FORMAT_OFF, 4);
  if (gfmt != FT_GLYPH_FORMAT_OUTLINE) return -1;

  if ((flags & 0x0008) && pFT_Outline_Embolden) {   // kEmbolden_Flag (synthetic bold)
    FT_Pos strength = (FT_Pos)(sy * 64.0 / 24.0);
    pFT_Outline_Embolden(slot + FT_SLOT_OUTLINE_OFF, strength);
  } else if (!fe->is_icon && fe->ui_static_embolden && ui_weight > 400 && pFT_Outline_EmboldenXY) {
    // Gentle X-only emboldening on static Regular browser UI fonts (ystr = 0 keeps
    // vertical hinting grid-snapped so horizontal bars stay crisp).
    FT_Pos xstr = (FT_Pos)(((double)(ui_weight - 400) / 100.0) * sx + 0.5);
    if (xstr < 4) xstr = 4;
    if (xstr > 28) xstr = 28;
    pFT_Outline_EmboldenXY(slot + FT_SLOT_OUTLINE_OFF, xstr, 0);
  }
  if (pFT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL) != 0) return 0;

  const uint8_t *bm = slot + FT_SLOT_BITMAP_OFF;
  uint32_t rows, width;
  int32_t pitch;
  const uint8_t *buffer;
  uint8_t pixel_mode;
  memcpy(&rows,       bm + FT_BM_ROWS_OFF,       4);
  memcpy(&width,      bm + FT_BM_WIDTH_OFF,      4);
  memcpy(&pitch,      bm + FT_BM_PITCH_OFF,      4);
  memcpy(&buffer,     bm + FT_BM_BUFFER_OFF,     8);
  memcpy(&pixel_mode, bm + FT_BM_PIXEL_MODE_OFF, 1);
  if (width > 4096 || rows > 4096) return 0;
  if (width > 0 && rows > 0 && (pixel_mode != FT_PIXEL_MODE_GRAY || !buffer)) return 0;

  int bm_left, bm_top;
  memcpy(&bm_left, slot + FT_SLOT_BM_LEFT_OFF, 4);
  memcpy(&bm_top,  slot + FT_SLOT_BM_TOP_OFF,  4);
  *out_left = bm_left;
  *out_top  = -bm_top;
  *out_w    = (int)width;
  *out_h    = (int)rows;
  if (out_adv_x && out_have_adv) {
    // At medium/full hinting without linear metrics, FreeType rounds horizontal advance.
    int linear = (flags & 0x1000) || hint <= 1 || ft_darken || fe->is_icon;
    if (!linear) {
      FT_Vector adv;
      memcpy(&adv, slot + FT_SLOT_ADVANCE_OFF, sizeof adv);
      *out_adv_x = (float)adv.x / 64.0f;
      *out_have_adv = 1;
    } else {
      *out_have_adv = 0;
    }
  }
  if (out_buf)   *out_buf   = buffer;
  if (out_pitch) *out_pitch = pitch;
  if (out_fdata) *out_fdata = fdata;
  if (out_flen)  *out_flen  = flen;
  if (out_ttc)   *out_ttc   = ttc;
  return 1;
}

static void copy_mask_with_preblend(uint8_t *dst, int dst_stride, const uint8_t *src,
                                    int w, int h, int pitch, const uint8_t *ctx) {
  const uint8_t *lut = *(const uint8_t *const *)(ctx + 0x68);   // fPreBlend.fG
  if (lut && ((uintptr_t)lut < 0x10000 || (uintptr_t)lut >= ((uintptr_t)1 << 47))) lut = NULL;
  for (int y = 0; y < h; y++) {
    const uint8_t *row = pitch >= 0 ? (src + (size_t)y * (size_t)pitch)
                                    : (src + (size_t)(h - 1 - y) * (size_t)(-pitch));
    uint8_t *out = dst + (size_t)y * (size_t)dst_stride;
    if (lut) {
      for (int x = 0; x < w; x++) out[x] = lut[row[x]];
    } else {
      memcpy(out, row, (size_t)w);
    }
  }
}

static void hook_gen_metrics(void *sret, void *ctx, const void *glyph, void *alloc) {
  gen_metrics_fn orig = __atomic_load_n(&orig_gen_metrics, __ATOMIC_ACQUIRE);
  orig(sret, ctx, glyph, alloc);
  if (!ft_ready || !__atomic_load_n(&orig_gen_image, __ATOMIC_ACQUIRE)) return;
  uint8_t *mx = (uint8_t *)sret;
  uint8_t mask_fmt = mx[0x18];
  uint16_t extra;
  memcpy(&extra, mx + 0x1a, 2);
  if (extra != 1 || mask_fmt != 1) {   // PATH + kA8_Format only (leave COLR/bitmap alone)
    if (shim_status) __atomic_fetch_add(&shim_status->passthrough, 1, __ATOMIC_RELAXED);
    return;
  }

  uint32_t packed;
  memcpy(&packed, (const uint8_t *)glyph + 0x2c, 4);

  pthread_mutex_lock(&ft_lock);
  int l = 0, t = 0, w = 0, h = 0, pitch = 0, have_adv = 0, ui_lifted = 0;
  float adv_x = 0.0f;
  const uint8_t *bm_buf = NULL, *fdata = NULL;
  size_t flen = 0;
  uint32_t ttc = 0;
  int ok = ft_render_glyph_locked((const uint8_t *)ctx, (const uint8_t *)glyph,
                                  &l, &t, &w, &h, &adv_x, &have_adv, &bm_buf, &pitch,
                                  &fdata, &flen, &ttc, &ui_lifted);
  if (ok == 1) {
    size_t bytes = (size_t)w * (size_t)h;
    if (bytes > 0 && bm_buf) {
      if (bytes > last_glyph.cap) {
        uint8_t *nb = realloc(last_glyph.buf, bytes);
        if (nb) { last_glyph.buf = nb; last_glyph.cap = bytes; }
      }
      if (last_glyph.buf && bytes <= last_glyph.cap) {
        for (int y = 0; y < h; y++) {
          const uint8_t *row = pitch >= 0 ? (bm_buf + (size_t)y * (size_t)pitch)
                                          : (bm_buf + (size_t)(h - 1 - y) * (size_t)(-pitch));
          memcpy(last_glyph.buf + (size_t)y * (size_t)w, row, (size_t)w);
        }
        last_glyph.ctx = ctx;
        last_glyph.fdata = fdata;
        last_glyph.flen = flen;
        last_glyph.ttc = ttc;
        last_glyph.packed = packed;
        last_glyph.w = (uint16_t)w;
        last_glyph.h = (uint16_t)h;
        last_glyph.ui_lifted = ui_lifted;
        last_glyph.valid = 1;
      } else {
        last_glyph.valid = 0;
      }
    } else {
      last_glyph.valid = 0;
    }
  }
  pthread_mutex_unlock(&ft_lock);
  if (ok != 1) {
    if (shim_status) {
      if (ok < 0) __atomic_fetch_add(&shim_status->passthrough, 1, __ATOMIC_RELAXED);
      else        __atomic_fetch_add(&shim_status->skia_fallback, 1, __ATOMIC_RELAXED);
    }
    return;
  }

  if (have_adv && adv_x > 0.0f) memcpy(mx + 0x00, &adv_x, 4);
  float bounds[4] = { (float)l, (float)t, (float)(l + w), (float)(t + h) };
  memcpy(mx + 0x08, bounds, 16);
  uint16_t tag = FT_EXTRA_TAG;
  memcpy(mx + 0x1a, &tag, 2);
  mx[0x1d] = 0;   // computeFromPath = false (Skia uses our exact FreeType bounds)
}

static void hook_gen_image(void *ctx, const void *glyph, void *img_buf) {
  uint8_t mask_fmt = ((const uint8_t *)glyph)[0x28];
  uint16_t extra;
  memcpy(&extra, (const uint8_t *)glyph + 0x2a, 2);
  if (ft_ready && extra == FT_EXTRA_TAG && mask_fmt == 1) {
    uint16_t gw, gh;
    uint32_t packed;
    memcpy(&gw, (const uint8_t *)glyph + 0, 2);
    memcpy(&gh, (const uint8_t *)glyph + 2, 2);
    memcpy(&packed, (const uint8_t *)glyph + 0x2c, 4);
    if (gw == 0 || gh == 0 || gw > 4096 || gh > 4096) return;

    const uint8_t *fdata = NULL;
    size_t flen = 0;
    uint32_t ttc = 0;
    int have_ref = extract_font_ref((const uint8_t *)ctx, &fdata, &flen, &ttc);

    pthread_mutex_lock(&ft_lock);
    if (have_ref && last_glyph.valid && last_glyph.ctx == ctx &&
        last_glyph.fdata == fdata && last_glyph.flen == flen && last_glyph.ttc == ttc &&
        last_glyph.packed == packed && last_glyph.w == gw && last_glyph.h == gh) {
      copy_mask_with_preblend((uint8_t *)img_buf, gw, last_glyph.buf, gw, gh, gw, (const uint8_t *)ctx);
      int lifted = last_glyph.ui_lifted;
      last_glyph.valid = 0;
      if (shim_status) {
        __atomic_fetch_add(&shim_status->ft_glyphs, 1, __ATOMIC_RELAXED);
        if (lifted) __atomic_fetch_add(&shim_status->ui_var_glyphs, 1, __ATOMIC_RELAXED);
      }
      if (shim_debug) {
        static int logged = 0;
        if (!logged) {
          logged = 1;
          fprintf(stderr, "[fontlab-shim] first FT glyph rendered pid=%d %ux%u\n", (int)getpid(), gw, gh);
        }
      }
      pthread_mutex_unlock(&ft_lock);
      return;
    }
    int l = 0, t = 0, w = 0, h = 0, pitch = 0, ui_lifted = 0;
    const uint8_t *bm_buf = NULL;
    int ok = ft_render_glyph_locked((const uint8_t *)ctx, (const uint8_t *)glyph,
                                    &l, &t, &w, &h, NULL, NULL, &bm_buf, &pitch,
                                    NULL, NULL, NULL, &ui_lifted);
    if (ok == 1 && w == (int)gw && h == (int)gh && bm_buf) {
      copy_mask_with_preblend((uint8_t *)img_buf, gw, bm_buf, gw, gh, pitch, (const uint8_t *)ctx);
      if (shim_status) {
        __atomic_fetch_add(&shim_status->ft_glyphs, 1, __ATOMIC_RELAXED);
        if (ui_lifted) __atomic_fetch_add(&shim_status->ui_var_glyphs, 1, __ATOMIC_RELAXED);
      }
      pthread_mutex_unlock(&ft_lock);
      return;
    }
    if (ok == 1 && w > 0 && h > 0 && bm_buf) {
      memset(img_buf, 0, (size_t)gw * (size_t)gh);
      int cw = w < (int)gw ? w : (int)gw;
      int ch = h < (int)gh ? h : (int)gh;
      copy_mask_with_preblend((uint8_t *)img_buf, gw, bm_buf, cw, ch, pitch, (const uint8_t *)ctx);
      if (shim_status) {
        __atomic_fetch_add(&shim_status->ft_glyphs, 1, __ATOMIC_RELAXED);
        if (ui_lifted) __atomic_fetch_add(&shim_status->ui_var_glyphs, 1, __ATOMIC_RELAXED);
      }
      pthread_mutex_unlock(&ft_lock);
      return;
    }
    pthread_mutex_unlock(&ft_lock);
    memset(img_buf, 0, (size_t)gw * (size_t)gh);
    return;
  }
  gen_image_fn orig = __atomic_load_n(&orig_gen_image, __ATOMIC_ACQUIRE);
  orig(ctx, glyph, img_buf);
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

static void *install_trampoline(uint8_t *fn, void *hook, void **orig_out) {
  size_t plen = safe_prologue_len(fn);
  if (!plen) return NULL;
  long pg = sysconf(_SC_PAGESIZE);
  if (pg <= 0) return NULL;
  uint8_t *tramp = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (tramp == MAP_FAILED) return NULL;
  memcpy(tramp, fn, plen);
  tramp[plen]     = 0xff;
  tramp[plen + 1] = 0x25;
  memset(tramp + plen + 2, 0, 4);
  uintptr_t ret_addr = (uintptr_t)fn + plen;
  memcpy(tramp + plen + 6, &ret_addr, 8);
  if (mprotect(tramp, (size_t)pg, PROT_READ | PROT_EXEC)) {
    munmap(tramp, (size_t)pg);
    return NULL;
  }
  uintptr_t pa = (uintptr_t)fn & ~(uintptr_t)(pg - 1);
  uintptr_t pe = ((uintptr_t)fn + plen + (uintptr_t)pg - 1) & ~(uintptr_t)(pg - 1);
  if (mprotect((void *)pa, pe - pa, PROT_READ | PROT_WRITE)) {
    munmap(tramp, (size_t)pg);
    return NULL;
  }
  // Publish the trampoline before patching fn so concurrent threads never observe NULL.
  if (orig_out) __atomic_store_n(orig_out, (void *)tramp, __ATOMIC_RELEASE);
  // Write the upper bytes and NOPs first, then publish the leading 8 bytes with a single
  // aligned atomic store (fn is 16-byte aligned) to avoid tearing the jump opcode.
  uintptr_t hook_addr = (uintptr_t)hook;
  uint8_t patch[14];
  patch[0] = 0xff;
  patch[1] = 0x25;
  memset(patch + 2, 0, 4);
  memcpy(patch + 6, &hook_addr, 8);
  memcpy(fn + 8, patch + 8, 6);
  for (size_t i = 14; i < plen; i++) fn[i] = 0x90;
  uint64_t head;
  memcpy(&head, patch, 8);
  __atomic_store_n((uint64_t *)fn, head, __ATOMIC_RELEASE);
  mprotect((void *)pa, pe - pa, PROT_READ | PROT_EXEC);
  return tramp;
}

static int looks_like_fontations_gen_image(const uint8_t *fn);

// Inspect SkFontationsScalerContext::generateMetrics machine code to auto-detect
// fBridgeFontRef, fBridgeNormalizedCoords offsets on `ctx`, and BridgeNormalizedCoords
// internal layout (handles Skia/skrifa shifts across Chromium/Electron versions).
// Look for Skrifa SmallVec access in machine code: `mov disp8(%nc_reg), %r64`
// (disp8 in 0x10..0x60, 8-byte aligned) followed within ~20 bytes by
// `cmp $0x9, %r64` on the same destination register. Supports any x86-64 GPR.
// Returns the matched disp8, or -1 if not found.
static int scan_smallvec_access(const uint8_t *code, size_t len, int nc_reg) {
  if (nc_reg < 0 || nc_reg > 15) return -1;
  int want_b = nc_reg >> 3;
  for (size_t j = 0; j + 4 <= len; j++) {
    uint8_t rex = code[j];
    if ((rex & 0xf8) != 0x48 || code[j + 1] != 0x8b) continue; // REX.W + mov r64, r/m64
    if ((rex & 1) != want_b) continue;
    uint8_t modrm = code[j + 2];
    if ((modrm & 0xc0) != 0x40) continue; // mod=01 (disp8)
    size_t after;
    uint8_t disp;
    if ((modrm & 7) == 4) { // SIB byte
      if (j + 5 > len) break;
      uint8_t sib = code[j + 3];
      if ((sib & 0x38) != 0x20 || (rex & 2) != 0) continue; // no index register (plain [r12])
      if (((sib & 7) | (want_b << 3)) != nc_reg) continue;
      disp = code[j + 4];
      after = j + 5;
    } else {
      if (((modrm & 7) | (want_b << 3)) != nc_reg) continue;
      disp = code[j + 3];
      after = j + 4;
    }
    if (disp < 0x10 || disp > 0x60 || (disp & 7) != 0) continue;
    int dst_reg = ((modrm >> 3) & 7) | ((rex & 0x04) ? 8 : 0);
    for (size_t k = after; k + 4 <= len && k < after + 20; k++) {
      // cmp $0x9, %dst_reg  ->  REX.W 83 /7 09
      uint8_t crex = code[k];
      if ((crex & 0xfe) != 0x48) continue; // REX.W, R/X clear
      if ((crex & 1) != (dst_reg >> 3)) continue;
      if (code[k + 1] != 0x83 || (code[k + 2] & 0xf8) != 0xf8) continue;
      if ((code[k + 2] & 7) != (dst_reg & 7) || code[k + 3] != 0x09) continue;
      // Old enum layout: mov 0x18(%rsi), %r15 (heap len) is followed in the
      // inline branch by mov 0x8(%rsi), %r15 before cmp $9, %r15. Reject a
      // reload of the same base/dst with a different displacement.
      int reloaded = 0;
      if ((nc_reg & 7) != 4) {
        for (size_t p = after; p + 4 <= k; p++) {
          uint8_t prex = code[p];
          if ((prex & 0xf8) != 0x48 || code[p + 1] != 0x8b || (prex & 1) != want_b) continue;
          uint8_t pm = code[p + 2];
          if ((pm & 0xc7) != (0x40 | (nc_reg & 7))) continue;
          int pr = ((pm >> 3) & 7) | ((prex & 0x04) ? 8 : 0);
          if (pr == dst_reg && code[p + 3] != disp) { reloaded = 1; break; }
        }
      }
      if (reloaded) continue;
      return (int)disp;
    }
  }
  return -1;
}

// Returns 1 if fBridgeFontRef was positively identified, 0 otherwise (fail closed).
static int detect_ctx_offsets(const uint8_t *gm, uintptr_t exec_s, uintptr_t exec_e) {
  size_t avail = exec_e > (uintptr_t)gm ? (size_t)(exec_e - (uintptr_t)gm) : 0;
  size_t found_bref = 0;
  size_t bref_limit = avail < 220 ? avail : 220;
  for (size_t i = 0; i + 7 <= bref_limit; i++) {
    // mov disp32(%rsi/%r14), %rdi  ->  48/49 8b be <disp32>
    if ((gm[i] == 0x48 || gm[i] == 0x49) && gm[i + 1] == 0x8b && gm[i + 2] == 0xbe) {
      int32_t d;
      memcpy(&d, gm + i + 3, 4);
      if (d >= 0x70 && d <= 0x180 && (d & 7) == 0) {
        found_bref = (size_t)d;
        break;
      }
    }
  }
  if (!found_bref) return 0;
  ctx_bref_off = found_bref;
  ctx_nc_layout = NC_LAYOUT_ENUM_V1;
  ctx_nc_base = 0;
  size_t best_nc = 0;

  // Scan a wider window for `mov disp32(%base), %dst` loads of fields after
  // fBridgeFontRef (candidate fBridgeNormalizedCoords offsets), then check
  // either inline (LTO inlining of unhinted_advance_width_or_zero) or the
  // first valid callee taking it in %rsi (non-LTO) for SmallVec access.
  size_t scan_len = avail < 900 ? avail : 900;
  for (size_t i = 0; i + 7 <= scan_len; i++) {
    uint8_t rex = gm[i];
    if ((rex & 0xf8) != 0x48 || gm[i + 1] != 0x8b) continue; // REX.W + mov
    uint8_t modrm = gm[i + 2];
    if ((modrm & 0xc0) != 0x80) continue; // mod=10 (disp32)
    if ((modrm & 7) == 4 || (modrm & 7) == 5) continue; // SIB / rbp(r13)
    int32_t d;
    memcpy(&d, gm + i + 3, 4);
    if (d <= 0 || (size_t)d <= found_bref || (size_t)d > found_bref + 32 || (d & 7) != 0) continue;
    if (!best_nc || (size_t)d < best_nc) best_nc = (size_t)d;

    int dst_reg = ((modrm >> 3) & 7) | ((rex & 0x04) ? 8 : 0);
    size_t after = i + 7;
    size_t rem = avail > after ? avail - after : 0;
    if (rem > 128) rem = 128;

    int off = scan_smallvec_access(gm + after, rem, dst_reg);
    if (off >= 0) {
      ctx_ncoords_off = (size_t)d;
      ctx_nc_layout = NC_LAYOUT_SMALLVEC;
      ctx_nc_base = (size_t)(off - 0x10);
      return 1;
    }

    if (dst_reg == 6 && exec_s < exec_e) {
      for (size_t k = after; k + 5 <= after + rem; k++) {
        if (gm[k] != 0xe8) continue;
        int32_t disp;
        memcpy(&disp, gm + k + 1, 4);
        uintptr_t target = (uintptr_t)(gm + k + 5) + (intptr_t)disp;
        if (target < exec_s || target + 96 > exec_e || (target & 15) != 0) continue;
        const uint8_t *fn = (const uint8_t *)target;
        int is_pro = (fn[0] == 0x55 && fn[1] == 0x48 && fn[2] == 0x89 && fn[3] == 0xe5) ||
                     (fn[0] == 0xf3 && fn[1] == 0x0f && fn[2] == 0x1e && fn[3] == 0xfa);
        if (!is_pro) continue;
        off = scan_smallvec_access(fn, 96, 6);
        if (off >= 0) {
          ctx_ncoords_off = (size_t)d;
          ctx_nc_layout = NC_LAYOUT_SMALLVEC;
          ctx_nc_base = (size_t)(off - 0x10);
          return 1;
        }
        break;
      }
    }
  }
  ctx_ncoords_off = best_nc ? best_nc : (found_bref + 8);
  return 1;
}

static int hook_attempted = 0;

static int hook_fontations_vtable(uintptr_t vtbl, uintptr_t exec_s, uintptr_t exec_e) {
  if (__atomic_load_n(&fontations_vtbl, __ATOMIC_ACQUIRE)) return 1;
  if (__atomic_load_n(&hook_attempted, __ATOMIC_ACQUIRE)) return 0;
  pthread_mutex_lock(&hook_lock);
  if (!fontations_vtbl && !hook_attempted) {
    const uintptr_t *vt = (const uintptr_t *)vtbl;
    uintptr_t gm = vt[2], gi = vt[3];
    if (gm >= exec_s && gm + 220 <= exec_e && gi >= exec_s && gi + 128 <= exec_e &&
        looks_like_fontations_gen_image((const uint8_t *)gi) &&
        safe_prologue_len((const uint8_t *)gm) && safe_prologue_len((const uint8_t *)gi) &&
        detect_ctx_offsets((const uint8_t *)gm, exec_s, exec_e)) {
      __atomic_store_n(&hook_attempted, 1, __ATOMIC_RELEASE);
      // Patch generateImage first: harmless if generateMetrics fails (no glyph gets tagged).
      void *gi_tramp = install_trampoline((uint8_t *)gi, (void *)&hook_gen_image, (void **)&orig_gen_image);
      void *gm_tramp = gi_tramp
          ? install_trampoline((uint8_t *)gm, (void *)&hook_gen_metrics, (void **)&orig_gen_metrics)
          : NULL;
      if (gi_tramp && gm_tramp) {
        __atomic_store_n(&fontations_vtbl, vtbl, __ATOMIC_RELEASE);
        if (shim_status) {
          shim_status->bref_off = (uint16_t)ctx_bref_off;
          shim_status->ncoords_off = (uint16_t)ctx_ncoords_off;
          shim_status->nc_layout = (uint8_t)ctx_nc_layout;
          shim_status->nc_base = (uint16_t)ctx_nc_base;
          __atomic_store_n(&shim_status->hooked, 1, __ATOMIC_RELEASE);
        }
        if (shim_debug) {
          fprintf(stderr, "[fontlab-shim] hooked pid=%d vt=%p gm=%p gi=%p bref=+0x%zx ncoords=+0x%zx nc=%s+0x%zx\n",
                  (int)getpid(), (void *)vtbl, (void *)gm, (void *)gi, ctx_bref_off, ctx_ncoords_off,
                  ctx_nc_layout == NC_LAYOUT_SMALLVEC ? "smallvec" : "enum", ctx_nc_base);
        }
      }
    }
  }
  int ok = fontations_vtbl != 0;
  pthread_mutex_unlock(&hook_lock);
  return ok;
}

static uintptr_t skia_exec_lo, skia_exec_hi;

static void hook_get_img(void *a0, void *a1, void *a2, long a3, long a4, long a5, long a6) {
  if (ft_ready && !__atomic_load_n(&fontations_vtbl, __ATOMIC_ACQUIRE) &&
      !__atomic_load_n(&hook_attempted, __ATOMIC_ACQUIRE) && readable_ptr(a0)) {
    uintptr_t vtbl = *(uintptr_t *)a0;
    if (vtbl >= skia_lo && vtbl + 56 <= skia_hi && !(vtbl & 7)) {
      const uintptr_t *vt = (const uintptr_t *)vtbl;
      int vt_ok = 1;
      for (int i = 0; i < 7; i++) {
        if (vt[i] < skia_exec_lo || vt[i] >= skia_exec_hi) { vt_ok = 0; break; }
      }
      if (vt_ok && vt[3] + 128 <= skia_exec_hi &&
          looks_like_fontations_gen_image((const uint8_t *)vt[3])) {
        hook_fontations_vtable(vtbl, skia_exec_lo, skia_exec_hi);
      }
    }
  }
  get_img_fn orig = __atomic_load_n(&orig_get_img, __ATOMIC_ACQUIRE);
  orig(a0, a1, a2, a3, a4, a5, a6);
}

// Walk backwards from pc inside [exec_start, exec_end) to find the enclosing function's
// `push %rbp; mov %rsp, %rbp`, aligned to 16 bytes and preceded by padding (int3/nop/ret) or
// by a 5-byte `jmp rel32` tail call that ends exactly there (VS Code 1.151's generateImage).
static uint8_t *find_enclosing_prologue(uintptr_t exec_start, uintptr_t pc) {
  uintptr_t lo = (pc > exec_start + 16384) ? pc - 16384 : exec_start;
  for (uintptr_t a = pc & ~(uintptr_t)15; a > lo; a -= 16) {
    const uint8_t *p = (const uint8_t *)a;
    if (a - exec_start < 5) break;   // p[-5] must stay inside the segment
    if (p[-1] != 0xcc && p[-1] != 0x90 && p[-1] != 0xc3 && p[-5] != 0xe9) continue;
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

// Check if fn looks like SkFontationsScalerContext::generateImage: reads glyph.extraBits()
// at 0x2a(%rsi) (e.g. `0f b7 46 2a`) and compares against PATH=1 (`66 83 f8 01`).
static int looks_like_fontations_gen_image(const uint8_t *fn) {
  static const uint8_t pat_exact[8] = {0x0f, 0xb7, 0x46, 0x2a, 0x66, 0x83, 0xf8, 0x01};
  for (size_t i = 0; i + sizeof pat_exact <= 128; i++)
    if (!memcmp(fn + i, pat_exact, sizeof pat_exact)) return 1;
  // Tolerate minor register-allocation or direct-memory-cmp variations in newer builds.
  static const uint8_t pat_memcmp[5] = {0x66, 0x83, 0x7e, 0x2a, 0x01};
  for (size_t i = 0; i + sizeof pat_memcmp <= 128; i++)
    if (!memcmp(fn + i, pat_memcmp, sizeof pat_memcmp)) return 1;
  for (size_t i = 0; i + 12 <= 128; i++) {
    if (fn[i] == 0x0f && fn[i + 1] == 0xb7 && (fn[i + 2] & 0xc7) == 0x46 && fn[i + 3] == 0x2a) {
      for (size_t j = i + 4; j + 4 <= i + 12 && j + 4 <= 128; j++) {
        if (fn[j] == 0x66 && fn[j + 1] == 0x83 && (fn[j + 2] & 0xf8) == 0xf8 && fn[j + 3] == 0x01)
          return 1;
      }
    }
  }
  return 0;
}

struct skia_scan {
  uint32_t *hit;
  int hits;
  uintptr_t exec_start, exec_end;   // largest executable segment of that object
  uintptr_t lo, hi;                 // whole mapped image of that object
  uintptr_t data_s[8], data_e[8];   // non-exec readable PT_LOAD segments (for vtable lookup)
  int ndata;
};

#define MAX_SKIA_CANDS 4
struct skia_scan_list {
  struct skia_scan cands[MAX_SKIA_CANDS];
  int ncands;
};

static uintptr_t find_vtable_for_gen_image(const struct skia_scan *s, uintptr_t gen_img_va) {
  for (int k = 0; k < s->ndata; k++) {
    uintptr_t a = (s->data_s[k] + 7) & ~(uintptr_t)7;
    uintptr_t e = s->data_e[k];
    if (e < a + 56) continue;
    for (uintptr_t p = a + 24; p + 32 <= e; p += 8) {
      if (*(const uintptr_t *)p != gen_img_va) continue;
      const uintptr_t *vt = (const uintptr_t *)(p - 24);
      // Verify vt[0..6] all point into the executable segment (dtor0, dtor1, genMetrics,
      // genImage, genPath, genDrawable, genFontMetrics).
      int ok = 1;
      for (int i = 0; i < 7; i++) {
        if (vt[i] < s->exec_start || vt[i] >= s->exec_end) { ok = 0; break; }
      }
      if (ok) return (uintptr_t)vt;
    }
  }
  return 0;
}

static void install_skia_hooks(const struct skia_scan *s) {
  uintptr_t exec_start = s->exec_start, exec_end = s->exec_end;
  uintptr_t lcd_table_addr = (uintptr_t)s->hit;
  if (orig_get_img || exec_end <= exec_start + 16) return;
  const uint8_t *b = (const uint8_t *)exec_start;
  size_t len = exec_end - exec_start;
  uint8_t *fn = NULL;
  int fn_hits = 0;
  for (size_t i = 0; i + 7 <= len; i++) {
    uint8_t b0 = b[i];
    if ((b0 != 0x48 && b0 != 0x4c) || b[i + 1] != 0x8d || (b[i + 2] & 0xc7) != 0x05) continue;
    int32_t disp;
    memcpy(&disp, b + i + 3, 4);
    if ((uintptr_t)(exec_start + i + 7 + (intptr_t)disp) == lcd_table_addr) {
      uint8_t *cand = find_enclosing_prologue(exec_start, exec_start + i);
      if (cand && cand != fn) {
        fn = cand;
        fn_hits++;
      }
    }
  }
  if (fn_hits != 1 || !fn) {
    if (shim_debug)
      fprintf(stderr, "[fontlab-shim] skip pid=%d: LCD LEA enclosing functions=%d\n", (int)getpid(), fn_hits);
    return;
  }

  // Startup discovery: BFS up to 3 hops of callers (both jmp tail-calls and direct calls)
  // from the function reading LCD_STOCK. Depending on Clang inlining depth across Chromium,
  // Electron, and CEF builds:
  //   hop 1: Brave (pack4xHToMask inlined into generateImageFromPath)
  //   hop 2: Vesktop / Spotify CEF (pack4xHToMask -> generateImageFromPath -> Fontations)
  //   hop 3: T3 Code / Antigravity Electron (pack4xHToMask -> static -> member -> Fontations)
  // Each hop scans .text once for the entire frontier and hooks the vtable before glyph #0.
  uintptr_t seen[64], cur[24], next[24];
  int nseen = 0, ncur = 0;
  uintptr_t fn_va = (uintptr_t)fn;
  seen[nseen++] = fn_va;
  cur[ncur++] = fn_va;

  for (int hop = 1; hop <= 3 && ncur > 0; hop++) {
    int nnext = 0;
    for (size_t i = 0; i + 5 <= len; i++) {
      uint8_t op = b[i];
      if (op != 0xe8 && op != 0xe9) continue;
      int32_t disp;
      memcpy(&disp, b + i + 1, 4);
      uintptr_t target = exec_start + i + 5 + (intptr_t)disp;
      int matched = 0;
      for (int k = 0; k < ncur; k++) {
        if (cur[k] == target) { matched = 1; break; }
      }
      if (!matched) continue;
      uint8_t *caller = find_enclosing_prologue(exec_start, exec_start + i);
      if (!caller) continue;
      uintptr_t cva = (uintptr_t)caller;
      int dup = 0;
      for (int k = 0; k < nseen; k++) {
        if (seen[k] == cva) { dup = 1; break; }
      }
      if (dup) continue;
      if (nseen < 64) seen[nseen++] = cva;
      if (looks_like_fontations_gen_image(caller)) {
        uintptr_t vt = find_vtable_for_gen_image(s, cva);
        if (vt && hook_fontations_vtable(vt, exec_start, exec_end)) return;
      }
      // Only expand functions reached by call (tail-callers are leaf overrides, not wrappers).
      if (op == 0xe8 && nnext < 24) next[nnext++] = cva;
    }
    memcpy(cur, next, (size_t)nnext * sizeof cur[0]);
    ncur = nnext;
  }

  // Fallback (builds where Fontations::generateImage wasn't matched statically):
  // hook SkScalerContext::getImage and discover SkFontationsScalerContext's vtable on first call.
  int callers = 0;
  uintptr_t call_pc = find_unique_call(exec_start, exec_end, fn_va, &callers);
  if (callers == 1) {
    fn = find_enclosing_prologue(exec_start, call_pc);
    if (!fn) return;
    int parent_callers = 0;
    find_unique_call(exec_start, exec_end, (uintptr_t)fn, &parent_callers);
    if (parent_callers < 1) return;
  } else if (callers < 2) {
    return;
  }
  if (install_trampoline(fn, (void *)&hook_get_img, (void **)&orig_get_img) && shim_debug) {
    fprintf(stderr, "[fontlab-shim] fallback getImage hooked pid=%d fn=%p\n", (int)getpid(), (void *)fn);
  }
}

static int skia_object(const char *name) {
  if (!name || !*name) return 1;   // the main executable
  const char *b = strrchr(name, '/');
  b = b ? b + 1 : name;
  return !strncmp(b, "libcef.so", 9) || !strncmp(b, "libelectron", 11) || !strncmp(b, "libskia.so", 10);
}

static int scan_object(struct dl_phdr_info *info, size_t size, void *data) {
  (void)size;
  struct skia_scan_list *list = data;
  if (!skia_object(info->dlpi_name) || list->ncands >= MAX_SKIA_CANDS) return 0;
  uintptr_t ex_s = 0, ex_e = 0, lo = UINTPTR_MAX, hi = 0;
  uintptr_t ds[8], de[8];
  int nd = 0;
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD) continue;
    uintptr_t a = info->dlpi_addr + ph->p_vaddr;
    if (a < lo) lo = a;
    if (a + ph->p_memsz > hi) hi = a + ph->p_memsz;
    if ((ph->p_flags & PF_X) && ph->p_filesz > (ex_e - ex_s)) {
      ex_s = a;
      ex_e = a + ph->p_filesz;
    } else if (!(ph->p_flags & PF_X) && (ph->p_flags & PF_R) && ph->p_filesz >= 64 && nd < 8) {
      ds[nd] = a;
      de[nd] = a + ph->p_filesz;
      nd++;
    }
  }
  uint32_t *obj_hit = NULL;
  int obj_hits = 0;
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD || ph->p_flags != PF_R || ph->p_filesz < sizeof LCD_STOCK) continue;
    uintptr_t start = (info->dlpi_addr + ph->p_vaddr + 3) & ~(uintptr_t)3;
    uintptr_t end = info->dlpi_addr + ph->p_vaddr + ph->p_filesz - sizeof LCD_STOCK;
    for (const uint32_t *w = (const uint32_t *)start; (uintptr_t)w <= end; w++) {
      if (w[0] == 3 && w[1] == 11 && w[2] == 28 && !memcmp(w, LCD_STOCK, sizeof LCD_STOCK)) {
        obj_hit = (uint32_t *)w;
        obj_hits++;
      }
    }
  }
  if (obj_hits == 1) {
    struct skia_scan *s = &list->cands[list->ncands++];
    s->hit = obj_hit;
    s->hits = 1;
    s->exec_start = ex_s;
    s->exec_end = ex_e;
    s->lo = lo;
    s->hi = hi;
    s->ndata = nd;
    memcpy(s->data_s, ds, sizeof ds);
    memcpy(s->data_e, de, sizeof de);
  }
  return 0;
}

static void atfork_prepare(void) {
  pthread_mutex_lock(&hook_lock);
  pthread_mutex_lock(&ft_lock);
}

static void atfork_parent(void) {
  pthread_mutex_unlock(&ft_lock);
  pthread_mutex_unlock(&hook_lock);
}

static void atfork_child(void) {
  last_glyph.valid = 0;
  pthread_mutex_unlock(&ft_lock);
  pthread_mutex_unlock(&hook_lock);
}

static void patch_skia(void) {
  init_freetype();
  if (!ft_ready) return;
  static int atfork_registered = 0;
  if (!atfork_registered) {
    atfork_registered = 1;
    pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
  }
  struct skia_scan_list list = {0};
  dl_iterate_phdr(scan_object, &list);
  if (list.ncands == 0) {
    if (shim_debug)
      fprintf(stderr, "[fontlab-shim] skip pid=%d: no unique LCD table found\n", (int)getpid());
    return;
  }
  for (int i = 0; i < list.ncands; i++) {
    skia_lo = list.cands[i].lo;
    skia_hi = list.cands[i].hi;
    skia_exec_lo = list.cands[i].exec_start;
    skia_exec_hi = list.cands[i].exec_end;
    install_skia_hooks(&list.cands[i]);
    if (__atomic_load_n(&fontations_vtbl, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&orig_get_img, __ATOMIC_ACQUIRE))
      return;
  }
}

// Read-only ELF probe for `fontlab doctor`: checks whether an on-disk Chromium/Electron/CEF
// binary or library is hookable using the exact same LCD_STOCK + 1-3 hop BFS logic as
// install_skia_hooks(). Returns hop count (1..3) on match, or negative error code:
//   -1: unreadable / not x86-64 ELF   -2: LCD_STOCK not unique
//   -3: LEA to LCD_STOCK not unique   -4: SkFontationsScalerContext::generateImage not found
int fontlab_probe_elf(const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
    close(fd);
    return -1;
  }
  size_t fsz = (size_t)st.st_size;
  const uint8_t *base = mmap(NULL, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (base == MAP_FAILED) return -1;

  int res = -1;
  if (memcmp(base, ELFMAG, SELFMAG) != 0 || base[EI_CLASS] != ELFCLASS64 || base[EI_DATA] != ELFDATA2LSB)
    goto out;
  const Elf64_Ehdr *eh = (const Elf64_Ehdr *)base;
  if (eh->e_phentsize < sizeof(Elf64_Phdr) || eh->e_phoff + (size_t)eh->e_phnum * eh->e_phentsize > fsz)
    goto out;

  size_t efo = 0, efsz = 0;
  uintptr_t eva = 0;
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_LOAD || ph->p_offset + ph->p_filesz > fsz) continue;
    if ((ph->p_flags & PF_X) && ph->p_filesz > efsz) {
      efo = (size_t)ph->p_offset;
      eva = (uintptr_t)ph->p_vaddr;
      efsz = (size_t)ph->p_filesz;
    }
  }
  if (efsz <= 16) goto out;

  // 1. Unique LCD_STOCK in PF_R-only segment.
  uintptr_t lcd_va = 0;
  int lcd_hits = 0;
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_LOAD || ph->p_flags != PF_R || ph->p_filesz < sizeof LCD_STOCK ||
        ph->p_offset + ph->p_filesz > fsz) continue;
    size_t start = ((size_t)ph->p_offset + 3) & ~(size_t)3;
    size_t end = (size_t)ph->p_offset + (size_t)ph->p_filesz - sizeof LCD_STOCK;
    for (size_t o = start; o <= end; o += 4) {
      const uint32_t *w = (const uint32_t *)(base + o);
      if (w[0] == 3 && w[1] == 11 && w[2] == 28 && !memcmp(w, LCD_STOCK, sizeof LCD_STOCK)) {
        lcd_va = (uintptr_t)ph->p_vaddr + (o - (size_t)ph->p_offset);
        lcd_hits++;
      }
    }
  }
  if (lcd_hits != 1) { res = -2; goto out; }

  // 2. Unique enclosing function referencing lcd_va via RIP-relative LEA.
  const uint8_t *eb = base + efo;
  uintptr_t eb_start = (uintptr_t)eb;
  uint8_t *fn0_ptr = NULL;
  int fn0_hits = 0;
  for (size_t i = 0; i + 7 <= efsz; i++) {
    uint8_t b0 = eb[i];
    if ((b0 != 0x48 && b0 != 0x4c) || eb[i + 1] != 0x8d || (eb[i + 2] & 0xc7) != 0x05) continue;
    int32_t disp;
    memcpy(&disp, eb + i + 3, 4);
    if ((uintptr_t)(eva + i + 7 + (intptr_t)disp) == lcd_va) {
      uint8_t *cand = find_enclosing_prologue(eb_start, eb_start + i);
      if (cand && cand != fn0_ptr) {
        fn0_ptr = cand;
        fn0_hits++;
      }
    }
  }
  if (fn0_hits != 1 || !fn0_ptr) { res = -3; goto out; }

  // 3. 1-3 hop BFS matching install_skia_hooks().
  uintptr_t seen[64], cur[24], next[24];
  int nseen = 0, ncur = 0;
  uintptr_t fn0_va = eva + ((uintptr_t)fn0_ptr - eb_start);
  seen[nseen++] = fn0_va;
  cur[ncur++] = fn0_va;
  res = -4;
  for (int hop = 1; hop <= 3 && ncur > 0; hop++) {
    int nnext = 0;
    for (size_t i = 0; i + 5 <= efsz; i++) {
      uint8_t op = eb[i];
      if (op != 0xe8 && op != 0xe9) continue;
      int32_t disp;
      memcpy(&disp, eb + i + 1, 4);
      uintptr_t target = eva + i + 5 + (intptr_t)disp;
      int matched = 0;
      for (int k = 0; k < ncur; k++)
        if (cur[k] == target) { matched = 1; break; }
      if (!matched) continue;
      uint8_t *caller = find_enclosing_prologue(eb_start, eb_start + i);
      if (!caller) continue;
      uintptr_t cva = eva + ((uintptr_t)caller - eb_start);
      int dup = 0;
      for (int k = 0; k < nseen; k++)
        if (seen[k] == cva) { dup = 1; break; }
      if (dup) continue;
      if (nseen < 64) seen[nseen++] = cva;
      if ((size_t)(caller - eb) + 128 <= efsz && looks_like_fontations_gen_image(caller)) {
        res = safe_prologue_len(caller) ? hop : -5;
        goto out;
      }
      if (op == 0xe8 && nnext < 24) next[nnext++] = cva;
    }
    memcpy(cur, next, (size_t)nnext * sizeof cur[0]);
    ncur = nnext;
  }
out:
  munmap((void *)base, fsz);
  return res;
}
#else
static void patch_skia(void) {}
int fontlab_probe_elf(const char *path) { (void)path; return -1; }
#endif

// The login session preloads this .so into every process (~/.config/uwsm/env and
// systemd --user, written by fontlab); launch scripts and AppImage runtimes pass it on.
// The first Chromium binary (its folder holds icudtl.dat) keeps the hook, sets
// FONTCONFIG_FILE if needed, and drops the .so from LD_PRELOAD, so zygote, GPU, renderers
// and anything the app opens (a terminal inside an editor, say) do not load it.
// With FREETYPE/DARKEN set it stays in LD_PRELOAD, so each exec'd Chromium process (the
// zygote too) hooks its own Skia; renderers forked from the zygote inherit the hook.
// UI_WEIGHT alone hooks only the browser process and still drops the .so for its children.
static int file_in_dir(const char *dir, const char *name) {
  char p[4200];
  int n = snprintf(p, sizeof p, "%s/%s", dir, name);
  return n > 0 && (size_t)n < sizeof p && access(p, F_OK) == 0;
}

// Executable names of browsers whose own process gets --text-contrast/--text-gamma (the
// browser UI: tabs, menus, omnibox). Electron and CEF apps draw everything in renderers,
// and some read unknown arguments as files to open, so their command line is left alone.
static const char *const BROWSER_EXES[] = {
  "chrome", "chromium", "chromium-browser", "brave", "brave-browser",
  "vivaldi-bin", "msedge", "opera", "thorium", "helium", 0
};

// Folders many unrelated programs share. A cef/ folder in one (Arch's cef package installs
// /usr/lib/cef) says nothing about the programs next to it, such as the desktop portals.
// Keep in sync with SHARED_DIRS in fontlab/chromium.py.
static int shared_dir(const char *dir) {
  static const char *const dirs[] = {
    "/usr/lib", "/usr/lib64", "/usr/lib32", "/usr/libexec", "/usr/bin",
    "/usr/local/lib", "/usr/local/lib64", "/usr/local/libexec", "/usr/local/bin", 0
  };
  for (int i = 0; dirs[i]; i++)
    if (!strcmp(dir, dirs[i])) return 1;
  return 0;
}

static void strip_ld_preload(void) {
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

// Check ~/.config/fontlab/chromium-exclude (one executable basename or full path per line,
// # comments and blank lines ignored). Only called for Chromium-family processes.
static int is_excluded(const char *exe_path, const char *exe_base) {
  char path[512], line[512];
  int n = config_path(path, sizeof path, "chromium-exclude");
  if (n <= 0 || (size_t)n >= sizeof path) return 0;
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  int hit = 0;
  while (fgets(line, sizeof line, f)) {
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    size_t k = strcspn(s, "\r\n");
    while (k > 0 && (s[k - 1] == ' ' || s[k - 1] == '\t')) k--;
    s[k] = 0;
    if (!*s || *s == '#') continue;
    if (strchr(s, '/') ? !strcmp(s, exe_path) : !strcmp(s, exe_base)) {
      hit = 1;
      break;
    }
  }
  fclose(f);
  return hit;
}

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

  char exe[4096], dir[4096];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n <= 0 || (size_t)n >= sizeof exe - 1) return;
  exe[n] = 0;
  char *slash = strrchr(exe, '/');
  if (!slash) return;
  const char *exe_base = slash + 1;
  size_t dir_len = (size_t)(slash - exe);
  if (dir_len == 0) {
    dir[0] = '/';
    dir[1] = 0;
  } else {
    memcpy(dir, exe, dir_len);
    dir[dir_len] = 0;
  }
  int chromium = (file_in_dir(dir, "icudtl.dat") &&
                  (file_in_dir(dir, "resources.pak") || file_in_dir(dir, "v8_context_snapshot.bin") ||
                   file_in_dir(dir, "chrome_100_percent.pak") || file_in_dir(dir, "libcef.so"))) ||
                 (!shared_dir(dir) && file_in_dir(dir, "cef/icudtl.dat") && file_in_dir(dir, "cef/libcef.so"));
  if (!chromium) return;
  if (is_helper_exe(exe_base) || is_excluded(exe, exe_base)) {
    const char *dbg = getenv("FONTLAB_SHIM_DEBUG");
    if (dbg && *dbg && *dbg != '0' && !is_helper_exe(exe_base))
      fprintf(stderr, "[fontlab-shim] excluded pid=%d exe=%s\n", (int)getpid(), exe);
    strip_ld_preload();
    return;
  }
  for (int i = 0; BROWSER_EXES[i]; i++)
    if (!strcmp(exe_base, BROWSER_EXES[i])) is_browser = 1;
  is_chromium = 1;
  const char *dbg = getenv("FONTLAB_SHIM_DEBUG");
  if (dbg && *dbg && *dbg != '0') shim_debug = 1;
  load_conf();   // now, not after fork: fopen allocates, a forked child must not
  load_fontconfig();
  if (is_browser && ui_weight_cfg > 0 && argv) {   // the browser process: no --type=
    int child = 0;
    for (int i = 1; i < argc && argv[i]; i++)
      if (!strncmp(argv[i], "--type=", 7)) child = 1;
    if (!child) ui_weight = ui_weight_cfg;
  }
  init_status(exe_base, argc, argv);
  if (use_ft || ui_weight > 0) patch_skia();
  if (use_ft) return;
  strip_ld_preload();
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
    if (!strncmp(argv[i], "--type=", 7) || !strncmp(argv[i], "--text-contrast", 15) ||
        !strncmp(argv[i], "--text-gamma", 12))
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
    if ((n >= 15 && !memcmp(s, "--text-contrast", 15)) ||
        (n >= 12 && !memcmp(s, "--text-gamma", 12)))
      return REAL(sendmsg)(fd, m, flags);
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
    if (!strncmp(argv[i], "--text-contrast", 15) || !strncmp(argv[i], "--text-gamma", 12)) return 0;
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
