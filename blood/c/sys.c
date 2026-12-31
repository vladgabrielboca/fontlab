#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

int32_t fontlab_chmod(const char *path, uint32_t mode) {
    return chmod(path, (mode_t)mode) == 0 ? 0 : -1;
}

uint32_t fontlab_getuid(void) {
    return (uint32_t)getuid();
}

int64_t fontlab_stat_uid(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (int64_t)st.st_uid;
}

int32_t fontlab_access_w(const char *path) {
    return access(path, W_OK) == 0 ? 1 : 0;
}

int32_t fontlab_arch_is_x86_64(void) {
#if defined(__x86_64__)
    return 1;
#else
    return 0;
#endif
}

/* Probe an ELF binary using fontlab_probe_elf() inside fontlab-text-shim.so.
 * Returns:
 *   > 0 : hookable (hop count)
 *   -1..-5 : probe error from fontlab_probe_elf
 *   -100 : dlopen failed
 *   -101 : fontlab_probe_elf symbol missing
 */
typedef int (*probe_fn_t)(const char *);

static pthread_mutex_t probe_lock = PTHREAD_MUTEX_INITIALIZER;
static void *cached_dl = NULL;
static probe_fn_t cached_fn = NULL;
static uint64_t cached_ino = 0;
static int64_t cached_mtime_ns = 0;

int32_t fontlab_probe_shim(const char *so_path, const char *elf_path) {
    struct stat st;
    if (stat(so_path, &st) != 0) return -100;
    int64_t mns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + (int64_t)st.st_mtim.tv_nsec;
    probe_fn_t fn = NULL;
    pthread_mutex_lock(&probe_lock);
    if (!cached_dl || cached_ino != (uint64_t)st.st_ino || cached_mtime_ns != mns) {
        if (cached_dl) {
            dlclose(cached_dl);
            cached_dl = NULL;
            cached_fn = NULL;
        }
        void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            pthread_mutex_unlock(&probe_lock);
            return -100;
        }
        probe_fn_t sym = (probe_fn_t)dlsym(h, "fontlab_probe_elf");
        if (!sym) {
            dlclose(h);
            pthread_mutex_unlock(&probe_lock);
            return -101;
        }
        cached_dl = h;
        cached_fn = sym;
        cached_ino = (uint64_t)st.st_ino;
        cached_mtime_ns = mns;
    }
    fn = cached_fn;
    pthread_mutex_unlock(&probe_lock);
    return (int32_t)fn(elf_path);
}

/* Probe multiple ELF binaries in parallel using pthreads (one newline-separated list).
 * Writes each result (int32_t) into out[0..count-1].
 */
struct batch_item {
    probe_fn_t fn;
    const char *path;
    int32_t result;
};

static void *batch_worker(void *arg) {
    struct batch_item *it = (struct batch_item *)arg;
    it->result = (int32_t)it->fn(it->path);
    return NULL;
}

int32_t fontlab_probe_shim_batch(const char *so_path, const char *paths_nl, int32_t warm, int32_t *out, int32_t max_n) {
    if (!so_path || !paths_nl || !out || max_n <= 0) return 0;
    const char *prev_warm = getenv("FONTLAB_WARM_CACHE");
    char *saved_warm = prev_warm ? strdup(prev_warm) : NULL;
    if (warm) setenv("FONTLAB_WARM_CACHE", "1", 1);
    struct stat st;
    if (stat(so_path, &st) != 0) {
        for (int32_t i = 0; i < max_n; i++) out[i] = -100;
        return max_n;
    }
    int64_t mns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + (int64_t)st.st_mtim.tv_nsec;
    probe_fn_t fn = NULL;
    pthread_mutex_lock(&probe_lock);
    if (!cached_dl || cached_ino != (uint64_t)st.st_ino || cached_mtime_ns != mns) {
        if (cached_dl) { dlclose(cached_dl); cached_dl = NULL; cached_fn = NULL; }
        void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            pthread_mutex_unlock(&probe_lock);
            for (int32_t i = 0; i < max_n; i++) out[i] = -100;
            return max_n;
        }
        probe_fn_t sym = (probe_fn_t)dlsym(h, "fontlab_probe_elf");
        if (!sym) {
            dlclose(h);
            pthread_mutex_unlock(&probe_lock);
            for (int32_t i = 0; i < max_n; i++) out[i] = -101;
            return max_n;
        }
        cached_dl = h;
        cached_fn = sym;
        cached_ino = (uint64_t)st.st_ino;
        cached_mtime_ns = mns;
    }
    fn = cached_fn;
    pthread_mutex_unlock(&probe_lock);

    char *copy = strdup(paths_nl);
    if (!copy) return 0;
    int32_t n = 0;
    struct batch_item *items = calloc((size_t)max_n, sizeof *items);
    pthread_t *threads = calloc((size_t)max_n, sizeof *threads);
    int *started = calloc((size_t)max_n, sizeof *started);
    if (!items || !threads || !started) {
        free(copy); free(items); free(threads); free(started);
        return 0;
    }
    char *p = copy;
    while (*p && n < max_n) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        items[n].fn = fn;
        items[n].path = p;
        items[n].result = -1;
        n++;
        if (!nl) break;
        p = nl + 1;
    }
    for (int32_t i = 0; i < n; i++) {
        if (n > 1 && pthread_create(&threads[i], NULL, batch_worker, &items[i]) == 0) {
            started[i] = 1;
        } else {
            items[i].result = (int32_t)fn(items[i].path);
        }
    }
    for (int32_t i = 0; i < n; i++) {
        if (started[i]) pthread_join(threads[i], NULL);
        out[i] = items[i].result;
    }
    free(started);
    free(threads);
    free(items);
    free(copy);
    if (warm) {
        if (saved_warm) setenv("FONTLAB_WARM_CACHE", saved_warm, 1);
        else unsetenv("FONTLAB_WARM_CACHE");
    }
    free(saved_warm);
    return n;
}

int32_t fontlab_killpg(int32_t pid, int32_t sig) {
    if (pid <= 0) return -1;
    return killpg((pid_t)pid, sig) == 0 ? 0 : -1;
}

int32_t fontlab_isatty(int32_t fd) {
    return isatty(fd) ? 1 : 0;
}

static struct termios orig_termios;
static int raw_active = 0;
static volatile sig_atomic_t winch_flag = 0;

static void handle_winch(int sig) {
    (void)sig;
    winch_flag = 1;
}

int32_t fontlab_term_enter_raw(void) {
    if (raw_active) return 0;
    if (!isatty(STDIN_FILENO)) return -1;
    if (tcgetattr(STDIN_FILENO, &orig_termios) != 0) return -1;
    struct termios raw = orig_termios;
    raw.c_iflag &= ~(uint32_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(uint32_t)(OPOST);
    raw.c_cflag |= (uint32_t)(CS8);
    raw.c_lflag &= ~(uint32_t)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return -1;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_winch;
    sigaction(SIGWINCH, &sa, NULL);
    raw_active = 1;
    return 0;
}

int32_t fontlab_term_leave_raw(void) {
    if (!raw_active) return 0;
    raw_active = 0;
    return tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios) == 0 ? 0 : -1;
}

int32_t fontlab_term_size(int32_t *rows, int32_t *cols) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_row == 0 || ws.ws_col == 0) {
        *rows = 24;
        *cols = 80;
        return -1;
    }
    *rows = (int32_t)ws.ws_row;
    *cols = (int32_t)ws.ws_col;
    return 0;
}

/* Key codes returned by fontlab_term_read_key(timeout_ms):
 *   -1   : timeout (no key)
 *   -2   : resize (SIGWINCH)
 *   0..255 : ASCII / UTF-8 lead byte (27 = Esc, 9 = Tab, 10/13 = Enter, 127/8 = Backspace)
 *   1001 : Up
 *   1002 : Down
 *   1003 : Left
 *   1004 : Right
 *   1005 : Shift-Tab (BackTab)
 *   1006 : Delete
 *   1007 : Home
 *   1008 : End
 *   1009 : PageUp
 *   1010 : PageDown
 */
static int read_byte_timeout(int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r = poll(&pfd, 1, timeout_ms);
    if (r <= 0) return -1;
    unsigned char ch = 0;
    if (read(STDIN_FILENO, &ch, 1) != 1) return -1;
    return (int)ch;
}

int32_t fontlab_term_read_key(int32_t timeout_ms) {
    if (winch_flag) {
        winch_flag = 0;
        return -2;
    }
    int b = read_byte_timeout(timeout_ms);
    if (b < 0) {
        if (winch_flag) {
            winch_flag = 0;
            return -2;
        }
        return -1;
    }
    if (b != 27) return b;
    int b1 = read_byte_timeout(25);
    if (b1 < 0) return 27;
    if (b1 == '[') {
        int b2 = read_byte_timeout(25);
        if (b2 < 0) return 27;
        if (b2 == 'A') return 1001;
        if (b2 == 'B') return 1002;
        if (b2 == 'D') return 1003;
        if (b2 == 'C') return 1004;
        if (b2 == 'Z') return 1005;
        if (b2 == 'H') return 1007;
        if (b2 == 'F') return 1008;
        if (b2 >= '0' && b2 <= '9') {
            int b3 = read_byte_timeout(25);
            if (b3 == '~') {
                if (b2 == '3') return 1006;
                if (b2 == '1' || b2 == '7') return 1007;
                if (b2 == '4' || b2 == '8') return 1008;
                if (b2 == '5') return 1009;
                if (b2 == '6') return 1010;
            }
        }
        return -1;
    }
    if (b1 == 'O') {
        int b2 = read_byte_timeout(25);
        if (b2 == 'A') return 1001;
        if (b2 == 'B') return 1002;
        if (b2 == 'D') return 1003;
        if (b2 == 'C') return 1004;
        if (b2 == 'H') return 1007;
        if (b2 == 'F') return 1008;
        return -1;
    }
    return 27;
}

int32_t fontlab_exec_self(const char *path, const char *updated_msg) {
    if (updated_msg && updated_msg[0] != '\0') {
        setenv("FONTLAB_UPDATED", updated_msg, 1);
    }
    char *const argv[] = { (char *)path, NULL };
    execv(path, argv);
    return -1;
}

/* Streaming /proc/<pid>/maps shim check: returns bitmask:
 *   bit 0 (1): maps fontlab-text-shim.so (LD_PRELOAD)
 *   bit 1 (2): maps fontlab/libpango-1.0.so.0 (OS-wide proxy)
 *   bit 2 (4): mapped shim is marked (deleted)
 */
int32_t fontlab_pid_maps_shim(const char *maps_path) {
    int fd = open(maps_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[16384];
    size_t carry = 0;
    int32_t flags = 0;
    for (;;) {
        ssize_t n = read(fd, buf + carry, sizeof(buf) - 1 - carry);
        if (n <= 0) break;
        size_t total = carry + (size_t)n;
        buf[total] = '\0';
        char *line = buf;
        char *end = buf + total;
        char *nl;
        while ((nl = memchr(line, '\n', (size_t)(end - line))) != NULL) {
            size_t len = (size_t)(nl - line);
            int hit = 0;
            if (memmem(line, len, "fontlab-text-shim.so", 20) != NULL) {
                flags |= 1;
                hit = 1;
            }
            if (memmem(line, len, "fontlab/libpango-1.0.so.0", 25) != NULL) {
                flags |= 2;
                hit = 1;
            }
            if (hit && memmem(line, len, "(deleted)", 9) != NULL) {
                flags |= 4;
                close(fd);
                return flags;
            }
            line = nl + 1;
        }
        carry = (size_t)(end - line);
        if (carry >= sizeof(buf) - 1) carry = 0;
        else if (carry > 0) memmove(buf, line, carry);
    }
    if (carry > 0) {
        int hit = 0;
        if (memmem(buf, carry, "fontlab-text-shim.so", 20) != NULL) { flags |= 1; hit = 1; }
        if (memmem(buf, carry, "fontlab/libpango-1.0.so.0", 25) != NULL) { flags |= 2; hit = 1; }
        if (hit && memmem(buf, carry, "(deleted)", 9) != NULL) flags |= 4;
    }
    close(fd);
    return flags;
}

/* Locate real system libpango-1.0.so.0 (skipping any /fontlab/ proxy dir). */
int32_t fontlab_real_pango_path(char *out, int32_t cap) {
    static const char *cands[] = {
        "/usr/lib/libpango-1.0.so.0",
        "/usr/lib64/libpango-1.0.so.0",
        "/usr/lib/x86_64-linux-gnu/libpango-1.0.so.0",
        "/usr/lib/aarch64-linux-gnu/libpango-1.0.so.0",
        NULL
    };
    if (!out || cap <= 1) return 0;
    for (int i = 0; cands[i]; i++) {
        if (access(cands[i], R_OK) == 0) {
            size_t len = strlen(cands[i]);
            if ((int32_t)len < cap) {
                memcpy(out, cands[i], len + 1);
                return (int32_t)len;
            }
        }
    }
    return 0;
}

/* Fast parallel C directory walker for Chromium/Electron/CEF app discovery.
 * Input: newline-separated "<root>\t<max_depth>" lines.
 * Output: newline-separated "<label>\t<binary>\t<realpath>" lines into out_buf.
 */
static int disc_is_helper_exe(const char *name) {
    size_t len = strlen(name);
    if (!strcmp(name, "chrome_crashpad_handler") ||
        !strcmp(name, "nacl_helper") ||
        !strcmp(name, "nacl_helper_bootstrap")) return 1;
    return len >= 17 && !strcmp(name + len - 17, "_crashpad_handler");
}

static int disc_is_shared_lib(const char *name) {
    size_t len = strlen(name);
    if (len >= 3 && !strcmp(name + len - 3, ".so")) return 1;
    return strstr(name, ".so.") != NULL;
}

static int disc_lib_matches(const char *name) {
    return !strncmp(name, "libcef.so", 9) ||
           !strncmp(name, "libelectron", 11) ||
           !strncmp(name, "libskia.so", 10);
}

static int disc_skip_dir(const char *name) {
    if (!strncmp(name, "python", 6) || !strncmp(name, "perl", 4) ||
        !strncmp(name, "gcc-", 4) || !strncmp(name, "llvm", 4) ||
        !strncmp(name, "qt", 2) || !strncmp(name, "gtk-", 4) ||
        !strncmp(name, "kf", 2) || !strncmp(name, "gstreamer", 9))
        return 1;
    static const char *const skips[] = {
        "icons", "locale", "locales", "man", "doc", "docs", "info", "fonts",
        "terminfo", "zoneinfo", "modules", "firmware", "kbd", "i18n", "vim",
        "nvim", "help", "mime", "sounds", "themes", "backgrounds", "wallpapers",
        "texlive", "texmf", "gtk-doc", "gir-1.0", "gettext", "groff", "perl5",
        "ruby", "go", "rustlib", "gcc", "clang", "node_modules", "__pycache__",
        ".git", ".cache", "Trash", "Cache", "Code Cache", "GPUCache", "IndexedDB",
        "Local Storage", "Session Storage", "Service Worker", "blob_storage",
        "DawnCache", "GrShaderCache", "ShaderCache", "GraphiteDawnCache",
        "Extensions", "Crash Reports", "BrowserMetrics", "Safe Browsing",
        "Default", "Profile 1", "Profile 2", "SingletonSocket", "WidevineCdm",
        "applications", "appdata", "metainfo", "licenses", "bash-completion",
        "zsh", "fish", "aclocal", "pkgconfig", "cmake", "meson", "vala",
        "gconv", "dri", "vdpau", "va", "gio", "gdk-pixbuf-2.0", "systemd",
        "udev", "dbus-1", "polkit-1", "alsa", "pipewire", "wireplumber",
        "vulkan", "mesa_shader_cache", "mesa_shader_cache_db", "GLCache",
        "mise", "Steam", "steam", "flatpak", "containers", "fontlab",
        "fontconfig", "BraveSoftware", "google-chrome", "mozilla", "zen",
        "ca-certificates", "hwdata", "iso-codes", "xml", "sgml", "hunspell",
        "myspell", "aspell", "dict", "X11", "wayland-sessions", "xsessions",
        "qml", "qml2", "site-packages", "dist-packages", "uv", "pip",
        "cargo", "rustup", "npm", "pnpm", "yarn", "jvm", "java",
        "emacs", "git-core", "gnupg", "openssh", "ssl", "grub", "initcpio",
        "pulse", "dconf", "ibus", "autostart", "menus", "chromium", "sessionData",
        "User", "CachedData", "CachedExtensionVSIXs", "WebStorage", "Network",
        "Shared Dictionary", "libreoffice", "gimp", "vlc", "obs-studio", "blender",
        "inkscape", "t3", "obsidian",
        NULL
    };
    for (int i = 0; skips[i]; i++) {
        if (!strcmp(name, skips[i])) return 1;
    }
    return 0;
}

static int disc_elf_head_ok(int dirfd, const char *name) {
    int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char h[4];
    ssize_t n = read(fd, h, 4);
    close(fd);
    return n == 4 && h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F';
}

struct disc_out {
    pthread_mutex_t *mu;
    char *buf;
    size_t len;
    size_t cap;
};

static void disc_append(struct disc_out *out, const char *label, const char *bin, const char *rp) {
    size_t need = strlen(label) + 1 + strlen(bin) + 1 + strlen(rp) + 1;
    pthread_mutex_lock(out->mu);
    if (out->len + need < out->cap) {
        int n = snprintf(out->buf + out->len, out->cap - out->len, "%s\t%s\t%s\n", label, bin, rp);
        if (n > 0) out->len += (size_t)n;
    }
    pthread_mutex_unlock(out->mu);
}

static void disc_walk(const char *dir, int depth, int max_depth, struct disc_out *out) {
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return;

    /* 1-syscall fast check for icudtl.dat without allocating DirEntries. */
    struct stat ist;
    if (fstatat(dfd, "icudtl.dat", &ist, 0) == 0 && !S_ISDIR(ist.st_mode)) {
        DIR *d = fdopendir(dfd);
        if (!d) { close(dfd); return; }
        int df = dirfd(d);
        char *libs[16]; int nlibs = 0;
        char *bins[16]; int nbins = 0;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            const char *nm = ent->d_name;
            if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) continue;
            if (ent->d_type == DT_DIR || ent->d_type == DT_LNK) continue;
            if (disc_lib_matches(nm)) {
                struct stat st;
                if (fstatat(df, nm, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode)) {
                    if (nlibs < 16) libs[nlibs++] = strdup(nm);
                }
            } else if (nlibs == 0 && strcmp(nm, "chromedriver") != 0 &&
                       !disc_is_helper_exe(nm) && !disc_is_shared_lib(nm)) {
                struct stat st;
                if (fstatat(df, nm, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                    S_ISREG(st.st_mode) && st.st_size >= 20LL * 1024 * 1024 &&
                    disc_elf_head_ok(df, nm)) {
                    if (nbins < 16) bins[nbins++] = strdup(nm);
                }
            }
        }
        closedir(d);

        const char *slash = strrchr(dir, '/');
        const char *dir_base = slash ? slash + 1 : dir;
        char **chosen = nlibs > 0 ? libs : bins;
        int nchosen = nlibs > 0 ? nlibs : nbins;
        for (int i = 0; i < nchosen; i++) {
            char full[PATH_MAX], rp[PATH_MAX];
            if (snprintf(full, sizeof(full), "%s/%s", dir, chosen[i]) < (int)sizeof(full)) {
                if (realpath(full, rp)) {
                    const char *label = !strncmp(chosen[i], "lib", 3) ? dir_base : chosen[i];
                    disc_append(out, label, full, rp);
                }
            }
        }
        for (int i = 0; i < nlibs; i++) free(libs[i]);
        for (int i = 0; i < nbins; i++) free(bins[i]);
        return;
    }

    if (depth >= max_depth) {
        close(dfd);
        return;
    }

    DIR *d = fdopendir(dfd);
    if (!d) { close(dfd); return; }
    int df = dirfd(d);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))) continue;
        if (ent->d_type != DT_DIR && ent->d_type != DT_UNKNOWN) continue;
        if (disc_skip_dir(nm)) continue;
        if (ent->d_type == DT_UNKNOWN) {
            struct stat st;
            if (fstatat(df, nm, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode))
                continue;
        }
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", dir, nm) < (int)sizeof(child))
            disc_walk(child, depth + 1, max_depth, out);
    }
    closedir(d);
}

struct disc_job {
    char *root;
    int max_depth;
    struct disc_out *out;
};

static void *disc_worker(void *arg) {
    struct disc_job *j = (struct disc_job *)arg;
    disc_walk(j->root, 0, j->max_depth, j->out);
    return NULL;
}

int32_t fontlab_discover_apps(const char *roots_spec, char *out_buf, int32_t out_cap) {
    if (!roots_spec || !out_buf || out_cap <= 1) return 0;
    out_buf[0] = '\0';
    char *copy = strdup(roots_spec);
    if (!copy) return 0;
    struct disc_job jobs[32];
    int njobs = 0;
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    struct disc_out out = { .mu = &mu, .buf = out_buf, .len = 0, .cap = (size_t)out_cap };

    char *p = copy;
    while (*p && njobs < 32) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *tab = strchr(p, '\t');
        if (tab) {
            *tab = '\0';
            jobs[njobs].root = p;
            jobs[njobs].max_depth = atoi(tab + 1);
            jobs[njobs].out = &out;
            njobs++;
        }
        if (!nl) break;
        p = nl + 1;
    }

    pthread_t th[32];
    int started[32] = {0};
    for (int i = 0; i < njobs; i++) {
        if (njobs > 1 && pthread_create(&th[i], NULL, disc_worker, &jobs[i]) == 0)
            started[i] = 1;
        else
            disc_walk(jobs[i].root, 0, jobs[i].max_depth, &out);
    }
    for (int i = 0; i < njobs; i++) {
        if (started[i]) pthread_join(th[i], NULL);
    }
    pthread_mutex_destroy(&mu);
    free(copy);
    out_buf[out.len] = '\0';
    return (int32_t)out.len;
}

/* Lightweight async subprocess runner (posix_spawn + pipe) so apply/doctor can overlap
 * `gsettings` (~2-4 ms) with filesystem work. Up to 4 concurrent slots.
 */
struct bg_slot {
    pid_t pid;
    int fd;
    int active;
};
static struct bg_slot bg_slots[4];

int32_t fontlab_bg_spawn3(const char *prog, const char *a1, const char *a2) {
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        if (!bg_slots[i].active) { slot = i; break; }
    }
    if (slot < 0) return -1;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);
    char *argv[4];
    argv[0] = (char *)prog;
    argv[1] = (a1 && *a1) ? (char *)a1 : NULL;
    argv[2] = (argv[1] && a2 && *a2) ? (char *)a2 : NULL;
    argv[3] = NULL;
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, prog, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    if (rc != 0 || pid <= 0) {
        close(pfd[0]);
        return -1;
    }
    bg_slots[slot].pid = pid;
    bg_slots[slot].fd = pfd[0];
    bg_slots[slot].active = 1;
    return slot;
}

int32_t fontlab_bg_collect(int32_t slot, char *out_buf, int32_t out_cap) {
    if (slot < 0 || slot >= 4 || !bg_slots[slot].active) return -1;
    int fd = bg_slots[slot].fd;
    pid_t pid = bg_slots[slot].pid;
    bg_slots[slot].active = 0;
    size_t total = 0;
    if (out_buf && out_cap > 0) {
        while (total + 1 < (size_t)out_cap) {
            ssize_t n = read(fd, out_buf + total, (size_t)out_cap - 1 - total);
            if (n < 0) { if (errno == EINTR) continue; break; }
            if (n == 0) break;
            total += (size_t)n;
        }
        out_buf[total] = '\0';
    }
    /* Drain any excess stdout so child never blocks on SIGPIPE/write. */
    char drain[1024];
    while (read(fd, drain, sizeof(drain)) > 0) {}
    close(fd);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return (int32_t)total;
}
