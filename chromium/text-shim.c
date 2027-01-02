// Chromium/Electron/CEF FreeType + fontconfig shim (built both as fontlab-text-shim.so
// for LD_PRELOAD and as /usr/lib/fontlab/libpango-1.0.so.0 for zero-LD_PRELOAD OS-wide proxy):
//  - adds --text-contrast/--text-gamma to a browser's own command line (browser UI, see
//    __libc_start_main) and injects them into renderers (Chromium does not forward these
//    Skia switches to renderers), via both the zygote fork socket and no-zygote exec*.
//  - sets FONTCONFIG_FILE to ~/.config/fontlab/chromium-fonts.conf (when present and not
//    already set), so CSS system-ui works even when an app is launched from a keybind, a
//    terminal or the app launcher. Only the Chromium process that loaded the shim reads it:
//    every exec*/posix_spawn from it drops the variable again, so a terminal, editor or
//    helper the app starts keeps the desktop's own fontconfig.
//  - with FREETYPE=1, loads the system libfreetype.so.6 in Chromium processes only and hooks
//    SkFontationsScalerContext::generateMetrics and generateImage so grayscale outline glyphs
//    (local and @font-face web fonts, static and variable) are hinted, stem-darkened, and
//    rasterized by real FreeType (FT_Load_Glyph + FT_Render_Glyph). In OS-wide proxy mode,
//    stale LD_PRELOAD entries are stripped; in preload mode, LD_PRELOAD stays set when
//    FREETYPE=1 so child Chromium processes patch their own Skia.
//  - with UI_WEIGHT=475|500|550, a browser's own process (tabs, address bar, menus;
//    BROWSER_EXES without --type=) promotes Regular variable UI fonts (e.g. Adwaita Sans)
//    to the target weight in FreeType, or uses strong_small darkening on static fonts.
//    Web pages and Electron apps are not affected.
// Safe to load via OS-wide libpango proxy or LD_PRELOAD: non-Chromium processes exit
// shim_init() after readlink + quick access() probes (never dlopen'ing libfreetype) and hit
// a one-branch fast path in every hooked call. All real_* symbols are resolved in shim_init()
// (and via pthread_atfork) so forked children never call dlsym(). REAL() still resolves one
// on first use if a library constructor runs before shim_init().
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
#if defined(__x86_64__)
#include <immintrin.h>
#endif

#define SHIM_EXPORT __attribute__((visibility("default")))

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
  __typeof__(real_##name) _fn = __atomic_load_n(&real_##name, __ATOMIC_ACQUIRE); \
  if (__builtin_expect(!_fn, 0)) { \
    _fn = (__typeof__(real_##name))dlsym(RTLD_NEXT, #name); \
    __atomic_store_n(&real_##name, _fn, __ATOMIC_RELEASE); \
  } \
  _fn; })

static char extra[2][64];
static int have_extra = 0;
static int is_chromium = 0;
static int is_browser = 0;   // a web browser (BROWSER_EXES), not an Electron or CEF app
static char fc_env[600];     // "FONTCONFIG_FILE=<path>" when the shim set it, else empty

// FreeType stem darkening configuration read from chromium-text.conf.
// darken_params defaults to FreeType's own autofitter curve; kept in sync with blood/src/settings.blood.
static int use_ft = 0;          // enable FreeType glyph rasterization in all Chromium processes
static int ft_darken = 0;       // enable autofitter + CFF stem darkening in FreeType
static int ft_hint_none = 0;    // honor chromium_hinting=none with hintless stem darkening
static int ft_identity_lut = 0; // FREETYPE=1 + GAMMA=1.0 + CONTRAST=0.0: skip Skia fPreBlend & argv/pickle hooks
static int ft_has_tt_darken = 0;// 1 if system libfreetype.so.6 supports native truetype:no-stem-darkening
static int darken_params[8] = {500, 400, 1000, 275, 1667, 275, 2333, 0};
static int ui_weight_cfg = 0;   // requested browser UI weight (e.g. 475/500/550) from conf
static int ui_weight = 0;       // active in a browser process (no --type=), else 0
static char ui_var_font_path[512];  // optional variable companion font for static UI families
static const int UI_STRONG_PARAMS[8] = {500, 500, 1000, 500, 2500, 400, 4000, 0};

// Process-wide claim sentinel shared across LD_PRELOAD and OS-wide DT_NEEDED libpango proxy
// via ELF global symbol interposition. Prevents double-hooking during transition logins.
SHIM_EXPORT int fontlab_shim_claimed = 0;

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

_Static_assert(sizeof(ShimStatus) == 104, "ShimStatus layout must match blood/src/chromium_inspect.blood");

static int debug_env_enabled(void) {
  const char *dbg = getenv("FONTLAB_SHIM_DEBUG");
  return dbg && *dbg && *dbg != '0';
}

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
  // Strip Linux's " (deleted)" suffix when a running binary was replaced on disk.
  char clean_exe[128];
  copy_field(clean_exe, sizeof clean_exe, exe_base);
  size_t elen = strlen(clean_exe);
  if (elen > 10 && !strcmp(clean_exe + elen - 10, " (deleted)"))
    clean_exe[elen - 10] = 0;

  char path[560];
  pid_t pid = getpid();
  int n = (pid == 1)
      ? snprintf(path, sizeof path, "%s/status-%s-zygote.bin", dir, clean_exe)
      : snprintf(path, sizeof path, "%s/status-%d.bin", dir, (int)pid);
  if (n <= 0 || (size_t)n >= sizeof path) return;
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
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
  copy_field(st->exe, sizeof st->exe, clean_exe);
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

static int read_small_file(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  size_t total = 0;
  while (total + 1 < cap) {
    ssize_t r = read(fd, buf + total, cap - 1 - total);
    if (r < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1;
    }
    if (r == 0) break;
    total += (size_t)r;
  }
  close(fd);
  buf[total] = 0;
  return (int)total;
}

static int parse_nonneg_double(const char *s, double *out) {
  if (!s || *s < '0' || *s > '9') return 0;
  double val = 0.0;
  while (*s >= '0' && *s <= '9') {
    val = val * 10.0 + (double)(*s - '0');
    if (val > 10.0) return 0;
    s++;
  }
  if (*s == '.') {
    s++;
    double scale = 0.1;
    if (*s < '0' || *s > '9') return 0;
    while (*s >= '0' && *s <= '9') {
      val += (double)(*s - '0') * scale;
      scale *= 0.1;
      s++;
    }
  }
  if (*s != '\0' && *s != '\r' && *s != '\n') return 0;
  if (!(val >= 0.0 && val <= 10.0)) return 0;
  *out = val;
  return 1;
}

static int parse_nonneg_int(const char *s, int *out) {
  if (!s || *s < '0' || *s > '9') return 0;
  int v = 0;
  while (*s >= '0' && *s <= '9') {
    if (v > 100000) return 0;
    v = v * 10 + (*s - '0');
    s++;
  }
  if (*s != '\0') return 0;
  *out = v;
  return 1;
}

static int parse_darken_params(const char *s, int q[8]) {
  for (int i = 0; i < 8; i++) {
    if (*s < '0' || *s > '9') return 0;
    int v = 0;
    while (*s >= '0' && *s <= '9') {
      if (v > 100000) return 0;
      v = v * 10 + (*s - '0');
      s++;
    }
    q[i] = v;
    if (i < 7) {
      if (*s != ',') return 0;
      s++;
    }
  }
  if (*s != '\0') return 0;
  return q[0] >= 0 && q[0] <= q[2] && q[2] <= q[4] && q[4] <= q[6] &&
         q[1] >= 0 && q[1] <= 500 && q[3] >= 0 && q[3] <= 500 &&
         q[5] >= 0 && q[5] <= 500 && q[7] >= 0 && q[7] <= 500;
}

static void load_conf(void) {
  have_extra = 0;
  use_ft = 0;
  ft_darken = 0;
  ft_hint_none = 0;
  ft_identity_lut = 0;
  ui_weight_cfg = 0;
  ui_var_font_path[0] = 0;
  char path[512], buf[4096], c[32] = "", g[32] = "", d[32] = "", u[32] = "", ft[32] = "", uw[32] = "", hn[16] = "";
  double c_val = -1.0, g_val = -1.0;
  const char *own = getenv("FONTLAB_TEXT_CONF");
  if (own && *own) snprintf(path, sizeof path, "%s", own);
  else {
    int n = config_path(path, sizeof path, "chromium-text.conf");
    if (n <= 0 || (size_t)n >= sizeof path) return;
  }
  if (read_small_file(path, buf, sizeof buf) <= 0) return;
  double dv;
  char *p = buf;
  while (*p) {
    char *line = p;
    size_t k = strcspn(p, "\r\n");
    p += k;
    while (*p == '\r' || *p == '\n') *p++ = 0;
    int q[8];
    if (!strncmp(line, "CONTRAST=", 9)) {
      if (parse_nonneg_double(line + 9, &dv)) { copy_field(c, sizeof c, line + 9); c_val = dv; }
      else { c[0] = 0; c_val = -1.0; }
    } else if (!strncmp(line, "GAMMA=", 6)) {
      if (parse_nonneg_double(line + 6, &dv)) { copy_field(g, sizeof g, line + 6); g_val = dv; }
      else { g[0] = 0; g_val = -1.0; }
    } else if (!strncmp(line, "FREETYPE=", 9)) {
      copy_field(ft, sizeof ft, line + 9);
    } else if (!strncmp(line, "HINT_NONE=", 10)) {
      copy_field(hn, sizeof hn, line + 10);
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
      if (parse_darken_params(line + 14, q)) {
        memcpy(darken_params, q, sizeof q);
        ft_darken = 1;
      }
    }
  }
  int iv = 0;
  if (*ft && parse_nonneg_int(ft, &iv) && iv > 0) use_ft = 1;
  if (*hn && parse_nonneg_int(hn, &iv) && iv > 0) ft_hint_none = 1;
  if (*d && parse_nonneg_double(d, &dv) && dv > 0.0) {
    use_ft = 1;
    ft_darken = 1;
  }
  if (*c && *g) {
    if (use_ft && c_val == 0.0 && g_val == 1.0) {
      // Direct identity fast path: skip Skia fPreBlend LUT in copy_mask_with_preblend()
      // and avoid __libc_start_main/sendmsg/exec* argv+pickle rewriting altogether.
      ft_identity_lut = 1;
      have_extra = 0;
    } else {
      snprintf(extra[0], sizeof extra[0], "--text-contrast=%s", c);
      snprintf(extra[1], sizeof extra[1], "--text-gamma=%s", g);
      have_extra = 1;
    }
  }
  if (*uw && parse_nonneg_int(uw, &iv)) {
    if (iv > 400 && iv <= 900) ui_weight_cfg = iv;
  } else if (*u && parse_nonneg_double(u, &dv) && dv > 0.0) {
    ui_weight_cfg = 500;
  }
}

static void load_fontconfig(void) {
  const char *existing = getenv("FONTCONFIG_FILE");
  if (existing) {
    if (debug_env_enabled()) {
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
#define FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH 0x200
#define FT_LOAD_TARGET_LIGHT    (1 << 16)
#define FT_RENDER_MODE_NORMAL   0
#define FT_PIXEL_MODE_GRAY      2
#define FT_TAG_WGHT             0x77676874UL

static FT_Error (*pFT_Init_FreeType)(FT_Library *);
static FT_Error (*pFT_Done_FreeType)(FT_Library);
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
static FT_Error (*pFT_Set_Var_Design_Coords)(FT_Face, FT_UInt, FT_Fixed *);
static FT_Error (*pFT_Get_MM_Var)(FT_Face, void **);
static FT_Error (*pFT_Done_MM_Var)(FT_Library, void *);
static FT_UInt  (*pFT_Get_Char_Index)(FT_Face, FT_ULong);
static FT_ULong (*pFT_Get_Next_Char)(FT_Face, FT_ULong, FT_UInt *);

static int ft_ready = 0;
static int shim_debug = 0;
static pthread_mutex_t ui_var_lock = PTHREAD_MUTEX_INITIALIZER;
static int ui_var_loaded = 0;
static const uint8_t *ui_var_data = NULL;
static size_t ui_var_len = 0;
static FT_Long ui_var_num_glyphs = 0;
static char ui_var_family[64] = "";
static const FT_ULong UI_VAR_PROBES[] = {'A', 'a', '0', 'g', '@', 0x2014, 0x2192};
#define UI_VAR_NPROBES (sizeof(UI_VAR_PROBES) / sizeof(UI_VAR_PROBES[0]))
static FT_UInt ui_var_probe_gids[UI_VAR_NPROBES];
static int ui_var_have_probes = 0;

#define MAX_VAR_AXES 64
#define FACE_CACHE_N 64
#define GLYPH_CACHE_N 16

typedef struct {
  FT_Face face;
  int cur_ncoords;        // last coords applied (-1 = unset)
  int cur_is_design;      // 1 = FT_Set_Var_Design_Coordinates, 0 = FT_Set_Var_Blend_Coordinates
  int32_t cur_coords[MAX_VAR_AXES];
  FT_F26Dot6 cur_cw, cur_ch;   // last FT_Set_Char_Size args (-1 = unset)
  float cur_skx;
  int cur_subx, cur_suby;
  int cur_xform_set;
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
  int is_cff;             // OpenType CFF ('OTTO'): FreeType cff driver darkens natively
  int weight_class;       // OS/2 usWeightClass (default 400) for hintless weight attenuation
  int ui_static_embolden; // static Regular browser UI face without a variable companion
  int ui_swapped;         // static Regular browser UI face swapped to UI_VAR_FONT on lib_nodark
  int naxis;              // number of variation axes on this face (0 if unknown / > MAX_VAR_AXES)
  int wght_idx;           // index of 'wght' axis in FT_MM_Var, or -1
  int16_t wght_ui_coord;  // normalized F2Dot14 coord for ui_weight on this face
  int32_t wght_ui_design; // clamped 16.16 design coord for ui_weight on this face
  uint32_t axis_tags[MAX_VAR_AXES];
  int32_t axis_mins[MAX_VAR_AXES];
  int32_t axis_defs[MAX_VAR_AXES];
  int32_t axis_maxs[MAX_VAR_AXES];
} FaceEntry;

// Per-thread bounded ring cache bridging generateMetrics -> generateImage without
// any cross-thread lock contention or eviction.
typedef struct {
  const void *ctx;
  const uint8_t *fdata;
  size_t flen;
  uint64_t rec_hash;
  uint32_t ttc;
  uint32_t packed;
  uint16_t w, h;
  uint8_t *buf;
  size_t cap;
  int ui_lifted;
  int valid;
} GlyphSlot;

static uint64_t scaler_rec_fingerprint(const uint8_t *ctx) {
  // Hash SkScalerContextRec (56 bytes at ctx+8: size, scale, skew, matrix, frame, format, flags)
  // so SkScalerContext* address reuse cannot match a stale cached bitmap.
  const uint8_t *rec = ctx + 8;
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < 56; i += 8) {
    uint64_t w;
    memcpy(&w, rec + i, 8);
    h = (h ^ w) * 1099511628211ULL;
  }
  return h;
}

// Per-thread FreeType state: created lazily on first glyph rasterization on a thread
// (works inside Chromium's seccomp sandbox since FT_Init_FreeType does zero syscalls)
// and cleaned up automatically via pthread_key_t destructor on thread exit.
typedef struct {
  FT_Library lib;
  FT_Library lib_ui;      // lazily initialized for static Regular browser UI faces
  FT_Library lib_nodark;  // lazily initialized for lifted variable browser UI faces
  int lib_ui_tried;
  int lib_nodark_tried;
  FaceEntry faces[FACE_CACHE_N];
  FaceEntry *last_face;
  uint64_t lru_tick;
  GlyphSlot glyphs[GLYPH_CACHE_N];
  unsigned glyph_next;
} ThreadFT;

static pthread_key_t ft_tls_key;
static int ft_tls_key_ready = 0;
static __thread ThreadFT *tls_ft = NULL;
static __thread int tls_ft_failed = 0;

static void thread_ft_destroy(void *arg) {
  ThreadFT *t = (ThreadFT *)arg;
  if (tls_ft == t) tls_ft = NULL;
  if (!t) return;
  for (int i = 0; i < FACE_CACHE_N; i++) {
    if (t->faces[i].primary.face) pFT_Done_Face(t->faces[i].primary.face);
    if (t->faces[i].nodark.face)  pFT_Done_Face(t->faces[i].nodark.face);
  }
  for (int i = 0; i < GLYPH_CACHE_N; i++) free(t->glyphs[i].buf);
  if (pFT_Done_FreeType) {
    if (t->lib_nodark) pFT_Done_FreeType(t->lib_nodark);
    if (t->lib_ui)     pFT_Done_FreeType(t->lib_ui);
    if (t->lib)        pFT_Done_FreeType(t->lib);
  }
  free(t);
}

static int readable_ptr(const void *p) {
  uintptr_t a = (uintptr_t)p;
  return a >= 0x10000 && !(a & 7) && a < ((uintptr_t)1 << 47);
}

static int readable_ptr4(const void *p) {
  uintptr_t a = (uintptr_t)p;
  return a >= 0x10000 && !(a & 3) && a < ((uintptr_t)1 << 47);
}

static int is_font_magic(const uint8_t *p) {
  return (p[0] == 0 && p[1] == 1 && p[2] == 0 && p[3] == 0) ||
         !memcmp(p, "OTTO", 4) || !memcmp(p, "ttcf", 4) || !memcmp(p, "true", 4);
}

static uint64_t font_fingerprint(const uint8_t *data, size_t len) {
  uint64_t h = 14695981039346656037ULL ^ (uint64_t)len;
  size_t head = len < 64 ? len : 64;
  size_t i = 0;
  for (; i + 8 <= head; i += 8) {
    uint64_t w;
    memcpy(&w, data + i, 8);
    h = (h ^ w) * 1099511628211ULL;
  }
  for (; i < head; i++) h = (h ^ data[i]) * 1099511628211ULL;
  if (len > 64) {
    size_t tail = len - 64;
    for (i = 0; i < 64; i += 8) {
      uint64_t w;
      memcpy(&w, data + tail + i, 8);
      h = (h ^ w) * 1099511628211ULL;
    }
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
  // Interoperate cleanly if system FreeType supports native truetype stem darkening.
  FT_Error tt_err = pFT_Property_Set(lib, "truetype", "no-stem-darkening", &no_dark);
  if (want_dark && tt_err == 0)
    __atomic_store_n(&ft_has_tt_darken, 1, __ATOMIC_RELEASE);
  if (err != 0 && want_dark) return 0;
  if (want_dark && params) {
    err = pFT_Property_Set(lib, "autofitter", "darkening-parameters", params);
    pFT_Property_Set(lib, "cff",        "darkening-parameters", params);
    pFT_Property_Set(lib, "type1",      "darkening-parameters", params);
    pFT_Property_Set(lib, "t1cid",      "darkening-parameters", params);
    if (tt_err == 0)
      pFT_Property_Set(lib, "truetype", "darkening-parameters", params);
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

static void ensure_ui_var_font(FT_Library probe_lib) {
  if (__atomic_load_n(&ui_var_loaded, __ATOMIC_ACQUIRE)) return;
  if (ui_weight <= 0 || !ui_var_font_path[0] || !probe_lib) return;
  pthread_mutex_lock(&ui_var_lock);
  if (!ui_var_loaded) {
    int fd = open(ui_var_font_path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      struct stat st;
      if (fstat(fd, &st) == 0 && st.st_size >= 128 && st.st_size <= 32 * 1024 * 1024) {
        size_t len = (size_t)st.st_size;
        void *buf = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
        if (buf != MAP_FAILED) {
          int ok = 0;
          if (is_font_magic((const uint8_t *)buf)) {
            FT_Face probe = NULL;
            if (pFT_New_Memory_Face(probe_lib, (const FT_Byte *)buf, (FT_Long)len, 0, &probe) == 0 && probe) {
              FT_Long fflags = 0, ng = 0;
              const char *fam = NULL;
              memcpy(&fflags, probe + FT_FACE_FLAGS_OFF, sizeof fflags);
              memcpy(&ng,     probe + FT_FACE_NUM_GLYPHS_OFF, sizeof ng);
              memcpy(&fam,    probe + FT_FACE_FAMILY_OFF, sizeof fam);
              ok = (fflags & FT_FACE_FLAG_MM) && ng > 0 && fam && *fam;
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
            }
          }
          if (!ok) munmap(buf, len);
        }
      }
      close(fd);
    }
    __atomic_store_n(&ui_var_loaded, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&ui_var_lock);
}

static ThreadFT *get_thread_ft(void) {
  ThreadFT *t = tls_ft;
  if (__builtin_expect(t != NULL, 1)) return t;
  if (__builtin_expect(tls_ft_failed || !ft_ready, 0)) return NULL;
  t = calloc(1, sizeof *t);
  if (!t) { tls_ft_failed = 1; return NULL; }
  if (pFT_Init_FreeType(&t->lib) != 0 || !t->lib ||
      !configure_ft_library(t->lib, ft_darken, darken_params)) {
    if (t->lib && pFT_Done_FreeType) pFT_Done_FreeType(t->lib);
    free(t);
    tls_ft_failed = 1;
    return NULL;
  }
  if (!ft_tls_key_ready || pthread_setspecific(ft_tls_key, t) != 0) {
    thread_ft_destroy(t);
    tls_ft_failed = 1;
    return NULL;
  }
  tls_ft = t;
  return t;
}

static FT_Library get_thread_ft_ui(ThreadFT *t) {
  if (!t->lib_ui_tried) {
    t->lib_ui_tried = 1;
    FT_Library lib = NULL;
    if (pFT_Init_FreeType(&lib) == 0 && lib) {
      if (configure_ft_library(lib, 1, UI_STRONG_PARAMS)) t->lib_ui = lib;
      else if (pFT_Done_FreeType) pFT_Done_FreeType(lib);
    }
  }
  return t->lib_ui;
}

static FT_Library get_thread_ft_nodark(ThreadFT *t) {
  if (!ft_darken) return NULL;
  if (!t->lib_nodark_tried) {
    t->lib_nodark_tried = 1;
    FT_Library lib = NULL;
    if (pFT_Init_FreeType(&lib) == 0 && lib) {
      if (configure_ft_library(lib, 0, NULL)) t->lib_nodark = lib;
      else if (pFT_Done_FreeType) pFT_Done_FreeType(lib);
    }
  }
  return t->lib_nodark;
}

static void init_freetype(void) {
  if (ft_ready) return;
  void *h = dlopen("libfreetype.so.6", RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL);
  if (!h) h = dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_LOCAL);
  if (!h) return;
  pFT_Init_FreeType        = dlsym(h, "FT_Init_FreeType");
  pFT_Done_FreeType        = dlsym(h, "FT_Done_FreeType");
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
  pFT_Set_Var_Design_Coords = dlsym(h, "FT_Set_Var_Design_Coordinates");
  pFT_Get_MM_Var           = dlsym(h, "FT_Get_MM_Var");
  pFT_Done_MM_Var          = dlsym(h, "FT_Done_MM_Var");
  pFT_Get_Char_Index       = dlsym(h, "FT_Get_Char_Index");
  pFT_Get_Next_Char        = dlsym(h, "FT_Get_Next_Char");
  if (!pFT_Init_FreeType || !pFT_Done_FreeType || !pFT_New_Memory_Face || !pFT_Done_Face ||
      !pFT_Set_Char_Size || !pFT_Set_Transform || !pFT_Load_Glyph ||
      !pFT_Render_Glyph) return;
  if (ft_darken && !pFT_Property_Set) return;
  // Defer FT_Init_FreeType + FT_Property_Set to lazy per-thread get_thread_ft() so zygotes,
  // GPU processes, and startup pay zero FreeType heap allocation/teardown.
  if (!ft_tls_key_ready && pthread_key_create(&ft_tls_key, thread_ft_destroy) == 0)
    ft_tls_key_ready = 1;
  ft_ready = 1;
}

static void inspect_face_mm_locked(FaceEntry *e) {
  e->has_mm = 0;
  e->naxis = 0;
  e->wght_idx = -1;
  e->wght_ui_coord = 0;
  e->wght_ui_design = 0;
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
  if (naxis > 0 && naxis <= MAX_VAR_AXES && axes) {
    for (FT_UInt i = 0; i < naxis; i++) {
      const uint8_t *ax = axes + (size_t)i * FT_AXIS_SIZE;
      FT_ULong tag;
      FT_Fixed amin, adef, amax;
      memcpy(&tag,  ax + FT_AXIS_TAG_OFF, sizeof tag);
      memcpy(&amin, ax + FT_AXIS_MIN_OFF, sizeof amin);
      memcpy(&adef, ax + FT_AXIS_DEF_OFF, sizeof adef);
      memcpy(&amax, ax + FT_AXIS_MAX_OFF, sizeof amax);
      e->axis_tags[i] = (uint32_t)tag;
      e->axis_mins[i] = (int32_t)amin;
      e->axis_defs[i] = (int32_t)adef;
      e->axis_maxs[i] = (int32_t)amax;
      if (tag == FT_TAG_WGHT && e->wght_idx < 0) {
        e->wght_idx = (int)i;
        if (ui_weight) {
          FT_Fixed target = (FT_Fixed)ui_weight << 16;
          if (target > amax) target = amax;
          if (target < amin) target = amin;
          e->wght_ui_design = (int32_t)target;
          double norm = 0.0;
          if (target > adef && amax > adef)
            norm = (double)(target - adef) / (double)(amax - adef);
          else if (target < adef && adef > amin)
            norm = -(double)(adef - target) / (double)(adef - amin);
          int c = (int)(norm * 16384.0 + (norm >= 0 ? 0.5 : -0.5));
          if (c > 16384) c = 16384;
          if (c < -16384) c = -16384;
          e->wght_ui_coord = (int16_t)c;
        }
      }
    }
  }
  pFT_Done_MM_Var(e->lib, mm);
}

static int detect_is_cff_face(const uint8_t *data, size_t len, uint32_t ttc) {
  if (!data || len < 4) return 0;
  if (!memcmp(data, "OTTO", 4)) return 1;
  if (len >= 12 && !memcmp(data, "ttcf", 4)) {
    uint32_t nfonts = ((uint32_t)data[8] << 24) | ((uint32_t)data[9] << 16) |
                      ((uint32_t)data[10] << 8) | (uint32_t)data[11];
    size_t off_pos = 12 + (size_t)ttc * 4;
    if (ttc < nfonts && off_pos + 4 <= len) {
      uint32_t face_off = ((uint32_t)data[off_pos] << 24) | ((uint32_t)data[off_pos + 1] << 16) |
                          ((uint32_t)data[off_pos + 2] << 8) | (uint32_t)data[off_pos + 3];
      if ((size_t)face_off + 4 <= len && !memcmp(data + face_off, "OTTO", 4)) return 1;
    }
  }
  return 0;
}

static FaceEntry *get_face_tls(ThreadFT *t, const uint8_t *data, size_t len, uint32_t ttc) {
  uint64_t hash = font_fingerprint(data, len);
  if (t->last_face && t->last_face->primary.face && t->last_face->data == data &&
      t->last_face->len == len && t->last_face->ttc == ttc && t->last_face->hash == hash) {
    t->last_face->lru = ++t->lru_tick;
    return t->last_face;
  }
  int free_idx = -1, oldest_idx = 0;
  uint64_t oldest_lru = UINT64_MAX;
  for (int i = 0; i < FACE_CACHE_N; i++) {
    FaceEntry *e = &t->faces[i];
    if (e->primary.face && e->data == data && e->len == len && e->ttc == ttc && e->hash == hash) {
      e->lru = ++t->lru_tick;
      t->last_face = e;
      return e;
    }
    if (!e->primary.face && free_idx < 0) free_idx = i;
    if (e->primary.face && e->lru < oldest_lru) {
      oldest_lru = e->lru;
      oldest_idx = i;
    }
  }
  int slot = free_idx >= 0 ? free_idx : oldest_idx;
  FaceEntry *e = &t->faces[slot];
  if (e->primary.face) {
    // FT_New_Memory_Face uses a memory stream with close=NULL, so FT_Done_Face never
    // reads stream->base even if the original SkData was already unmapped.
    if (t->last_face == e) t->last_face = NULL;
    pFT_Done_Face(e->primary.face);
    if (e->nodark.face) pFT_Done_Face(e->nodark.face);
    memset(e, 0, sizeof *e);
  }
  FT_Library flib = t->lib;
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
        if (!(sflags & FT_STYLE_FLAG_ITALIC) && ui_var_font_path[0])
          ensure_ui_var_font(t->lib);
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
          FT_Library ndlib = get_thread_ft_nodark(t);
          FT_Library vlib = ndlib ? ndlib : t->lib;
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
          FT_Library ulib = get_thread_ft_ui(t);
          if (ulib) {
            FT_Face uf = NULL;
            if (pFT_New_Memory_Face(ulib, data, (FT_Long)len, (FT_Long)ttc, &uf) == 0 && uf) {
              pFT_Done_Face(f);
              f = uf;
              flib = ulib;
              static_embolden = 1;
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
  e->primary.cur_cw = -1;
  e->primary.cur_ch = -1;
  e->primary.cur_xform_set = 0;
  e->nodark.face = NULL;
  e->nodark.cur_ncoords = -1;
  e->nodark.cur_cw = -1;
  e->nodark.cur_ch = -1;
  e->nodark.cur_xform_set = 0;
  e->lru = ++t->lru_tick;
  int wclass = 400;
  if (pFT_Get_Sfnt_Table) {
    const uint8_t *os2 = (const uint8_t *)pFT_Get_Sfnt_Table(f, FT_SFNT_OS2);
    if (os2) {
      uint16_t wc = 0;
      memcpy(&wc, os2 + FT_OS2_WEIGHT_OFF, 2);
      if (wc >= 100 && wc <= 1000) wclass = (int)wc;
    }
  }
  e->is_icon = icon;
  e->is_cff = swapped ? detect_is_cff_face(ui_var_data, ui_var_len, 0)
                      : detect_is_cff_face(data, len, ttc);
  e->weight_class = wclass;
  e->ui_static_embolden = icon ? 0 : static_embolden;
  e->ui_swapped = swapped;
  inspect_face_mm_locked(e);
  // For native variable UI fonts (e.g. Adwaita Sans), open a companion un-darkened face so
  // lifted Regular glyphs skip autofitter stem darkening while Bold/Light keep t->lib.
  if (!swapped && ui_weight > 0 && ft_darken && e->has_mm && e->wght_idx >= 0) {
    FT_Library ndlib = get_thread_ft_nodark(t);
    if (ndlib) {
      FT_Face nd = NULL;
      if (pFT_New_Memory_Face(ndlib, data, (FT_Long)len, (FT_Long)ttc, &nd) == 0 && nd)
        e->nodark.face = nd;
    }
  }
  t->last_face = e;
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
static int valid_nc_base(int layout, size_t nc_base) {
  if (layout == NC_LAYOUT_ENUM_V1) return nc_base == 0;
  if (layout == NC_LAYOUT_SMALLVEC) return (nc_base & 7u) == 0 && nc_base <= 0x18u;
  return 0;
}

static int read_norm_coords(const uint8_t *ctx, int16_t out[MAX_VAR_AXES]) {
  if (!valid_nc_base(ctx_nc_layout, ctx_nc_base)) return -1;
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

// Read user-space design coordinates from BridgeNormalizedCoords::filtered_user_coords
// (Vec<skrifa::setting::VariationSetting>) stored at nc + 0x00..0x18 when rustc places it
// ahead of SmallVec Location (ctx_nc_layout == NC_LAYOUT_SMALLVEC && ctx_nc_base >= 24).
// Strictly validates every axis tag against FT_MM_Var so any layout shift fails closed
// to read_norm_coords() + FT_Set_Var_Blend_Coordinates().
// Returns 1 on success (out[0..e->naxis-1] filled in 16.16 fixed-point), 0 to fall back.
static int read_design_coords(const FaceEntry *e, const uint8_t *ctx, int32_t out[MAX_VAR_AXES]) {
  if (ctx_nc_layout != NC_LAYOUT_SMALLVEC || ctx_nc_base < 24 || ctx_nc_base > 0x20 || (ctx_nc_base & 7u) != 0)
    return 0;
  if (e->naxis <= 0 || e->naxis > MAX_VAR_AXES) return 0;
  const uint8_t *nc = *(const uint8_t *const *)(ctx + ctx_ncoords_off);
  if (!nc || !readable_ptr(nc)) return 0;

  uint64_t q[3];
  memcpy(q, nc, sizeof q);
  if (q[2] == 0) {
    // Empty Vec<VariationSetting>: only accept if Location is also empty (all defaults).
    uint64_t disc;
    memcpy(&disc, nc + ctx_nc_base + 16, 8);
    if (disc != 0) return 0;
    memcpy(out, e->axis_defs, (size_t)e->naxis * sizeof(int32_t));
    return 1;
  }

  const uint8_t *ptr = NULL;
  size_t len = 0;
  if (q[2] <= (uint64_t)e->naxis && q[0] >= q[2] && q[0] <= 256 &&
      readable_ptr4((const void *)(uintptr_t)q[1])) {
    ptr = (const uint8_t *)(uintptr_t)q[1];
    len = (size_t)q[2];
  } else if (q[2] <= (uint64_t)e->naxis && q[1] >= q[2] && q[1] <= 256 &&
             readable_ptr4((const void *)(uintptr_t)q[0])) {
    ptr = (const uint8_t *)(uintptr_t)q[0];
    len = (size_t)q[2];
  } else {
    return 0;
  }

  memcpy(out, e->axis_defs, (size_t)e->naxis * sizeof(int32_t));
  for (size_t j = 0; j < len; j++) {
    const uint8_t *ent = ptr + j * 8;
    uint32_t tag = ((uint32_t)ent[0] << 24) | ((uint32_t)ent[1] << 16) |
                   ((uint32_t)ent[2] << 8)  | (uint32_t)ent[3];
    float val;
    memcpy(&val, ent + 4, 4);
    if (!(val >= -32767.0f && val <= 32767.0f)) return 0;
    int idx = -1;
    for (int i = 0; i < e->naxis; i++) {
      if (e->axis_tags[i] == tag) { idx = i; break; }
    }
    if (idx < 0) return 0;
    double scaled = (double)val * 65536.0;
    int32_t fx = (int32_t)(scaled + (scaled >= 0.0 ? 0.5 : -0.5));
    if (fx < e->axis_mins[idx]) fx = e->axis_mins[idx];
    if (fx > e->axis_maxs[idx]) fx = e->axis_maxs[idx];
    out[idx] = fx;
  }
  return 1;
}

static VarFace *apply_var_coords_locked(FaceEntry *e, const uint8_t *ctx, int *out_lifted) {
  if (out_lifted) *out_lifted = 0;
  if (!e->has_mm) return &e->primary;
  if (e->naxis <= 0 || e->naxis > MAX_VAR_AXES) return NULL;
  if (!pFT_Set_Var_Blend_Coords && !pFT_Set_Var_Design_Coords) return NULL;

  int count = e->naxis;
  int32_t fixed32[MAX_VAR_AXES];
  int use_design = 0;
  int lifted = 0;

  // Prefer user-space design coordinates via FT_Set_Var_Design_Coordinates so FreeType
  // performs fvar/avar normalization in full 16.16 precision (matching Firefox/GTK/Qt
  // and avoiding skrifa's F2Dot14 quantization / avar rounding drift).
  int regular_default = (e->weight_class >= 350 && e->weight_class <= 450);
  if (pFT_Set_Var_Design_Coords && read_design_coords(e, ctx, fixed32)) {
    use_design = 1;
    if (ui_weight > 0 && regular_default && !e->is_icon && e->wght_idx >= 0 && e->wght_idx < count) {
      int64_t diff = (int64_t)fixed32[e->wght_idx] - (int64_t)e->axis_defs[e->wght_idx];
      if (diff > -((int64_t)32 << 16) && diff < ((int64_t)32 << 16)) {
        fixed32[e->wght_idx] = e->wght_ui_design;
        lifted = 1;
      }
    }
  } else {
    if (!pFT_Set_Var_Blend_Coords) return NULL;
    int16_t coords[MAX_VAR_AXES];
    memset(coords, 0, (size_t)count * sizeof(int16_t));
    int n = read_norm_coords(ctx, coords);
    if (n < 0 || n > count) return NULL;
    // In a browser's own UI process with ui_weight set (e.g. 500), lift Regular variable
    // UI fonts (wght near 0) to ui_weight while leaving Bold/Light instances untouched.
    if (ui_weight > 0 && regular_default && !e->is_icon && e->wght_idx >= 0 && e->wght_idx < count) {
      int cur = (e->wght_idx < n) ? coords[e->wght_idx] : 0;
      if (cur > -1024 && cur < 1024) {
        coords[e->wght_idx] = e->wght_ui_coord;
        lifted = 1;
      }
    }
    for (int i = 0; i < count; i++) fixed32[i] = (int32_t)coords[i] * 4;   // F2Dot14 -> 16.16
  }

  if (out_lifted) *out_lifted = lifted;
  VarFace *vf = (lifted && e->nodark.face) ? &e->nodark : &e->primary;
  // Always pass explicit coordinates for every axis of the face rather than calling
  // FT_Set_Var_*_Coordinates(face, 0, NULL). In FreeType's tt_set_mm_blend, (0, NULL)
  // clears face->doblend without zeroing blend->normalizedcoords, causing the next
  // non-zero call to hit FreeType's "unchanged" early exit and render the default weight.
  int all_default = 1;
  for (int i = 0; i < count; i++) {
    int32_t def = use_design ? e->axis_defs[i] : 0;
    if (fixed32[i] != def) { all_default = 0; break; }
  }
  if (vf->cur_ncoords < 0 && all_default) {
    vf->cur_ncoords = count;
    vf->cur_is_design = use_design;
    memcpy(vf->cur_coords, fixed32, (size_t)count * sizeof(int32_t));
    return vf;
  }
  if (count == vf->cur_ncoords && use_design == vf->cur_is_design &&
      !memcmp(fixed32, vf->cur_coords, (size_t)count * sizeof(int32_t)))
    return vf;
  FT_Fixed fixed[MAX_VAR_AXES];
  for (int i = 0; i < count; i++) fixed[i] = (FT_Fixed)fixed32[i];
  FT_Error err = use_design
      ? pFT_Set_Var_Design_Coords(vf->face, (FT_UInt)count, fixed)
      : pFT_Set_Var_Blend_Coords(vf->face, (FT_UInt)count, fixed);
  if (err != 0) return NULL;
  vf->cur_ncoords = count;
  vf->cur_is_design = use_design;
  vf->cur_cw = -1;
  vf->cur_ch = -1;
  memcpy(vf->cur_coords, fixed32, (size_t)count * sizeof(int32_t));
  return vf;
}

// ---- Locating SkFontationsScalerContext via SkScalerContext's LCD table ----
// pack4xHToMask() in SkScalerContext.cpp is the only code that reads Skia's compiled-in
// LCD filter table (uint32[36]). From it we find SkFontationsScalerContext::generateImage
// and its vtable before main() spawns any threads or engages seccomp. Any mismatch fails
// closed and leaves Skia untouched.
static const uint32_t LCD_STOCK[36] = {
  3, 11, 28, 51, 64, 57, 36, 16, 5, 1, 0, 0,
  0, 2, 8, 22, 43, 61, 61, 43, 22, 8, 2, 0,
  0, 0, 1, 5, 16, 36, 57, 64, 51, 28, 11, 3};

typedef void (*gen_metrics_fn)(void *, void *, const void *, void *);
typedef void (*gen_image_fn)(void *, const void *, void *);

static gen_metrics_fn orig_gen_metrics = NULL;
static gen_image_fn orig_gen_image = NULL;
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

// Piecewise-linear Adobe/FreeType stem darkening curve for hintless TrueType mode
// (HINT_NONE=1). FreeType's darkening-parameters x-values are scaled stem widths in
// 1/1000 px (~0.085 em nominal stem), and y-values are darkening amounts in 1/1000 px.
// Attenuated on bolder faces so Bold stays crisp and tapers to 0 at large sizes.
static FT_Pos compute_hintless_darken(double ppem, const int p[8], int weight_class,
                                      int has_mm, int wght_idx, const VarFace *vf) {
  int eff_w = weight_class;
  if (has_mm && wght_idx >= 0 && vf && wght_idx < vf->cur_ncoords) {
    if (vf->cur_is_design) {
      eff_w = (int)(((int64_t)vf->cur_coords[wght_idx] + 32768LL) >> 16);
    } else {
      // Positive normalized wght (0..16384) maps ~400..900; negative maps ~400..100.
      int16_t c = (int16_t)(vf->cur_coords[wght_idx] / 4);
      if (c > 0) eff_w = 400 + (int)((double)c * 500.0 / 16384.0);
      else if (c < 0) eff_w = 400 + (int)((double)c * 300.0 / 16384.0);
    }
  }
  if (eff_w >= 800) return 0;
  double w_att = (eff_w <= 400) ? 1.0 : (double)(800 - eff_w) / 400.0;
  double sp = ppem * 85.0;  // nominal 0.085 em stem width in 1/1000 px
  double amt = 0.0;
  if (sp <= (double)p[0]) {
    amt = (double)p[1];
  } else if (sp < (double)p[2]) {
    amt = (double)p[1] + ((double)(p[3] - p[1]) * (sp - (double)p[0])) / (double)(p[2] - p[0]);
  } else if (sp < (double)p[4]) {
    amt = (double)p[3] + ((double)(p[5] - p[3]) * (sp - (double)p[2])) / (double)(p[4] - p[2]);
  } else if (sp < (double)p[6]) {
    amt = (double)p[5] + ((double)(p[7] - p[5]) * (sp - (double)p[4])) / (double)(p[6] - p[4]);
  } else {
    amt = (double)p[7];
  }
  if (amt <= 0.0) return 0;
  // Convert 1/1000 px stem widening to 26.6 fixed-point FT_Outline_EmboldenXY strength.
  FT_Pos str = (FT_Pos)((amt / 1000.0) * 64.0 * w_att + 0.5);
  if (str < 0) str = 0;
  if (str > 40) str = 40;
  return str;
}

// Returns 1 on FreeType render, -1 on intentional passthrough (non-A8/stroked/rotated/
// bitmap/huge), or 0 on FreeType/ABI failure (counted as skia_fallback in ShimStatus).
static int ft_render_glyph_tls(ThreadFT *t, const uint8_t *ctx, const uint8_t *glyph,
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
  if (!__builtin_isfinite(pre_skx) || pre_skx < -16.0f || pre_skx > 16.0f) return -1;
  double sx = (double)tsz * (double)pre_sx * (double)m00;
  double sy = (double)tsz * (double)m11;
  if (!(sx >= 4.0 && sx <= 128.0 && sy >= 4.0 && sy <= 128.0)) return -1;

  const uint8_t *fdata;
  size_t flen;
  uint32_t ttc;
  if (!extract_font_ref(ctx, &fdata, &flen, &ttc)) return 0;

  FaceEntry *fe = get_face_tls(t, fdata, flen, ttc);
  if (!fe) return 0;
  int lifted = 0;
  VarFace *vf = apply_var_coords_locked(fe, ctx, &lifted);
  if (!vf || !vf->face) return 0;
  FT_Face face = vf->face;
  if (out_ui_lifted && (lifted || (!fe->is_icon && fe->ui_static_embolden && ui_weight > 400)))
    *out_ui_lifted = 1;

  uint32_t packed;
  memcpy(&packed, glyph + 0x2c, 4);
  uint16_t gid = (uint16_t)((packed >> 2) & 0xffffu);
  int subx = (int)(packed & 3u);
  int suby = (int)((packed >> 18) & 3u);

  unsigned hint = (flags >> 7) & 3u;
  FT_Int32 lflags = FT_LOAD_NO_BITMAP | FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH;
  int hintless_tt_darken = 0;
  int ui_nodark = lifted || fe->ui_swapped || (vf == &fe->nodark);
  if (fe->is_icon) {
    lflags |= FT_LOAD_NO_HINTING;
  } else if (ft_darken && ft_hint_none && !fe->ui_static_embolden) {
    lflags |= FT_LOAD_NO_HINTING;
    if (!ui_nodark && !fe->is_cff && !__atomic_load_n(&ft_has_tt_darken, __ATOMIC_ACQUIRE))
      hintless_tt_darken = 1;
  } else if (ft_darken || fe->ui_static_embolden) {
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
  if (vf->cur_cw != cw || vf->cur_ch != ch) {
    if (pFT_Set_Char_Size(face, cw, ch, 0, 0) != 0) {
      vf->cur_cw = -1;
      vf->cur_ch = -1;
      return 0;
    }
    vf->cur_cw = cw;
    vf->cur_ch = ch;
  }

  if (!vf->cur_xform_set || vf->cur_skx != pre_skx || vf->cur_subx != subx || vf->cur_suby != suby) {
    FT_Matrix mat = { 0x10000L, (FT_Fixed)(-pre_skx * 65536.0), 0, 0x10000L };
    FT_Vector delta = { (FT_Pos)(subx * 16), (FT_Pos)(-suby * 16) };
    pFT_Set_Transform(face, pre_skx != 0.0f ? &mat : NULL, &delta);
    vf->cur_skx = pre_skx;
    vf->cur_subx = subx;
    vf->cur_suby = suby;
    vf->cur_xform_set = 1;
  }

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
  } else if (hintless_tt_darken && pFT_Outline_EmboldenXY) {
    FT_Pos str = compute_hintless_darken(sy, darken_params, fe->weight_class,
                                         fe->has_mm, fe->wght_idx, vf);
    if (str > 0)
      pFT_Outline_EmboldenXY(slot + FT_SLOT_OUTLINE_OFF, str, str / 2);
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
  const uint8_t *lut = ft_identity_lut ? NULL : *(const uint8_t *const *)(ctx + 0x68);   // fPreBlend.fG
  if (lut && ((uintptr_t)lut < 0x10000 || (uintptr_t)lut >= ((uintptr_t)1 << 47))) lut = NULL;
  if (pitch == w && dst_stride == w) {
    size_t n = (size_t)w * (size_t)h;
    if (lut) {
      for (size_t i = 0; i < n; i++) dst[i] = lut[src[i]];
    } else {
      memcpy(dst, src, n);
    }
    return;
  }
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

  ThreadFT *tft = get_thread_ft();
  if (!tft) {
    if (shim_status) __atomic_fetch_add(&shim_status->skia_fallback, 1, __ATOMIC_RELAXED);
    return;
  }

  uint32_t packed;
  memcpy(&packed, (const uint8_t *)glyph + 0x2c, 4);

  int l = 0, t = 0, w = 0, h = 0, pitch = 0, have_adv = 0, ui_lifted = 0;
  float adv_x = 0.0f;
  const uint8_t *bm_buf = NULL, *fdata = NULL;
  size_t flen = 0;
  uint32_t ttc = 0;
  int ok = ft_render_glyph_tls(tft, (const uint8_t *)ctx, (const uint8_t *)glyph,
                               &l, &t, &w, &h, &adv_x, &have_adv, &bm_buf, &pitch,
                               &fdata, &flen, &ttc, &ui_lifted);
  if (ok == 1) {
    size_t bytes = (size_t)w * (size_t)h;
    if (bytes > 0 && bytes <= 262144 && bm_buf) {
      GlyphSlot *gs = &tft->glyphs[tft->glyph_next++ & (GLYPH_CACHE_N - 1)];
      if (bytes > gs->cap) {
        size_t ncap = bytes < 1024 ? 1024 : bytes;
        uint8_t *nb = realloc(gs->buf, ncap);
        if (nb) { gs->buf = nb; gs->cap = ncap; }
      }
      if (gs->buf && bytes <= gs->cap) {
        if (pitch == w) {
          memcpy(gs->buf, bm_buf, bytes);
        } else {
          for (int y = 0; y < h; y++) {
            const uint8_t *row = pitch >= 0 ? (bm_buf + (size_t)y * (size_t)pitch)
                                            : (bm_buf + (size_t)(h - 1 - y) * (size_t)(-pitch));
            memcpy(gs->buf + (size_t)y * (size_t)w, row, (size_t)w);
          }
        }
        gs->ctx = ctx;
        gs->fdata = fdata;
        gs->flen = flen;
        gs->rec_hash = scaler_rec_fingerprint((const uint8_t *)ctx);
        gs->ttc = ttc;
        gs->packed = packed;
        gs->w = (uint16_t)w;
        gs->h = (uint16_t)h;
        gs->ui_lifted = ui_lifted;
        gs->valid = 1;
      } else {
        gs->valid = 0;
      }
    }
  }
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

    ThreadFT *tft = get_thread_ft();
    if (!tft) {
      memset(img_buf, 0, (size_t)gw * (size_t)gh);
      return;
    }

    const uint8_t *fdata = NULL;
    size_t flen = 0;
    uint32_t ttc = 0;
    int have_ref = extract_font_ref((const uint8_t *)ctx, &fdata, &flen, &ttc);

    if (have_ref) {
      uint64_t rec_hash = scaler_rec_fingerprint((const uint8_t *)ctx);
      unsigned head = tft->glyph_next;
      for (unsigned step = 1; step <= GLYPH_CACHE_N; step++) {
        GlyphSlot *gs = &tft->glyphs[(head - step) & (GLYPH_CACHE_N - 1)];
        if (gs->valid && gs->packed == packed && gs->ctx == ctx &&
            gs->rec_hash == rec_hash && gs->w == gw && gs->h == gh &&
            gs->fdata == fdata && gs->flen == flen && gs->ttc == ttc) {
          copy_mask_with_preblend((uint8_t *)img_buf, gw, gs->buf, gw, gh, gw, (const uint8_t *)ctx);
          int lifted = gs->ui_lifted;
          gs->valid = 0;
          if (shim_status) {
            __atomic_fetch_add(&shim_status->ft_glyphs, 1, __ATOMIC_RELAXED);
            if (lifted) __atomic_fetch_add(&shim_status->ui_var_glyphs, 1, __ATOMIC_RELAXED);
          }
          if (shim_debug) {
            static int logged = 0;
            if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
              fprintf(stderr, "[fontlab-shim] first FT glyph rendered pid=%d %ux%u\n", (int)getpid(), gw, gh);
          }
          return;
        }
      }
    }
    int l = 0, t = 0, w = 0, h = 0, pitch = 0, ui_lifted = 0;
    const uint8_t *bm_buf = NULL;
    int ok = ft_render_glyph_tls(tft, (const uint8_t *)ctx, (const uint8_t *)glyph,
                                 &l, &t, &w, &h, NULL, NULL, &bm_buf, &pitch,
                                 NULL, NULL, NULL, &ui_lifted);
    if (ok == 1 && w == (int)gw && h == (int)gh && bm_buf) {
      copy_mask_with_preblend((uint8_t *)img_buf, gw, bm_buf, gw, gh, pitch, (const uint8_t *)ctx);
      if (shim_status) {
        __atomic_fetch_add(&shim_status->ft_glyphs, 1, __ATOMIC_RELAXED);
        if (ui_lifted) __atomic_fetch_add(&shim_status->ui_var_glyphs, 1, __ATOMIC_RELAXED);
      }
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
      return;
    }
    memset(img_buf, 0, (size_t)gw * (size_t)gh);
    return;
  }
  gen_image_fn orig = __atomic_load_n(&orig_gen_image, __ATOMIC_ACQUIRE);
  orig(ctx, glyph, img_buf);
}

static int has_endbr64(const uint8_t *p) {
  return p[0] == 0xf3 && p[1] == 0x0f && p[2] == 0x1e && p[3] == 0xfa;
}

// Decode only safe, position-independent x86-64 prologue instructions. Returns total
// instruction-aligned byte count >= 14 (or >= 18 when fn starts with endbr64, so endbr64
// stays intact for hardware Intel CET/IBT), or 0 if any instruction is unrecognized.
static size_t safe_prologue_len(const uint8_t *p) {
  size_t need = has_endbr64(p) ? 18 : 14;
  size_t off = 0;
  while (off < need && off < 52) {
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
  return (off >= need && off <= 52) ? off : 0;
}

// Allocate a trampoline page preferably within +/-2 GiB of near_addr so the trampoline
// can return via a direct 5-byte `jmp rel32` (never triggering Intel CET/IBT on fn+plen).
static uint8_t *alloc_trampoline_page(uintptr_t near_addr, size_t pg) {
  static const intptr_t deltas[] = {
    -0x2000000L, 0x2000000L, -0x10000000L, 0x10000000L, -0x40000000L, 0x40000000L
  };
  uintptr_t mask = ~(uintptr_t)(pg - 1);
  for (size_t i = 0; i < sizeof deltas / sizeof deltas[0]; i++) {
    intptr_t cand = (intptr_t)(near_addr & mask) + deltas[i];
    if (cand < 0x10000L) continue;
    void *p = mmap((void *)(uintptr_t)cand, pg, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) continue;
    intptr_t diff = (intptr_t)near_addr - (intptr_t)((uintptr_t)p + 64);
    if (diff >= -0x7f000000L && diff <= 0x7f000000L) return (uint8_t *)p;
    munmap(p, pg);
  }
  void *p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? NULL : (uint8_t *)p;
}

static void *install_trampoline(uint8_t *fn, void *hook, void **orig_out) {
  size_t patch_off = has_endbr64(fn) ? 4 : 0;
  size_t plen = safe_prologue_len(fn);
  if (!plen || plen < patch_off + 14) return NULL;
  long pg = sysconf(_SC_PAGESIZE);
  if (pg <= 0) return NULL;
  uintptr_t ret_addr = (uintptr_t)fn + plen;
  uint8_t *tramp = alloc_trampoline_page(ret_addr, (size_t)pg);
  if (!tramp) return NULL;
  // Copy fn[0..plen] verbatim (preserves endbr64 at tramp[0..3] for indirect orig() calls).
  memcpy(tramp, fn, plen);
  intptr_t rel = (intptr_t)ret_addr - (intptr_t)((uintptr_t)(tramp + plen + 5));
  if (rel >= INT32_MIN && rel <= INT32_MAX) {
    int32_t disp = (int32_t)rel;
    tramp[plen] = 0xe9;
    memcpy(tramp + plen + 1, &disp, 4);
  } else if (has_endbr64(fn)) {
    // Fail closed rather than emitting an indirect jmp to mid-function ret_addr (no endbr64),
    // which would raise #CP on hardware Intel CET/IBT.
    munmap(tramp, (size_t)pg);
    return NULL;
  } else {
    tramp[plen]     = 0xff;
    tramp[plen + 1] = 0x25;
    memset(tramp + plen + 2, 0, 4);
    memcpy(tramp + plen + 6, &ret_addr, 8);
  }
  if (mprotect(tramp, (size_t)pg, PROT_READ | PROT_EXEC)) {
    munmap(tramp, (size_t)pg);
    return NULL;
  }
  __builtin___clear_cache((char *)tramp, (char *)tramp + pg);
  uint8_t *dst = fn + patch_off;
  size_t dst_len = plen - patch_off;
  uintptr_t pa = (uintptr_t)dst & ~(uintptr_t)(pg - 1);
  uintptr_t pe = ((uintptr_t)dst + dst_len + (uintptr_t)pg - 1) & ~(uintptr_t)(pg - 1);
  if (mprotect((void *)pa, pe - pa, PROT_READ | PROT_WRITE)) {
    munmap(tramp, (size_t)pg);
    return NULL;
  }
  // Publish the trampoline before patching fn so concurrent threads never observe NULL.
  if (orig_out) __atomic_store_n(orig_out, (void *)tramp, __ATOMIC_RELEASE);
  // Leave fn[0..3] (endbr64) intact when present; patch the 14-byte jump at fn + patch_off.
  uintptr_t hook_addr = (uintptr_t)hook;
  uint8_t patch[14];
  patch[0] = 0xff;
  patch[1] = 0x25;
  memset(patch + 2, 0, 4);
  memcpy(patch + 6, &hook_addr, 8);
  memcpy(dst + 8, patch + 8, 6);
  for (size_t i = 14; i < dst_len; i++) dst[i] = 0x90;
  if (((uintptr_t)dst & 7) == 0) {
    uint64_t head;
    memcpy(&head, patch, 8);
    __atomic_store_n((uint64_t *)dst, head, __ATOMIC_RELEASE);
  } else {
    memcpy(dst, patch, 8);
    __atomic_thread_fence(__ATOMIC_RELEASE);
  }
  __builtin___clear_cache((char *)dst, (char *)dst + dst_len);
  (void)mprotect((void *)pa, pe - pa, PROT_READ | PROT_EXEC);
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

// Thread-safe layout detector: writes detected offsets into out-params.
// Returns 1 if fBridgeFontRef was positively identified, 0 otherwise (fail closed).
static int detect_ctx_offsets_into(const uint8_t *gm, uintptr_t exec_s, uintptr_t exec_e,
                                   size_t *bref_out, size_t *ncoords_out,
                                   int *layout_out, size_t *nc_base_out) {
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
  *bref_out = found_bref;
  *layout_out = NC_LAYOUT_ENUM_V1;
  *nc_base_out = 0;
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
    if (off >= 0x10 && valid_nc_base(NC_LAYOUT_SMALLVEC, (size_t)(off - 0x10))) {
      *ncoords_out = (size_t)d;
      *layout_out = NC_LAYOUT_SMALLVEC;
      *nc_base_out = (size_t)(off - 0x10);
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
        if (off >= 0x10 && valid_nc_base(NC_LAYOUT_SMALLVEC, (size_t)(off - 0x10))) {
          *ncoords_out = (size_t)d;
          *layout_out = NC_LAYOUT_SMALLVEC;
          *nc_base_out = (size_t)(off - 0x10);
          return 1;
        }
        break;
      }
    }
  }
  *ncoords_out = best_nc ? best_nc : (found_bref + 8);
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
    size_t bref = 0, ncoords = 0, nc_base = 0;
    int nc_layout = NC_LAYOUT_ENUM_V1;
    if (gm >= exec_s && exec_e - gm >= 220 && gi >= exec_s && exec_e - gi >= 128 &&
        looks_like_fontations_gen_image((const uint8_t *)gi) &&
        safe_prologue_len((const uint8_t *)gm) && safe_prologue_len((const uint8_t *)gi) &&
        detect_ctx_offsets_into((const uint8_t *)gm, exec_s, exec_e, &bref, &ncoords, &nc_layout, &nc_base)) {
      ctx_bref_off = bref;
      ctx_ncoords_off = ncoords;
      ctx_nc_layout = nc_layout;
      ctx_nc_base = nc_base;
      // Patch generateImage first: harmless if generateMetrics fails (no glyph gets tagged).
      void *gi_tramp = install_trampoline((uint8_t *)gi, (void *)&hook_gen_image, (void **)&orig_gen_image);
      void *gm_tramp = gi_tramp
          ? install_trampoline((uint8_t *)gm, (void *)&hook_gen_metrics, (void **)&orig_gen_metrics)
          : NULL;
      if (gi_tramp && gm_tramp) {
        __atomic_store_n(&hook_attempted, 1, __ATOMIC_RELEASE);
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

// Walk backwards from pc inside [exec_start, exec_end) to find the enclosing function's
// `push %rbp; mov %rsp, %rbp`, aligned to 16 bytes and preceded by padding (int3/nop/ret) or
// by a 5-byte `jmp rel32` tail call that ends exactly there (VS Code 1.151's generateImage).
static uint8_t *find_enclosing_prologue(uintptr_t exec_start, uintptr_t exec_end, uintptr_t pc) {
  uintptr_t lo = (pc > exec_start + 16384) ? pc - 16384 : exec_start;
  for (uintptr_t a = pc & ~(uintptr_t)15; a > lo; a -= 16) {
    if (a < exec_start + 5) break;       // p[-5] must stay inside the segment
    if (a > exec_end || exec_end - a < 8) continue;  // p[0..7] must stay inside the segment
    const uint8_t *p = (const uint8_t *)a;
    if (p[-1] != 0xcc && p[-1] != 0x90 && p[-1] != 0xc3 && p[-5] != 0xe9) continue;
    if (p[0] == 0x55 && p[1] == 0x48 && p[2] == 0x89 && p[3] == 0xe5)
      return (uint8_t *)a;
    if (p[0] == 0xf3 && p[1] == 0x0f && p[2] == 0x1e && p[3] == 0xfa &&
        p[4] == 0x55 && p[5] == 0x48 && p[6] == 0x89 && p[7] == 0xe5)
      return (uint8_t *)a;
  }
  return NULL;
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

// ---- Per-binary RVA offset cache ($XDG_CACHE_HOME/fontlab/shim-cache) ----
// A Chromium/Electron/CEF binary's Skia RVAs never change until the binary is updated.
// Caching the verified RVAs keyed by ELF NT_GNU_BUILD_ID (fallback: stat fingerprint)
// lets browser, zygote, renderer, and GPU processes hook Skia in ~30us (touching 3 pages)
// instead of scanning 200-300MB of .rodata/.text on every launch.
#define SHIM_CACHE_MAGIC "FLSC"
#define SHIM_CACHE_VERSION 1
#define SHIM_ID_BUILD_ID 1
#define SHIM_ID_STAT     2

typedef struct {
  char     magic[4];
  uint32_t version;
  uint8_t  id_kind;
  uint8_t  id_len;
  uint8_t  hop;
  uint8_t  nc_layout;
  uint16_t bref_off;
  uint16_t ncoords_off;
  uint16_t nc_base;
  uint16_t reserved;
  uint64_t exec_size;
  uint64_t gm_rva;
  uint64_t gi_rva;
  uint64_t vtbl_rva;
  uint8_t  id[32];
} ShimCacheEntry;

typedef struct {
  uint8_t kind;
  uint8_t len;
  uint8_t bytes[32];
} ObjIdentity;

static int parse_gnu_build_id(const uint8_t *note, size_t nlen, ObjIdentity *out) {
  size_t off = 0;
  while (off + 12 <= nlen) {
    uint32_t namesz, descsz, type;
    memcpy(&namesz, note + off, 4);
    memcpy(&descsz, note + off + 4, 4);
    memcpy(&type,   note + off + 8, 4);
    off += 12;
    size_t n_pad = ((size_t)namesz + 3u) & ~(size_t)3u;
    size_t d_pad = ((size_t)descsz + 3u) & ~(size_t)3u;
    if (n_pad > nlen - off) break;
    const uint8_t *name = note + off;
    off += n_pad;
    if (d_pad > nlen - off) break;
    const uint8_t *desc = note + off;
    off += d_pad;
    if (type == NT_GNU_BUILD_ID && namesz == 4 && !memcmp(name, "GNU", 4) &&
        descsz >= 8 && descsz <= sizeof out->bytes) {
      out->kind = SHIM_ID_BUILD_ID;
      out->len = (uint8_t)descsz;
      memset(out->bytes, 0, sizeof out->bytes);
      memcpy(out->bytes, desc, descsz);
      return 1;
    }
  }
  return 0;
}

static int make_stat_identity(const char *path, ObjIdentity *out) {
  struct stat st;
  if (stat(path, &st) != 0) return 0;
  uint64_t vals[4] = {
    (uint64_t)st.st_ino, (uint64_t)st.st_size,
    (uint64_t)st.st_mtim.tv_sec, (uint64_t)st.st_mtim.tv_nsec
  };
  out->kind = SHIM_ID_STAT;
  out->len = 32;
  memcpy(out->bytes, vals, 32);
  return 1;
}

static int extract_identity_mem(const struct dl_phdr_info *info, ObjIdentity *out) {
  memset(out, 0, sizeof *out);
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_NOTE || ph->p_filesz < 16 || ph->p_filesz > 65536) continue;
    uintptr_t na = info->dlpi_addr + ph->p_vaddr;
    uintptr_t ne = na + ph->p_filesz;
    int mapped = 0;
    for (int j = 0; j < info->dlpi_phnum; j++) {
      const ElfW(Phdr) *lp = &info->dlpi_phdr[j];
      if (lp->p_type != PT_LOAD || !(lp->p_flags & PF_R)) continue;
      uintptr_t la = info->dlpi_addr + lp->p_vaddr;
      if (na >= la && ne <= la + lp->p_filesz) { mapped = 1; break; }
    }
    if (mapped && parse_gnu_build_id((const uint8_t *)na, (size_t)ph->p_filesz, out))
      return 1;
  }
  const char *p = (info->dlpi_name && *info->dlpi_name) ? info->dlpi_name : "/proc/self/exe";
  return make_stat_identity(p, out);
}

static int extract_identity_elf(const uint8_t *base, size_t fsz, const Elf64_Ehdr *eh,
                                const char *path, ObjIdentity *out) {
  memset(out, 0, sizeof *out);
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_NOTE || ph->p_filesz < 16 || ph->p_filesz > 65536 ||
        ph->p_offset > fsz || ph->p_filesz > fsz - ph->p_offset) continue;
    if (parse_gnu_build_id(base + ph->p_offset, (size_t)ph->p_filesz, out))
      return 1;
  }
  return make_stat_identity(path, out);
}

static int shim_cache_dir(char *out, size_t cap) {
  const char *no = getenv("FONTLAB_NO_SHIM_CACHE");
  if (no && *no && *no != '0') return -1;
  const char *ov = getenv("FONTLAB_SHIM_CACHE_DIR");
  if (ov && *ov) {
    if (ov[0] != '/') return -1;
    return snprintf(out, cap, "%s", ov);
  }
  const char *xdg = getenv("XDG_CACHE_HOME");
  if (xdg && xdg[0] == '/')
    return snprintf(out, cap, "%s/fontlab/shim-cache", xdg);
  const char *home = getenv("HOME");
  if (home && *home)
    return snprintf(out, cap, "%s/.cache/fontlab/shim-cache", home);
  return -1;
}

static int shim_cache_path(const ObjIdentity *id, char *dir_out, size_t dir_cap,
                           char *file_out, size_t file_cap) {
  if (!id || !id->kind || !id->len) return 0;
  int dn = shim_cache_dir(dir_out, dir_cap);
  if (dn <= 0 || (size_t)dn >= dir_cap) return 0;
  uint64_t h = 14695981039346656037ULL ^ (uint64_t)id->kind;
  for (uint8_t i = 0; i < id->len; i++) h = (h ^ id->bytes[i]) * 1099511628211ULL;
  int fn = snprintf(file_out, file_cap, "%s/v%u-%016llx.bin", dir_out,
                    (unsigned)SHIM_CACHE_VERSION, (unsigned long long)h);
  return fn > 0 && (size_t)fn < file_cap;
}

static int read_shim_cache(const ObjIdentity *id, uint64_t exec_size, ShimCacheEntry *out) {
  char dir[512], path[576];
  if (!shim_cache_path(id, dir, sizeof dir, path, sizeof path)) return 0;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ShimCacheEntry ent;
  ssize_t nr = read(fd, &ent, sizeof ent);
  close(fd);
  if (nr != (ssize_t)sizeof ent) return 0;
  if (memcmp(ent.magic, SHIM_CACHE_MAGIC, 4) != 0 || ent.version != SHIM_CACHE_VERSION) return 0;
  if (ent.id_kind != id->kind || ent.id_len != id->len || ent.exec_size != exec_size) return 0;
  if (memcmp(ent.id, id->bytes, id->len) != 0) return 0;
  if (ent.hop < 1 || ent.hop > 3 || ent.nc_layout > NC_LAYOUT_SMALLVEC) return 0;
  if (!valid_nc_base(ent.nc_layout, ent.nc_base) || ent.reserved != 0) return 0;
  if (ent.bref_off < 0x70 || ent.bref_off > 0x180 || (ent.bref_off & 7) != 0) return 0;
  if (ent.ncoords_off <= ent.bref_off || ent.ncoords_off > ent.bref_off + 32 || (ent.ncoords_off & 7) != 0)
    return 0;
  *out = ent;
  return 1;
}

static void write_shim_cache_vals(const ObjIdentity *id, uint64_t exec_size, uint8_t hop,
                                  uint64_t gm_rva, uint64_t gi_rva, uint64_t vtbl_rva,
                                  size_t bref_off, size_t ncoords_off,
                                  int nc_layout, size_t nc_base) {
  char dir[512], path[576], tmp[600];
  if (!shim_cache_path(id, dir, sizeof dir, path, sizeof path)) return;
  // Create parent dir (e.g. ~/.cache/fontlab) and cache dir; ignore EEXIST.
  char *slash = strrchr(dir, '/');
  if (slash && slash > dir) {
    *slash = 0;
    (void)mkdir(dir, 0700);
    *slash = '/';
  }
  if (mkdir(dir, 0700) != 0 && errno != EEXIST) return;
  int tn = snprintf(tmp, sizeof tmp, "%s/.tmp-%d-%lu.bin", dir, (int)getpid(),
                    (unsigned long)pthread_self());
  if (tn <= 0 || (size_t)tn >= sizeof tmp) return;
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return;
  ShimCacheEntry ent;
  memset(&ent, 0, sizeof ent);
  memcpy(ent.magic, SHIM_CACHE_MAGIC, 4);
  ent.version = SHIM_CACHE_VERSION;
  ent.id_kind = id->kind;
  ent.id_len = id->len;
  ent.hop = hop;
  ent.nc_layout = (uint8_t)nc_layout;
  ent.bref_off = (uint16_t)bref_off;
  ent.ncoords_off = (uint16_t)ncoords_off;
  ent.nc_base = (uint16_t)nc_base;
  ent.exec_size = exec_size;
  ent.gm_rva = gm_rva;
  ent.gi_rva = gi_rva;
  ent.vtbl_rva = vtbl_rva;
  memcpy(ent.id, id->bytes, id->len);
  ssize_t nw = write(fd, &ent, sizeof ent);
  close(fd);
  if (nw != (ssize_t)sizeof ent || rename(tmp, path) != 0) unlink(tmp);
}

static void write_shim_cache(const ObjIdentity *id, uint64_t exec_size, uint8_t hop,
                             uint64_t gm_rva, uint64_t gi_rva, uint64_t vtbl_rva) {
  write_shim_cache_vals(id, exec_size, hop, gm_rva, gi_rva, vtbl_rva,
                        ctx_bref_off, ctx_ncoords_off, ctx_nc_layout, ctx_nc_base);
}

// Fast AVX2/scalar scan for LCD_STOCK in a PF_R-only segment [start, end] (4-byte aligned).
static int cpu_has_avx2(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v < 0) {
    v = __builtin_cpu_supports("avx2") ? 1 : 0;
    __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
  }
  return v;
}

__attribute__((target("avx2")))
static void scan_lcd_range_avx2(uintptr_t start, uintptr_t end, uintptr_t va_delta,
                                uintptr_t *hit_va_out, int *hits_out) {
  const __m256i v3 = _mm256_set1_epi32(3);
  const uint8_t *p = (const uint8_t *)start;
  size_t total = (size_t)(end - start) + 4;
  size_t off = 0;
  for (; off + 32 <= total; off += 32) {
    __m256i v = _mm256_loadu_si256((const __m256i *)(p + off));
    unsigned mask = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(v, v3)));
    while (mask) {
      unsigned lane = (unsigned)__builtin_ctz(mask);
      mask &= mask - 1;
      uintptr_t addr = start + off + (size_t)lane * 4;
      if (addr > end) break;
      const uint32_t *w = (const uint32_t *)addr;
      if (w[1] == 11 && w[2] == 28 && !memcmp(w, LCD_STOCK, sizeof LCD_STOCK)) {
        *hit_va_out = addr + va_delta;
        (*hits_out)++;
      }
    }
  }
  for (uintptr_t addr = start + off; addr <= end; addr += 4) {
    const uint32_t *w = (const uint32_t *)addr;
    if (w[0] == 3 && w[1] == 11 && w[2] == 28 && !memcmp(w, LCD_STOCK, sizeof LCD_STOCK)) {
      *hit_va_out = addr + va_delta;
      (*hits_out)++;
    }
  }
}

static void scan_lcd_range(uintptr_t start, uintptr_t end, uintptr_t va_delta,
                           uintptr_t *hit_va_out, int *hits_out) {
  if (end < start) return;
  if (cpu_has_avx2()) {
    scan_lcd_range_avx2(start, end, va_delta, hit_va_out, hits_out);
    return;
  }
  for (const uint32_t *w = (const uint32_t *)start; (uintptr_t)w <= end; w++) {
    if (w[0] == 3 && w[1] == 11 && w[2] == 28 && !memcmp(w, LCD_STOCK, sizeof LCD_STOCK)) {
      *hit_va_out = (uintptr_t)w + va_delta;
      (*hits_out)++;
    }
  }
}

// ---- Top-down Fontations::generateImage discovery + downward callee verification ----
// Instead of scanning 200-250MB of .text up to 4 times bottom-up from LCD_STOCK, scan .text
// once with AVX2/SSE2 for the distinctive extraBits==1 check of SkFontationsScalerContext::
// generateImage and walk 1..3 hops of outgoing call/jmp targets (~2KB of code) to prove it
// reaches an LEA of lcd_va. Cuts cold-cache discovery from ~60-170ms down to ~5-12ms.
static size_t approx_fn_len(const uint8_t *eb, size_t efsz, size_t fn_off, size_t max_bytes) {
  size_t lim = fn_off + max_bytes;
  if (lim > efsz) lim = efsz;
  for (size_t off = (fn_off + 31) & ~(size_t)15; off + 8 <= lim; off += 16) {
    const uint8_t *p = eb + off;
    if (p[-1] != 0xcc && p[-1] != 0x90 && p[-1] != 0xc3 && p[-5] != 0xe9) continue;
    if ((p[0] == 0x55 && p[1] == 0x48 && p[2] == 0x89 && p[3] == 0xe5) ||
        (p[0] == 0xf3 && p[1] == 0x0f && p[2] == 0x1e && p[3] == 0xfa &&
         p[4] == 0x55 && p[5] == 0x48 && p[6] == 0x89 && p[7] == 0xe5))
      return off - fn_off;
  }
  return lim - fn_off;
}

static int fn_refs_lcd(const uint8_t *eb, size_t efsz, uintptr_t eva,
                       size_t fn_off, size_t fn_len, uintptr_t lcd_va) {
  size_t end = fn_off + fn_len;
  if (end > efsz) end = efsz;
  for (size_t i = fn_off; i + 7 <= end; i++) {
    uint8_t b0 = eb[i];
    if ((b0 != 0x48 && b0 != 0x4c) || eb[i + 1] != 0x8d || (eb[i + 2] & 0xc7) != 0x05) continue;
    int32_t disp;
    memcpy(&disp, eb + i + 3, 4);
    if ((uintptr_t)(eva + i + 7 + (intptr_t)disp) == lcd_va) return 1;
  }
  return 0;
}

static int reaches_lcd_downward(const uint8_t *eb, size_t efsz, uintptr_t eva,
                                size_t start_off, uintptr_t lcd_va) {
  size_t cur[64], next[64], seen[128];
  int ncur = 0, nseen = 0;
  cur[ncur++] = start_off;
  seen[nseen++] = start_off;
  for (int hop = 1; hop <= 3 && ncur > 0; hop++) {
    int nnext = 0;
    for (int ci = 0; ci < ncur; ci++) {
      size_t foff = cur[ci];
      size_t flen = approx_fn_len(eb, efsz, foff, 4096);
      size_t end = foff + flen;
      if (end > efsz) end = efsz;
      for (size_t i = foff; i + 5 <= end; i++) {
        uint8_t op = eb[i];
        if (op != 0xe8 && op != 0xe9) continue;
        int32_t disp;
        memcpy(&disp, eb + i + 1, 4);
        int64_t t_off = (int64_t)i + 5 + (int64_t)disp;
        if (t_off < 0 || (size_t)t_off + 16 > efsz || ((size_t)t_off & 15) != 0) continue;
        size_t toff = (size_t)t_off;
        const uint8_t *tp = eb + toff;
        int is_pro = (tp[0] == 0x55 && tp[1] == 0x48 && tp[2] == 0x89 && tp[3] == 0xe5) ||
                     (tp[0] == 0xf3 && tp[1] == 0x0f && tp[2] == 0x1e && tp[3] == 0xfa);
        if (!is_pro) continue;
        int dup = 0;
        for (int s = 0; s < nseen; s++) if (seen[s] == toff) { dup = 1; break; }
        if (dup) continue;
        if (nseen < 128) seen[nseen++] = toff;
        size_t tlen = approx_fn_len(eb, efsz, toff, 8192);
        if (fn_refs_lcd(eb, efsz, eva, toff, tlen, lcd_va)) return hop;
        if (nnext < 64) next[nnext++] = toff;
      }
    }
    memcpy(cur, next, (size_t)nnext * sizeof cur[0]);
    ncur = nnext;
  }
  return 0;
}

typedef int (*topdown_accept_fn)(const uint8_t *caller, size_t foff, int hop, void *user);

static int check_topdown_pos(const uint8_t *eb, size_t efsz, uintptr_t eva, uintptr_t lcd_va,
                             size_t pos, size_t *seen_fn, int *nseen_fn,
                             topdown_accept_fn accept, void *user) {
  int ok = (pos >= 3 && eb[pos - 3] == 0x0f && eb[pos - 2] == 0xb7 && (eb[pos - 1] & 0xc7) == 0x46) ||
           (pos >= 3 && pos + 1 < efsz && eb[pos - 3] == 0x66 && eb[pos - 2] == 0x83 &&
            eb[pos - 1] == 0x7e && eb[pos + 1] == 0x01);
  if (!ok) return 0;
  uintptr_t eb_start = (uintptr_t)eb;
  uint8_t *pro = find_enclosing_prologue(eb_start, eb_start + efsz, eb_start + pos);
  if (!pro) return 0;
  size_t foff = (size_t)(pro - eb);
  if (foff + 128 > efsz || pos - foff >= 128) return 0;
  for (int s = 0; s < *nseen_fn; s++) if (seen_fn[s] == foff) return 0;
  if (*nseen_fn < 64) seen_fn[(*nseen_fn)++] = foff;
  if (!looks_like_fontations_gen_image(pro)) return 0;
  int hop = reaches_lcd_downward(eb, efsz, eva, foff, lcd_va);
  if (hop > 0 && accept(pro, foff, hop, user)) return 1;
  return 0;
}

__attribute__((target("avx2")))
static int scan_gen_img_topdown_avx2(const uint8_t *eb, size_t efsz, uintptr_t eva,
                                     uintptr_t lcd_va, topdown_accept_fn accept, void *user) {
  const __m256i v2a = _mm256_set1_epi8(0x2a);
  const __m256i vb7 = _mm256_set1_epi8((char)0xb7);
  const __m256i v01 = _mm256_set1_epi8(0x01);
  size_t seen_fn[64];
  int nseen_fn = 0;
  size_t i = 3;
  for (; i + 33 <= efsz; i += 32) {
    __m256i v_cur = _mm256_loadu_si256((const __m256i *)(eb + i));
    __m256i m2a = _mm256_cmpeq_epi8(v_cur, v2a);
    if (_mm256_testz_si256(m2a, m2a)) continue;
    __m256i v_p2 = _mm256_loadu_si256((const __m256i *)(eb + i - 2));
    __m256i v_n1 = _mm256_loadu_si256((const __m256i *)(eb + i + 1));
    __m256i cond = _mm256_and_si256(m2a, _mm256_or_si256(_mm256_cmpeq_epi8(v_p2, vb7),
                                                         _mm256_cmpeq_epi8(v_n1, v01)));
    unsigned mask = (unsigned)_mm256_movemask_epi8(cond);
    while (mask) {
      unsigned bit = (unsigned)__builtin_ctz(mask);
      mask &= mask - 1;
      if (check_topdown_pos(eb, efsz, eva, lcd_va, i + bit, seen_fn, &nseen_fn, accept, user))
        return 1;
    }
  }
  for (; i + 1 < efsz; i++) {
    if (eb[i] == 0x2a && check_topdown_pos(eb, efsz, eva, lcd_va, i, seen_fn, &nseen_fn, accept, user))
      return 1;
  }
  return 0;
}

static int scan_gen_img_topdown(const uint8_t *eb, size_t efsz, uintptr_t eva,
                                uintptr_t lcd_va, topdown_accept_fn accept, void *user) {
  if (efsz < 128) return 0;
  if (cpu_has_avx2())
    return scan_gen_img_topdown_avx2(eb, efsz, eva, lcd_va, accept, user);
  const __m128i v2a = _mm_set1_epi8(0x2a);
  const __m128i vb7 = _mm_set1_epi8((char)0xb7);
  const __m128i v01 = _mm_set1_epi8(0x01);
  size_t seen_fn[64];
  int nseen_fn = 0;
  size_t i = 3;
  for (; i + 17 <= efsz; i += 16) {
    __m128i v_cur = _mm_loadu_si128((const __m128i *)(eb + i));
    __m128i m2a = _mm_cmpeq_epi8(v_cur, v2a);
    unsigned m_any = (unsigned)_mm_movemask_epi8(m2a);
    if (!m_any) continue;
    __m128i v_p2 = _mm_loadu_si128((const __m128i *)(eb + i - 2));
    __m128i v_n1 = _mm_loadu_si128((const __m128i *)(eb + i + 1));
    __m128i cond = _mm_and_si128(m2a, _mm_or_si128(_mm_cmpeq_epi8(v_p2, vb7),
                                                   _mm_cmpeq_epi8(v_n1, v01)));
    unsigned mask = (unsigned)_mm_movemask_epi8(cond);
    while (mask) {
      unsigned bit = (unsigned)__builtin_ctz(mask);
      mask &= mask - 1;
      if (check_topdown_pos(eb, efsz, eva, lcd_va, i + bit, seen_fn, &nseen_fn, accept, user))
        return 1;
    }
  }
  for (; i + 1 < efsz; i++) {
    if (eb[i] == 0x2a && check_topdown_pos(eb, efsz, eva, lcd_va, i, seen_fn, &nseen_fn, accept, user))
      return 1;
  }
  return 0;
}

// Fast SSE2-accelerated scan for RIP-relative LEA referencing lcd_va in [b, b + len).
// Returns the unique enclosing function prologue, or NULL if 0 or >1 functions match.
static uint8_t *scan_lea_lcd(const uint8_t *b, size_t len, uintptr_t base_va,
                             uintptr_t lcd_va, int *hits_out) {
  uintptr_t b_start = (uintptr_t)b;
  uint8_t *fn = NULL;
  int fn_hits = 0;
  const __m128i vmask_rex = _mm_set1_epi8((char)0xfb);
  const __m128i vrex = _mm_set1_epi8((char)0x48);
  const __m128i v8d = _mm_set1_epi8((char)0x8d);
  size_t i = 0;
  for (; i + 17 <= len; i += 16) {
    __m128i v0 = _mm_loadu_si128((const __m128i *)(b + i));
    __m128i v1 = _mm_loadu_si128((const __m128i *)(b + i + 1));
    __m128i eq0 = _mm_cmpeq_epi8(_mm_and_si128(v0, vmask_rex), vrex);
    __m128i eq1 = _mm_cmpeq_epi8(v1, v8d);
    unsigned mask = (unsigned)_mm_movemask_epi8(_mm_and_si128(eq0, eq1));
    while (mask) {
      unsigned bit = (unsigned)__builtin_ctz(mask);
      mask &= mask - 1;
      size_t pos = i + bit;
      if (pos + 7 > len) break;
      if ((b[pos + 2] & 0xc7) != 0x05) continue;
      int32_t disp;
      memcpy(&disp, b + pos + 3, 4);
      if ((uintptr_t)(base_va + pos + 7 + (intptr_t)disp) == lcd_va) {
        uint8_t *cand = find_enclosing_prologue(b_start, b_start + len, b_start + pos);
        if (cand && cand != fn) {
          fn = cand;
          fn_hits++;
        }
      }
    }
  }
  for (; i + 7 <= len; i++) {
    uint8_t b0 = b[i];
    if ((b0 != 0x48 && b0 != 0x4c) || b[i + 1] != 0x8d || (b[i + 2] & 0xc7) != 0x05) continue;
    int32_t disp;
    memcpy(&disp, b + i + 3, 4);
    if ((uintptr_t)(base_va + i + 7 + (intptr_t)disp) == lcd_va) {
      uint8_t *cand = find_enclosing_prologue(b_start, b_start + len, b_start + i);
      if (cand && cand != fn) {
        fn = cand;
        fn_hits++;
      }
    }
  }
  if (hits_out) *hits_out = fn_hits;
  return fn_hits == 1 ? fn : NULL;
}

struct skia_scan {
  uint32_t *hit;
  uintptr_t dlpi_addr;
  uintptr_t exec_start, exec_end;   // largest executable segment of that object
  uintptr_t lo, hi;                 // whole mapped image of that object
  uintptr_t data_s[8], data_e[8];   // non-exec readable PT_LOAD segments (for vtable lookup)
  int ndata;
  ObjIdentity id;
};

#define MAX_SKIA_CANDS 4
struct skia_scan_list {
  struct skia_scan cands[MAX_SKIA_CANDS];
  int ncands;
  int hooked_from_cache;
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

static int hook_fontations_cached(uintptr_t dlpi_addr, uintptr_t ex_s, uintptr_t ex_e,
                                  const uintptr_t *data_s, const uintptr_t *data_e, int ndata,
                                  const ShimCacheEntry *ent) {
  if (__atomic_load_n(&fontations_vtbl, __ATOMIC_ACQUIRE)) return 1;
  if (__atomic_load_n(&hook_attempted, __ATOMIC_ACQUIRE)) return 0;
  if (ex_e <= ex_s || ex_e - ex_s < 220) return 0;
  if (ent->gm_rva > UINTPTR_MAX - dlpi_addr || ent->gi_rva > UINTPTR_MAX - dlpi_addr ||
      ent->vtbl_rva > UINTPTR_MAX - dlpi_addr) return 0;
  uintptr_t gm = dlpi_addr + (uintptr_t)ent->gm_rva;
  uintptr_t gi = dlpi_addr + (uintptr_t)ent->gi_rva;
  uintptr_t vtbl = dlpi_addr + (uintptr_t)ent->vtbl_rva;
  if (gm < ex_s || ex_e - gm < 220 || gi < ex_s || ex_e - gi < 128) return 0;
  if ((vtbl & 7) != 0) return 0;
  int vtbl_mapped = 0;
  for (int k = 0; k < ndata; k++) {
    if (vtbl >= data_s[k] && data_e[k] >= vtbl && data_e[k] - vtbl >= 56) {
      vtbl_mapped = 1;
      break;
    }
  }
  if (!vtbl_mapped) return 0;
  const uintptr_t *vt = (const uintptr_t *)vtbl;
  if (vt[2] != gm || vt[3] != gi) return 0;
  if (!looks_like_fontations_gen_image((const uint8_t *)gi)) return 0;
  if (!safe_prologue_len((const uint8_t *)gm) || !safe_prologue_len((const uint8_t *)gi)) return 0;
  size_t bref = 0, ncoords = 0, nc_base = 0;
  int nc_layout = NC_LAYOUT_ENUM_V1;
  if (!detect_ctx_offsets_into((const uint8_t *)gm, ex_s, ex_e, &bref, &ncoords, &nc_layout, &nc_base))
    return 0;
  if (bref != ent->bref_off || ncoords != ent->ncoords_off ||
      nc_layout != ent->nc_layout || nc_base != ent->nc_base)
    return 0;

  pthread_mutex_lock(&hook_lock);
  if (!fontations_vtbl && !hook_attempted) {
    ctx_bref_off = bref;
    ctx_ncoords_off = ncoords;
    ctx_nc_layout = nc_layout;
    ctx_nc_base = nc_base;
    void *gi_tramp = install_trampoline((uint8_t *)gi, (void *)&hook_gen_image, (void **)&orig_gen_image);
    void *gm_tramp = gi_tramp
        ? install_trampoline((uint8_t *)gm, (void *)&hook_gen_metrics, (void **)&orig_gen_metrics)
        : NULL;
    if (gi_tramp && gm_tramp) {
      __atomic_store_n(&hook_attempted, 1, __ATOMIC_RELEASE);
      __atomic_store_n(&fontations_vtbl, vtbl, __ATOMIC_RELEASE);
      if (shim_status) {
        shim_status->bref_off = (uint16_t)ctx_bref_off;
        shim_status->ncoords_off = (uint16_t)ctx_ncoords_off;
        shim_status->nc_layout = (uint8_t)ctx_nc_layout;
        shim_status->nc_base = (uint16_t)ctx_nc_base;
        __atomic_store_n(&shim_status->hooked, 1, __ATOMIC_RELEASE);
      }
      if (shim_debug) {
        fprintf(stderr, "[fontlab-shim] hooked (cached) pid=%d vt=%p gm=%p gi=%p bref=+0x%zx ncoords=+0x%zx nc=%s+0x%zx\n",
                (int)getpid(), (void *)vtbl, (void *)gm, (void *)gi, ctx_bref_off, ctx_ncoords_off,
                ctx_nc_layout == NC_LAYOUT_SMALLVEC ? "smallvec" : "enum", ctx_nc_base);
      }
    }
  }
  int ok = fontations_vtbl != 0;
  pthread_mutex_unlock(&hook_lock);
  return ok;
}

static int accept_runtime_topdown(const uint8_t *caller, size_t foff, int hop, void *user) {
  (void)foff;
  const struct skia_scan *s = (const struct skia_scan *)user;
  uintptr_t cva = (uintptr_t)caller;
  uintptr_t vt = find_vtable_for_gen_image(s, cva);
  if (vt && hook_fontations_vtable(vt, s->exec_start, s->exec_end)) {
    const uintptr_t *vtp = (const uintptr_t *)vt;
    write_shim_cache(&s->id, (uint64_t)(s->exec_end - s->exec_start), (uint8_t)hop,
                     (uint64_t)(vtp[2] - s->dlpi_addr),
                     (uint64_t)(vtp[3] - s->dlpi_addr),
                     (uint64_t)(vt - s->dlpi_addr));
    return 1;
  }
  return 0;
}

// Shared bottom-up SSE2 caller BFS (1..3 hops from LCD_STOCK LEA) used as fallback by
// both install_skia_hooks() and fontlab_probe_elf().
// Returns 1 if accept() returned 1, 0 if not found, or -3 if LCD LEA was not unique.
static int scan_gen_img_bottomup(const uint8_t *eb, size_t efsz, uintptr_t eva,
                                 uintptr_t lcd_va, topdown_accept_fn accept, void *user) {
  int fn_hits = 0;
  uint8_t *fn0 = scan_lea_lcd(eb, efsz, eva, lcd_va, &fn_hits);
  if (fn_hits != 1 || !fn0) return -3;

  uintptr_t eb_start = (uintptr_t)eb;
  uintptr_t seen[64], cur[24], next[24];
  int nseen = 0, ncur = 0;
  uintptr_t fn0_va = eva + ((uintptr_t)fn0 - eb_start);
  seen[nseen++] = fn0_va;
  cur[ncur++] = fn0_va;

  const __m128i vfe = _mm_set1_epi8((char)0xfe);
  const __m128i ve8 = _mm_set1_epi8((char)0xe8);

  for (int hop = 1; hop <= 3 && ncur > 0; hop++) {
    int nnext = 0;
    uintptr_t min_cur = UINTPTR_MAX, max_cur = 0, cur_align = 0;
    for (int k = 0; k < ncur; k++) {
      if (cur[k] < min_cur) min_cur = cur[k];
      if (cur[k] > max_cur) max_cur = cur[k];
      cur_align |= (cur[k] & 15u);
    }
    size_t i = 0;
    for (; i + 16 <= efsz; i += 16) {
      __m128i v = _mm_loadu_si128((const __m128i *)(eb + i));
      unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(v, vfe), ve8));
      while (mask) {
        unsigned bit = (unsigned)__builtin_ctz(mask);
        mask &= mask - 1;
        size_t pos = i + bit;
        if (pos + 5 > efsz) break;
        int32_t disp;
        memcpy(&disp, eb + pos + 1, 4);
        uintptr_t target = eva + pos + 5 + (intptr_t)disp;
        if (target < min_cur || target > max_cur || (cur_align == 0 && (target & 15u))) continue;
        int matched = 0;
        for (int k = 0; k < ncur; k++) if (cur[k] == target) { matched = 1; break; }
        if (!matched) continue;
        uint8_t *caller = find_enclosing_prologue(eb_start, eb_start + efsz, eb_start + pos);
        if (!caller) continue;
        size_t foff = (size_t)(caller - eb);
        uintptr_t cva = eva + foff;
        int dup = 0;
        for (int k = 0; k < nseen; k++) if (seen[k] == cva) { dup = 1; break; }
        if (dup) continue;
        if (nseen < 64) seen[nseen++] = cva;
        if (foff + 128 <= efsz && looks_like_fontations_gen_image(caller) &&
            accept(caller, foff, hop, user))
          return 1;
        if (eb[pos] == 0xe8 && nnext < 24) next[nnext++] = cva;
      }
    }
    for (; i + 5 <= efsz; i++) {
      uint8_t op = eb[i];
      if (op != 0xe8 && op != 0xe9) continue;
      int32_t disp;
      memcpy(&disp, eb + i + 1, 4);
      uintptr_t target = eva + i + 5 + (intptr_t)disp;
      if (target < min_cur || target > max_cur || (cur_align == 0 && (target & 15u))) continue;
      int matched = 0;
      for (int k = 0; k < ncur; k++) if (cur[k] == target) { matched = 1; break; }
      if (!matched) continue;
      uint8_t *caller = find_enclosing_prologue(eb_start, eb_start + efsz, eb_start + i);
      if (!caller) continue;
      size_t foff = (size_t)(caller - eb);
      uintptr_t cva = eva + foff;
      int dup = 0;
      for (int k = 0; k < nseen; k++) if (seen[k] == cva) { dup = 1; break; }
      if (dup) continue;
      if (nseen < 64) seen[nseen++] = cva;
      if (foff + 128 <= efsz && looks_like_fontations_gen_image(caller) &&
          accept(caller, foff, hop, user))
        return 1;
      if (op == 0xe8 && nnext < 24) next[nnext++] = cva;
    }
    memcpy(cur, next, (size_t)nnext * sizeof cur[0]);
    ncur = nnext;
  }
  return 0;
}

static void install_skia_hooks(const struct skia_scan *s) {
  uintptr_t exec_start = s->exec_start, exec_end = s->exec_end;
  uintptr_t lcd_table_addr = (uintptr_t)s->hit;
  if (__atomic_load_n(&fontations_vtbl, __ATOMIC_ACQUIRE) || exec_end <= exec_start + 16) return;
  const uint8_t *b = (const uint8_t *)exec_start;
  size_t len = exec_end - exec_start;

  // Fast path: top-down AVX2/SSE2 pattern scan + downward callee verification (~5-12ms).
  if (scan_gen_img_topdown(b, len, exec_start, lcd_table_addr, accept_runtime_topdown, (void *)s))
    return;

  // Fallback: bottom-up LEA + 1..3 hop caller BFS.
  int rc = scan_gen_img_bottomup(b, len, exec_start, lcd_table_addr, accept_runtime_topdown, (void *)s);
  if (rc != 1 && shim_debug) {
    fprintf(stderr, "[fontlab-shim] skip pid=%d: %s\n", (int)getpid(),
            rc == -3 ? "LCD LEA enclosing functions != 1"
                     : "SkFontationsScalerContext::generateImage not matched at startup");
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
  if (list->hooked_from_cache) return 1;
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
  if (ex_e <= ex_s + 16) return 0;

  ObjIdentity id;
  int have_id = extract_identity_mem(info, &id);
  if (have_id) {
    ShimCacheEntry ent;
    if (read_shim_cache(&id, (uint64_t)(ex_e - ex_s), &ent)) {
      if (hook_fontations_cached(info->dlpi_addr, ex_s, ex_e, ds, de, nd, &ent)) {
        list->hooked_from_cache = 1;
        return 1;   // stop dl_iterate_phdr immediately; zero .rodata/.text scanned
      }
    }
  }

  uintptr_t obj_hit = 0;
  int obj_hits = 0;
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
    if (ph->p_type != PT_LOAD || ph->p_flags != PF_R || ph->p_filesz < sizeof LCD_STOCK) continue;
    uintptr_t start = (info->dlpi_addr + ph->p_vaddr + 3) & ~(uintptr_t)3;
    uintptr_t end = info->dlpi_addr + ph->p_vaddr + ph->p_filesz - sizeof LCD_STOCK;
    scan_lcd_range(start, end, 0, &obj_hit, &obj_hits);
  }
  if (obj_hits == 1) {
    struct skia_scan *s = &list->cands[list->ncands++];
    s->hit = (uint32_t *)obj_hit;
    s->dlpi_addr = info->dlpi_addr;
    s->exec_start = ex_s;
    s->exec_end = ex_e;
    s->lo = lo;
    s->hi = hi;
    s->ndata = nd;
    s->id = id;
    memcpy(s->data_s, ds, sizeof ds);
    memcpy(s->data_e, de, sizeof de);
  }
  return 0;
}

static void atfork_prepare(void) {
  pthread_mutex_lock(&hook_lock);
  pthread_mutex_lock(&ui_var_lock);
}

static void atfork_parent(void) {
  pthread_mutex_unlock(&ui_var_lock);
  pthread_mutex_unlock(&hook_lock);
}

static void atfork_child(void) {
  if (tls_ft) {
    for (int i = 0; i < GLYPH_CACHE_N; i++) tls_ft->glyphs[i].valid = 0;
  }
  pthread_mutex_unlock(&ui_var_lock);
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
  if (list.hooked_from_cache) return;
  if (list.ncands == 0) {
    if (shim_debug)
      fprintf(stderr, "[fontlab-shim] skip pid=%d: no unique LCD table found\n", (int)getpid());
    return;
  }
  for (int i = 0; i < list.ncands; i++) {
    install_skia_hooks(&list.cands[i]);
    if (__atomic_load_n(&fontations_vtbl, __ATOMIC_ACQUIRE))
      return;
  }
}

struct probe_ctx {
  const uint8_t *base;
  size_t fsz;
  const Elf64_Ehdr *eh;
  const uint8_t *eb;
  size_t efsz;
  uintptr_t eva;
  const ObjIdentity *id;
  int have_id;
  int warm_cache;
  int res;
};

static int elf_va_to_off(const uint8_t *base, size_t fsz, const Elf64_Ehdr *eh,
                         uintptr_t va, size_t need_len, size_t *off_out) {
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_LOAD || ph->p_offset > fsz || ph->p_filesz > fsz - ph->p_offset) continue;
    if (va >= ph->p_vaddr && need_len <= ph->p_filesz &&
        va - ph->p_vaddr <= ph->p_filesz - need_len) {
      *off_out = (size_t)(ph->p_offset + (va - ph->p_vaddr));
      return 1;
    }
  }
  return 0;
}

// Fallback on-disk vtable scan for DT_RELR (-z pack-relative-relocs) binaries:
// RELR stores the relative addend (the RVA itself) in-place inside the data segment.
static int find_vtable_in_elf_data(const uint8_t *base, size_t fsz, const Elf64_Ehdr *eh,
                                   uintptr_t gi_rva, uintptr_t eva, size_t efsz,
                                   uint64_t *gm_rva_out, uint64_t *vtbl_rva_out) {
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_LOAD || (ph->p_flags & PF_X) || !(ph->p_flags & PF_R)) continue;
    if (ph->p_offset > fsz || ph->p_filesz > fsz - ph->p_offset || ph->p_filesz < 56) continue;
    size_t off0 = (size_t)ph->p_offset;
    size_t end = off0 + (size_t)ph->p_filesz;
    size_t align = (8 - ((size_t)ph->p_vaddr & 7u)) & 7u;
    size_t start = off0 + align;
    if (start + 56 > end) continue;
    for (size_t p = start + 24; p + 32 <= end; p += 8) {
      uint64_t v3;
      memcpy(&v3, base + p, 8);
      if ((uintptr_t)v3 != gi_rva) continue;
      uint64_t vt[7];
      memcpy(vt, base + p - 24, sizeof vt);
      int ok = 1;
      for (int k = 0; k < 7; k++) {
        if ((uintptr_t)vt[k] < eva || (uintptr_t)vt[k] - eva >= efsz) { ok = 0; break; }
      }
      if (ok) {
        *gm_rva_out = vt[2];
        *vtbl_rva_out = (uint64_t)(ph->p_vaddr + (p - 24 - off0));
        return 1;
      }
    }
  }
  return 0;
}

// Locate SkFontationsScalerContext vtable + generateMetrics RVA on disk via DT_RELA
// (R_X86_64_RELATIVE entries), with in-place data scan fallback when DT_RELR is present.
// Returns:
//    1 if found,
//    0 if relocation tables exist but gi_rva is not in a matching vtable,
//   -1 if no usable relocation table is found.
static int find_vtable_in_elf_rela(const uint8_t *base, size_t fsz, const Elf64_Ehdr *eh,
                                   uintptr_t gi_rva, uintptr_t eva, size_t efsz,
                                   uint64_t *gm_rva_out, uint64_t *vtbl_rva_out) {
  uintptr_t rela_va = 0;
  size_t rela_sz = 0;
  int has_relr = 0;
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_DYNAMIC || ph->p_offset > fsz || ph->p_filesz > fsz - ph->p_offset) continue;
    const Elf64_Dyn *dyn = (const Elf64_Dyn *)(base + ph->p_offset);
    size_t ndyn = (size_t)(ph->p_filesz / sizeof(Elf64_Dyn));
    for (size_t j = 0; j < ndyn && dyn[j].d_tag != DT_NULL; j++) {
      if (dyn[j].d_tag == DT_RELA)   rela_va = (uintptr_t)dyn[j].d_un.d_ptr;
      if (dyn[j].d_tag == DT_RELASZ) rela_sz = (size_t)dyn[j].d_un.d_val;
      if (dyn[j].d_tag == 36 /* DT_RELR */) has_relr = 1;
    }
    break;
  }
  if (rela_va && rela_sz >= 7 * sizeof(Elf64_Rela)) {
    size_t rela_off = 0;
    if (elf_va_to_off(base, fsz, eh, rela_va, rela_sz, &rela_off)) {
      const Elf64_Rela *relas = (const Elf64_Rela *)(base + rela_off);
      size_t n = rela_sz / sizeof(Elf64_Rela);
      for (size_t i = 3; i + 3 < n; i++) {
        if ((uintptr_t)relas[i].r_addend != gi_rva) continue;
        if (ELF64_R_TYPE(relas[i].r_info) != R_X86_64_RELATIVE) continue;
        if ((uintptr_t)relas[i].r_offset < 24) continue;
        uintptr_t vtbl = (uintptr_t)relas[i].r_offset - 24;
        int ok = 1;
        for (size_t k = 0; k < 7; k++) {
          const Elf64_Rela *r = &relas[i - 3 + k];
          if (ELF64_R_TYPE(r->r_info) != R_X86_64_RELATIVE ||
              (uintptr_t)r->r_offset != vtbl + k * 8 ||
              (uintptr_t)r->r_addend < eva || (uintptr_t)r->r_addend - eva >= efsz) {
            ok = 0;
            break;
          }
        }
        if (ok) {
          *gm_rva_out = (uint64_t)relas[i - 1].r_addend;
          *vtbl_rva_out = (uint64_t)vtbl;
          return 1;
        }
      }
      if (!has_relr) return 0;
    }
  }
  if (has_relr) {
    return find_vtable_in_elf_data(base, fsz, eh, gi_rva, eva, efsz, gm_rva_out, vtbl_rva_out);
  }
  return -1;
}

static int accept_probe_topdown(const uint8_t *caller, size_t foff, int hop, void *user) {
  struct probe_ctx *pc = (struct probe_ctx *)user;
  if (!safe_prologue_len(caller)) {
    if (pc->res == 0) pc->res = -5;
    return 0;
  }
  uintptr_t gi_rva = pc->eva + foff;
  uint64_t gm_rva = 0, vtbl_rva = 0;
  int vrc = find_vtable_in_elf_rela(pc->base, pc->fsz, pc->eh, gi_rva, pc->eva, pc->efsz,
                                    &gm_rva, &vtbl_rva);
  if (vrc == 0) {
    // Relocation table is present, but this candidate is not in a 7-slot vtable: keep scanning.
    return 0;
  }
  if (vrc == 1) {
    if (gm_rva < pc->eva || pc->efsz < 220 || gm_rva - pc->eva > pc->efsz - 220) {
      if (pc->res == 0) pc->res = -5;
      return 0;
    }
    const uint8_t *gm = pc->eb + (size_t)(gm_rva - pc->eva);
    size_t bref = 0, ncoords = 0, nc_base = 0;
    int nc_layout = NC_LAYOUT_ENUM_V1;
    if (!safe_prologue_len(gm) ||
        !detect_ctx_offsets_into(gm, (uintptr_t)pc->eb, (uintptr_t)(pc->eb + pc->efsz),
                                 &bref, &ncoords, &nc_layout, &nc_base)) {
      if (pc->res == 0) pc->res = -5;
      return 0;
    }
    if (pc->warm_cache && pc->have_id) {
      write_shim_cache_vals(pc->id, (uint64_t)pc->efsz, (uint8_t)hop,
                            gm_rva, (uint64_t)gi_rva, vtbl_rva,
                            bref, ncoords, nc_layout, nc_base);
    }
  }
  pc->res = hop;
  return 1;
}

// Read-only ELF probe for `fontlab doctor`: checks whether an on-disk Chromium/Electron/CEF
// binary or library is hookable using the exact same LCD_STOCK + 1-3 hop discovery as
// install_skia_hooks(). Returns hop count (1..3) on match, or negative error code:
//   -1: unreadable / not x86-64 ELF   -2: LCD_STOCK not unique
//   -3: LEA to LCD_STOCK not unique   -4: SkFontationsScalerContext::generateImage not found
//   -5: prologue or SkFontationsScalerContext field offsets unrecognized
SHIM_EXPORT int fontlab_probe_elf(const char *path) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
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
  if (eh->e_machine != EM_X86_64) goto out;
  if (eh->e_phentsize < sizeof(Elf64_Phdr) || eh->e_phoff > fsz ||
      eh->e_phnum > (fsz - eh->e_phoff) / eh->e_phentsize)
    goto out;

  size_t efo = 0, efsz = 0;
  uintptr_t eva = 0;
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_LOAD || ph->p_offset > fsz || ph->p_filesz > fsz - ph->p_offset) continue;
    if ((ph->p_flags & PF_X) && ph->p_filesz > efsz) {
      efo = (size_t)ph->p_offset;
      eva = (uintptr_t)ph->p_vaddr;
      efsz = (size_t)ph->p_filesz;
    }
  }
  if (efsz <= 16) goto out;

  const uint8_t *eb = base + efo;

  // Fast path: verify cached RVAs directly on the mapped ELF (zero full-binary scan).
  ObjIdentity id;
  int have_id = extract_identity_elf(base, fsz, eh, path, &id);
  if (have_id) {
    ShimCacheEntry ent;
    if (read_shim_cache(&id, (uint64_t)efsz, &ent) &&
        efsz >= 220 &&
        ent.gi_rva >= eva && ent.gi_rva - eva <= efsz - 128 &&
        ent.gm_rva >= eva && ent.gm_rva - eva <= efsz - 220) {
      const uint8_t *gi = eb + (size_t)(ent.gi_rva - eva);
      const uint8_t *gm = eb + (size_t)(ent.gm_rva - eva);
      size_t bref = 0, ncoords = 0, nc_base = 0;
      int nc_layout = NC_LAYOUT_ENUM_V1;
      if (looks_like_fontations_gen_image(gi) && safe_prologue_len(gi) && safe_prologue_len(gm) &&
          detect_ctx_offsets_into(gm, (uintptr_t)eb, (uintptr_t)(eb + efsz),
                                  &bref, &ncoords, &nc_layout, &nc_base) &&
          bref == ent.bref_off && ncoords == ent.ncoords_off &&
          nc_layout == ent.nc_layout && nc_base == ent.nc_base) {
        res = (int)ent.hop;
        goto out;
      }
    }
  }

  // 1. Unique LCD_STOCK in PF_R-only segment (AVX2/SSE2).
  uintptr_t lcd_va = 0;
  int lcd_hits = 0;
  for (int i = 0; i < eh->e_phnum; i++) {
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (size_t)i * eh->e_phentsize);
    if (ph->p_type != PT_LOAD || ph->p_flags != PF_R || ph->p_filesz < sizeof LCD_STOCK ||
        ph->p_offset > fsz || ph->p_filesz > fsz - ph->p_offset) continue;
    size_t start = ((size_t)ph->p_offset + 3) & ~(size_t)3;
    size_t end = (size_t)ph->p_offset + (size_t)ph->p_filesz - sizeof LCD_STOCK;
    if (start > end) continue;
    uintptr_t va_delta = (uintptr_t)ph->p_vaddr - ((uintptr_t)base + (size_t)ph->p_offset);
    scan_lcd_range((uintptr_t)base + start, (uintptr_t)base + end, va_delta, &lcd_va, &lcd_hits);
  }
  if (lcd_hits != 1) { res = -2; goto out; }

  const char *warm_env = getenv("FONTLAB_WARM_CACHE");
  struct probe_ctx pctx = {
    .base = base, .fsz = fsz, .eh = eh, .eb = eb, .efsz = efsz, .eva = eva,
    .id = &id, .have_id = have_id,
    .warm_cache = (warm_env && warm_env[0] == '1' && warm_env[1] == '\0'),
    .res = 0,
  };

  // 2a. Fast top-down AVX2/SSE2 pattern scan + downward callee verification (~5-12ms).
  if (scan_gen_img_topdown(eb, efsz, eva, lcd_va, accept_probe_topdown, &pctx)) {
    res = pctx.res;
    goto out;
  }

  // 2b. Fallback: bottom-up LEA + 1..3 hop caller BFS (shared with install_skia_hooks).
  int bu_rc = scan_gen_img_bottomup(eb, efsz, eva, lcd_va, accept_probe_topdown, &pctx);
  res = (bu_rc == 1) ? pctx.res : (pctx.res < 0 ? pctx.res : (bu_rc == -3 ? -3 : -4));
out:
  munmap((void *)base, fsz);
  return res;
}
#else
static void patch_skia(void) {}
SHIM_EXPORT int fontlab_probe_elf(const char *path) { (void)path; return -1; }
#endif

// The login session preloads this .so into every process (~/.config/uwsm/env and
// systemd --user, written by fontlab); launch scripts and AppImage runtimes pass it on.
// The first Chromium binary (its folder holds icudtl.dat) keeps the hook, sets
// FONTCONFIG_FILE if needed, and drops the .so from LD_PRELOAD, so zygote, GPU, renderers
// and anything the app opens (a terminal inside an editor, say) do not load it.
// With FREETYPE/DARKEN set it stays in LD_PRELOAD, so each exec'd Chromium process (the
// zygote too) hooks its own Skia; renderers forked from the zygote inherit the hook.
// UI_WEIGHT alone hooks only the browser process and still drops the .so for its children.
// Fast zero-snprintf probe: appends `name` to a reusable buffer holding "<dir>/".
static int probe_in_dir(char *buf, size_t cap, size_t prefix_len, const char *name) {
  size_t nlen = strlen(name);
  if (prefix_len + nlen + 1 > cap) return 0;
  memcpy(buf + prefix_len, name, nlen + 1);
  return access(buf, F_OK) == 0;
}

static int exec_syms_resolved = 0;

static void resolve_exec_syms(void) {
  if (__atomic_load_n(&exec_syms_resolved, __ATOMIC_ACQUIRE)) return;
  if (!__atomic_load_n(&real_sendmsg, __ATOMIC_RELAXED))
    __atomic_store_n(&real_sendmsg, dlsym(RTLD_NEXT, "sendmsg"), __ATOMIC_RELEASE);
  if (!__atomic_load_n(&real_execve, __ATOMIC_RELAXED))
    __atomic_store_n(&real_execve, dlsym(RTLD_NEXT, "execve"), __ATOMIC_RELEASE);
  if (!__atomic_load_n(&real_execv, __ATOMIC_RELAXED))
    __atomic_store_n(&real_execv, dlsym(RTLD_NEXT, "execv"), __ATOMIC_RELEASE);
  if (!__atomic_load_n(&real_execvp, __ATOMIC_RELAXED))
    __atomic_store_n(&real_execvp, dlsym(RTLD_NEXT, "execvp"), __ATOMIC_RELEASE);
  if (!__atomic_load_n(&real_execvpe, __ATOMIC_RELAXED))
    __atomic_store_n(&real_execvpe, dlsym(RTLD_NEXT, "execvpe"), __ATOMIC_RELEASE);
  if (!__atomic_load_n(&real_posix_spawn, __ATOMIC_RELAXED))
    __atomic_store_n(&real_posix_spawn, dlsym(RTLD_NEXT, "posix_spawn"), __ATOMIC_RELEASE);
  if (!__atomic_load_n(&real_posix_spawnp, __ATOMIC_RELAXED))
    __atomic_store_n(&real_posix_spawnp, dlsym(RTLD_NEXT, "posix_spawnp"), __ATOMIC_RELEASE);
  if (__atomic_load_n(&real_sendmsg, __ATOMIC_RELAXED) &&
      __atomic_load_n(&real_execve, __ATOMIC_RELAXED) &&
      __atomic_load_n(&real_execv, __ATOMIC_RELAXED) &&
      __atomic_load_n(&real_execvp, __ATOMIC_RELAXED) &&
      __atomic_load_n(&real_execvpe, __ATOMIC_RELAXED) &&
      __atomic_load_n(&real_posix_spawn, __ATOMIC_RELAXED) &&
      __atomic_load_n(&real_posix_spawnp, __ATOMIC_RELAXED))
    __atomic_store_n(&exec_syms_resolved, 1, __ATOMIC_RELEASE);
}

// Chromium subprocesses that never render Blink/Skia text (crashpad-handler, network/audio/
// storage utility services, brokers, NaCl loaders). Skip loading FreeType or scanning Skia.
static int is_non_rendering_subprocess(int argc, char **argv) {
  if (!argv) return 0;
  const char *ptype = NULL;
  const char *utype = NULL;
  for (int i = 1; i < argc && argv[i]; i++) {
    if (!strncmp(argv[i], "--type=", 7)) ptype = argv[i] + 7;
    else if (!strncmp(argv[i], "--utility-sub-type=", 19)) utype = argv[i] + 19;
  }
  if (!ptype) return 0;
  if (!strcmp(ptype, "crashpad-handler") || !strcmp(ptype, "broker") ||
      !strcmp(ptype, "ppapi") || !strcmp(ptype, "nacl-loader"))
    return 1;
  if (!strcmp(ptype, "utility")) {
    if (utype && (strstr(utype, "Print") || strstr(utype, "PaintPreview"))) return 0;
    return 1;
  }
  return 0;
}

// Executable names of browsers whose own process gets --text-contrast/--text-gamma (the
// browser UI: tabs, menus, omnibox). Fixed-width 2D char array avoids R_X86_64_RELATIVE
// relocations on every non-Chromium process startup.
static const char BROWSER_EXES[][20] = {
  "chrome", "chromium", "chromium-browser", "brave", "brave-browser",
  "vivaldi-bin", "msedge", "opera", "thorium", "helium", ""
};

// Folders many unrelated programs share. A cef/ folder in one (Arch's cef package installs
// /usr/lib/cef) says nothing about the programs next to it, such as the desktop portals.
// Keep in sync with the shared-dir filter in blood/src/chromium_inspect.blood.
static int shared_dir(const char *dir) {
  static const char dirs[][24] = {
    "/usr/lib", "/usr/lib64", "/usr/lib32", "/usr/libexec", "/usr/bin",
    "/usr/local/lib", "/usr/local/lib64", "/usr/local/libexec", "/usr/local/bin", ""
  };
  for (int i = 0; dirs[i][0]; i++)
    if (!strcmp(dir, dirs[i])) return 1;
  return 0;
}

static void strip_ld_preload(void) {
  // Strip legacy fontlab-text-shim.so from LD_PRELOAD (both in preload mode and during
  // transition logins when the OS-wide libpango proxy claims first). Preserve unrelated
  // preload entries untouched, and abort rewriting if buffer capacity would be exceeded.
  const char *lp = getenv("LD_PRELOAD");
  if (!lp || !strstr(lp, "fontlab-text-shim.so")) return;
  char keep[4096] = "", item[1024];
  const char *p = lp;
  int removed_any = 0;
  while (*p) {
    size_t k = strcspn(p, ": ");
    if (k >= sizeof item) return;   // preserve original env rather than silently dropping long entry
    if (k) {
      memcpy(item, p, k); item[k] = 0;
      const char *base = strrchr(item, '/');
      const char *name = base ? base + 1 : item;
      if (!strcmp(name, "fontlab-text-shim.so")) {
        removed_any = 1;
      } else {
        size_t need = strlen(keep) + k + (*keep ? 2 : 1);
        if (need > sizeof keep) return;
        if (*keep) strcat(keep, ":");
        strcat(keep, item);
      }
    }
    p += k; if (*p) p++;
  }
  if (!removed_any) return;
  if (*keep) setenv("LD_PRELOAD", keep, 1); else unsetenv("LD_PRELOAD");
}

// Check ~/.config/fontlab/chromium-exclude (one executable basename or full path per line,
// # comments and blank lines ignored). Only called for Chromium-family processes.
static int is_excluded(const char *exe_path, const char *exe_base) {
  char path[512], buf[4096];
  int n = config_path(path, sizeof path, "chromium-exclude");
  if (n <= 0 || (size_t)n >= sizeof path) return 0;
  if (read_small_file(path, buf, sizeof buf) <= 0) return 0;
  char *p = buf;
  while (*p) {
    char *s = p;
    size_t k = strcspn(p, "\r\n");
    p += k;
    while (*p == '\r' || *p == '\n') *p++ = 0;
    while (*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) len--;
    s[len] = 0;
    if (!*s || *s == '#') continue;
    if (strchr(s, '/') ? !strcmp(s, exe_path) : !strcmp(s, exe_base))
      return 1;
  }
  return 0;
}

// glibc passes main()'s argc/argv/envp to constructors, preloaded libraries included.
__attribute__((constructor)) static void shim_init(int argc, char **argv, char **envp) {
  (void)envp;
  // Always resolve real exec*/posix_spawn*/sendmsg symbols and register atfork before any
  // early return so forked children of non-Chromium/helper/excluded/dual-load processes
  // never call dlsym() between fork() and exec().
  resolve_exec_syms();
  pthread_atfork(resolve_exec_syms, NULL, NULL);

  char exe[4096], probe[4200];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n <= 0 || (size_t)n >= sizeof exe - 1) return;
  exe[n] = 0;
  if (n > 10 && !strcmp(exe + n - 10, " (deleted)")) {
    exe[n - 10] = 0;
  }
  char *slash = strrchr(exe, '/');
  if (!slash) return;
  const char *exe_base = slash + 1;
  size_t dir_len = (size_t)(slash - exe);
  size_t prefix_len;
  if (dir_len == 0) {
    probe[0] = '/';
    probe[1] = 0;
    prefix_len = 1;
  } else {
    memcpy(probe, exe, dir_len);
    probe[dir_len] = '/';
    prefix_len = dir_len + 1;
  }
  int chromium = 0;
  if (probe_in_dir(probe, sizeof probe, prefix_len, "icudtl.dat")) {
    chromium = probe_in_dir(probe, sizeof probe, prefix_len, "resources.pak") ||
               probe_in_dir(probe, sizeof probe, prefix_len, "v8_context_snapshot.bin") ||
               probe_in_dir(probe, sizeof probe, prefix_len, "chrome_100_percent.pak") ||
               probe_in_dir(probe, sizeof probe, prefix_len, "libcef.so");
  } else {
    probe[dir_len] = 0;
    if (!shared_dir(probe)) {
      probe[dir_len] = '/';
      chromium = probe_in_dir(probe, sizeof probe, prefix_len, "cef/icudtl.dat") &&
                 probe_in_dir(probe, sizeof probe, prefix_len, "cef/libcef.so");
    }
  }
  if (!chromium) {
#ifdef FONTLAB_PANGO_PROXY
    strip_ld_preload();
#endif
    return;
  }
  for (int i = 0; BROWSER_EXES[i][0]; i++)
    if (!strcmp(exe_base, BROWSER_EXES[i])) is_browser = 1;
  // Electron binaries run as plain Node.js (extension hosts, MCP/LSP servers, helpers)
  // when ELECTRON_RUN_AS_NODE is set and no --type= flag is passed: treat like a
  // non-Chromium process (no Skia/FreeType hooks, keep LD_PRELOAD untouched). Browsers
  // ignore ELECTRON_RUN_AS_NODE, so a browser launched from an Electron subshell still hooks.
  int has_type = 0;
  if (argv) {
    for (int i = 1; i < argc && argv[i]; i++) {
      if (!strncmp(argv[i], "--type=", 7)) { has_type = 1; break; }
    }
  }
  if (!is_browser && !has_type) {
    const char *eran = getenv("ELECTRON_RUN_AS_NODE");
    if (eran && *eran && strcmp(eran, "0") != 0 &&
        (probe_in_dir(probe, sizeof probe, prefix_len, "resources/app.asar") ||
         probe_in_dir(probe, sizeof probe, prefix_len, "resources/default_app.asar") ||
         probe_in_dir(probe, sizeof probe, prefix_len, "resources/app")))
      return;
  }
  int helper = is_helper_exe(exe_base);
  int non_render = is_non_rendering_subprocess(argc, argv);
  if (helper || non_render || is_excluded(exe, exe_base)) {
    if (debug_env_enabled() && !helper && !non_render)
      fprintf(stderr, "[fontlab-shim] excluded pid=%d exe=%s\n", (int)getpid(), exe);
    strip_ld_preload();
    return;
  }
  // Claim this process once across both LD_PRELOAD and OS-wide libpango proxy instances.
  if (__atomic_exchange_n(&fontlab_shim_claimed, 1, __ATOMIC_ACQ_REL) != 0)
    return;
  is_chromium = 1;
  if (debug_env_enabled()) shim_debug = 1;
  load_conf();   // now, not after fork: fopen allocates, a forked child must not
  load_fontconfig();
  if (is_browser && ui_weight_cfg > 0 && !has_type)
    ui_weight = ui_weight_cfg;
  init_status(exe_base, argc, argv);
  if (use_ft || ui_weight > 0) patch_skia();
#ifdef FONTLAB_PANGO_PROXY
  // In OS-wide proxy mode, always drop any stale legacy LD_PRELOAD entry during transition logins.
  strip_ld_preload();
#else
  if (use_ft) return;
  strip_ld_preload();
#endif
}

// ---- browser process: add the flags to its own command line ----
// Chromium reads its switches from main()'s argv, so the shim hands main() a longer one.
// ld.so runs shim_init() before the executable's _start calls this, so the config is loaded.
// Only the browser process itself (no --type=) of a BROWSER_EXES binary, and only once.
SHIM_EXPORT int __libc_start_main(main_fn main, int argc, char **argv, void (*init)(void), void (*fini)(void),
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

SHIM_EXPORT ssize_t sendmsg(int fd, const struct msghdr *m, int flags) {
  if (!is_chromium || !have_extra || !m || m->msg_iovlen != 1 || !m->msg_iov ||
      !m->msg_iov[0].iov_base || m->msg_iov[0].iov_len < 32)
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
  if (r < 0) return r;
  errno = EIO;
  return -1;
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
  int at = -1, argc = 0;
  for (; argv[argc]; argc++) {
    if (at < 0 && !strcmp(argv[argc], "--")) at = argc;
  }
  if (at < 0) at = argc;
  int n = 0;
  for (int i = 0; i < at; i++) out[n++] = argv[i];
  out[n++] = extra[0];
  out[n++] = extra[1];
  for (int i = at; i < argc; i++) out[n++] = argv[i];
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

// Keep the 24KB stack buffers out of the fast path so non-Chromium processes (and Chromium
// processes with nothing to rewrite) tail-call straight into libc with zero stack overhead.
#define FAST_EXEC_PASSTHROUGH() (__builtin_expect(!is_chromium || (!have_extra && !*fc_env), 1))

__attribute__((noinline))
static int chromium_execve(const char *path, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(execve)(path, child_argv(argv, a), child_env(envp, e));
}

SHIM_EXPORT int execve(const char *path, char *const argv[], char *const envp[]) {
  if (FAST_EXEC_PASSTHROUGH()) return REAL(execve)(path, argv, envp);
  return chromium_execve(path, argv, envp);
}

__attribute__((noinline))
static int chromium_execv(const char *path, char *const argv[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  char *const *env = child_env(environ, e);
  if (env != environ) return REAL(execve)(path, child_argv(argv, a), env);
  return REAL(execv)(path, child_argv(argv, a));
}

SHIM_EXPORT int execv(const char *path, char *const argv[]) {
  if (FAST_EXEC_PASSTHROUGH()) return REAL(execv)(path, argv);
  return chromium_execv(path, argv);
}

__attribute__((noinline))
static int chromium_execvp(const char *file, char *const argv[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  char *const *env = child_env(environ, e);
  if (env != environ && REAL(execvpe)) return REAL(execvpe)(file, child_argv(argv, a), env);
  return REAL(execvp)(file, child_argv(argv, a));
}

SHIM_EXPORT int execvp(const char *file, char *const argv[]) {
  if (FAST_EXEC_PASSTHROUGH()) return REAL(execvp)(file, argv);
  return chromium_execvp(file, argv);
}

__attribute__((noinline))
static int chromium_execvpe(const char *file, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(execvpe)(file, child_argv(argv, a), child_env(envp, e));
}

SHIM_EXPORT int execvpe(const char *file, char *const argv[], char *const envp[]) {
  if (FAST_EXEC_PASSTHROUGH()) return REAL(execvpe)(file, argv, envp);
  return chromium_execvpe(file, argv, envp);
}

__attribute__((noinline))
static int chromium_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
                                const posix_spawnattr_t *at, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(posix_spawn)(pid, path, fa, at, child_argv(argv, a), child_env(envp, e));
}

SHIM_EXPORT int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
                const posix_spawnattr_t *at, char *const argv[], char *const envp[]) {
  if (FAST_EXEC_PASSTHROUGH()) return REAL(posix_spawn)(pid, path, fa, at, argv, envp);
  return chromium_posix_spawn(pid, path, fa, at, argv, envp);
}

__attribute__((noinline))
static int chromium_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa,
                                 const posix_spawnattr_t *at, char *const argv[], char *const envp[]) {
  char *a[MAX_ARGS], *e[MAX_ENV];
  return REAL(posix_spawnp)(pid, file, fa, at, child_argv(argv, a), child_env(envp, e));
}

SHIM_EXPORT int posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa,
                 const posix_spawnattr_t *at, char *const argv[], char *const envp[]) {
  if (FAST_EXEC_PASSTHROUGH()) return REAL(posix_spawnp)(pid, file, fa, at, argv, envp);
  return chromium_posix_spawnp(pid, file, fa, at, argv, envp);
}
