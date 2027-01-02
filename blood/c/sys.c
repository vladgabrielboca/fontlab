#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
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
static uint64_t cached_dev = 0;
static uint64_t cached_ino = 0;
static int64_t cached_mtime_ns = 0;
static char cached_path[PATH_MAX];
static int cached_inflight = 0;

static int acquire_probe_fn(const char *so_path, probe_fn_t *fn_out) {
    struct stat st;
    pthread_mutex_lock(&probe_lock);
    if (stat(so_path, &st) != 0) {
        pthread_mutex_unlock(&probe_lock);
        return -100;
    }
    int64_t mns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + (int64_t)st.st_mtim.tv_nsec;
    int same = cached_dl &&
               cached_dev == (uint64_t)st.st_dev &&
               cached_ino == (uint64_t)st.st_ino &&
               cached_mtime_ns == mns &&
               strcmp(cached_path, so_path) == 0;
    if (!same) {
        if (cached_dl && cached_inflight == 0) {
            dlclose(cached_dl);
            cached_dl = NULL;
            cached_fn = NULL;
            cached_path[0] = '\0';
        }
        void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            pthread_mutex_unlock(&probe_lock);
            return -100;
        }
        void *raw_sym = dlsym(h, "fontlab_probe_elf");
        if (!raw_sym) {
            dlclose(h);
            pthread_mutex_unlock(&probe_lock);
            return -101;
        }
        probe_fn_t sym = NULL;
        memcpy(&sym, &raw_sym, sizeof(sym));
        cached_dl = h;
        cached_fn = sym;
        cached_dev = (uint64_t)st.st_dev;
        cached_ino = (uint64_t)st.st_ino;
        cached_mtime_ns = mns;
        snprintf(cached_path, sizeof(cached_path), "%s", so_path);
    }
    cached_inflight++;
    *fn_out = cached_fn;
    pthread_mutex_unlock(&probe_lock);
    return 0;
}

static void release_probe_fn(void) {
    pthread_mutex_lock(&probe_lock);
    if (cached_inflight > 0) cached_inflight--;
    pthread_mutex_unlock(&probe_lock);
}

int32_t fontlab_probe_shim(const char *so_path, const char *elf_path) {
    probe_fn_t fn = NULL;
    int rc = acquire_probe_fn(so_path, &fn);
    if (rc != 0) return (int32_t)rc;
    int32_t res = (int32_t)fn(elf_path);
    release_probe_fn();
    return res;
}

/* Probe multiple ELF binaries in parallel using a bounded worker pool (up to 4 threads).
 * Writes each result (int32_t) into out[0..count-1].
 */
struct batch_item {
    const char *path;
    int32_t result;
};

struct batch_pool {
    probe_fn_t fn;
    struct batch_item *items;
    int32_t n;
    int32_t next;
    pthread_mutex_t mu;
};

static void *batch_worker(void *arg) {
    struct batch_pool *pool = (struct batch_pool *)arg;
    for (;;) {
        pthread_mutex_lock(&pool->mu);
        int32_t idx = pool->next++;
        pthread_mutex_unlock(&pool->mu);
        if (idx >= pool->n) break;
        pool->items[idx].result = (int32_t)pool->fn(pool->items[idx].path);
    }
    return NULL;
}

int32_t fontlab_probe_shim_batch(const char *so_path, const char *paths_nl, int32_t warm, int32_t *out, int32_t max_n) {
    if (!so_path || !paths_nl || !out || max_n <= 0) return 0;
    int32_t ret = 0;
    char *saved_warm = NULL;
    int warm_set = 0;
    char *copy = NULL;
    struct batch_item *items = NULL;

    probe_fn_t fn = NULL;
    int rc = acquire_probe_fn(so_path, &fn);
    if (rc != 0) {
        for (int32_t i = 0; i < max_n; i++) out[i] = (int32_t)rc;
        return max_n;
    }

    copy = strdup(paths_nl);
    items = calloc((size_t)max_n, sizeof *items);
    if (!copy || !items) {
        goto done;
    }

    if (warm) {
        const char *prev_warm = getenv("FONTLAB_WARM_CACHE");
        if (prev_warm) {
            saved_warm = strdup(prev_warm);
            if (!saved_warm) goto done;
        }
        setenv("FONTLAB_WARM_CACHE", "1", 1);
        warm_set = 1;
    }

    int32_t n = 0;
    char *p = copy;
    while (*p && n < max_n) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        items[n].path = p;
        items[n].result = -1;
        n++;
        if (!nl) break;
        p = nl + 1;
    }
    if (n <= 1) {
        if (n == 1) items[0].result = (int32_t)fn(items[0].path);
    } else {
        int nworkers = n < 4 ? (int)n : 4;
        struct batch_pool pool = {
            .fn = fn,
            .items = items,
            .n = n,
            .next = 0,
            .mu = PTHREAD_MUTEX_INITIALIZER,
        };
        pthread_t threads[4];
        int started[4] = {0};
        for (int i = 0; i < nworkers; i++) {
            if (pthread_create(&threads[i], NULL, batch_worker, &pool) == 0) {
                started[i] = 1;
            }
        }
        /* Also drain any remaining work if thread creation failed. */
        int any_started = 0;
        for (int i = 0; i < nworkers; i++) any_started |= started[i];
        if (!any_started) batch_worker(&pool);
        for (int i = 0; i < nworkers; i++) {
            if (started[i]) pthread_join(threads[i], NULL);
        }
        pthread_mutex_destroy(&pool.mu);
    }
    for (int32_t i = 0; i < n; i++) {
        out[i] = items[i].result;
    }
    ret = n;

done:
    free(items);
    free(copy);
    if (warm_set) {
        if (saved_warm) setenv("FONTLAB_WARM_CACHE", saved_warm, 1);
        else unsetenv("FONTLAB_WARM_CACHE");
    }
    free(saved_warm);
    release_probe_fn();
    return ret;
}

int32_t fontlab_killpg(int32_t pid, int32_t sig) {
    if (pid <= 0) return -1;
    return killpg((pid_t)pid, sig) == 0 ? 0 : -1;
}

int32_t fontlab_isatty(int32_t fd) {
    return isatty(fd) ? 1 : 0;
}

static struct termios orig_termios;
static struct termios raw_termios;
static volatile sig_atomic_t raw_active = 0;
static volatile sig_atomic_t winch_flag = 0;
static struct sigaction old_sa_winch;
static struct sigaction old_sa_int;
static struct sigaction old_sa_term;
static struct sigaction old_sa_hup;
static struct sigaction old_sa_quit;
static struct sigaction old_sa_tstp;
static struct sigaction old_sa_cont;
static int sigs_installed = 0;

static void handle_winch(int sig) {
    (void)sig;
    winch_flag = 1;
}

static void term_restore_async_safe(void) {
    if (raw_active) {
        raw_active = 0;
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios);
        static const char seq[] = "\x1b[0m\x1b[?25h\x1b[?1049l";
        ssize_t r = write(STDOUT_FILENO, seq, sizeof(seq) - 1);
        (void)r;
    }
}

static void handle_fatal_sig(int sig) {
    term_restore_async_safe();
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigaction(sig, &dfl, NULL);
    raise(sig);
}

static void handle_tstp(int sig) {
    (void)sig;
    term_restore_async_safe();
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigaction(SIGTSTP, &dfl, NULL);
    raise(SIGTSTP);
}

static void handle_cont(int sig) {
    (void)sig;
    if (!raw_active) {
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw_termios) == 0) {
            raw_active = 1;
            static const char seq[] = "\x1b[?1049h\x1b[?25l";
            ssize_t r = write(STDOUT_FILENO, seq, sizeof(seq) - 1);
            (void)r;
        }
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_tstp;
    sigaction(SIGTSTP, &sa, NULL);
    winch_flag = 1;
}

int32_t fontlab_term_enter_raw(void) {
    if (raw_active) return 0;
    if (!isatty(STDIN_FILENO)) return -1;
    if (tcgetattr(STDIN_FILENO, &orig_termios) != 0) return -1;
    raw_termios = orig_termios;
    raw_termios.c_iflag &= ~(uint32_t)(BRKINT | ICRNL | INLCR | IGNCR | INPCK | ISTRIP | IXON | IXOFF | PARMRK);
    raw_termios.c_oflag &= ~(uint32_t)(OPOST);
    raw_termios.c_cflag &= ~(uint32_t)(CSIZE | PARENB);
    raw_termios.c_cflag |= (uint32_t)(CS8);
    raw_termios.c_lflag &= ~(uint32_t)(ECHO | ECHONL | ICANON | IEXTEN | ISIG);
    raw_termios.c_cc[VMIN] = 1;
    raw_termios.c_cc[VTIME] = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_winch;
    sigaction(SIGWINCH, &sa, &old_sa_winch);
    sa.sa_handler = handle_fatal_sig;
    sigaction(SIGINT, &sa, &old_sa_int);
    sigaction(SIGTERM, &sa, &old_sa_term);
    sigaction(SIGHUP, &sa, &old_sa_hup);
    sigaction(SIGQUIT, &sa, &old_sa_quit);
    sa.sa_handler = handle_tstp;
    sigaction(SIGTSTP, &sa, &old_sa_tstp);
    sa.sa_handler = handle_cont;
    sigaction(SIGCONT, &sa, &old_sa_cont);
    sigs_installed = 1;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw_termios) != 0) {
        sigs_installed = 0;
        sigaction(SIGWINCH, &old_sa_winch, NULL);
        sigaction(SIGINT, &old_sa_int, NULL);
        sigaction(SIGTERM, &old_sa_term, NULL);
        sigaction(SIGHUP, &old_sa_hup, NULL);
        sigaction(SIGQUIT, &old_sa_quit, NULL);
        sigaction(SIGTSTP, &old_sa_tstp, NULL);
        sigaction(SIGCONT, &old_sa_cont, NULL);
        return -1;
    }
    raw_active = 1;
    return 0;
}

int32_t fontlab_term_leave_raw(void) {
    int rc = 0;
    if (raw_active) {
        raw_active = 0;
        rc = tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios) == 0 ? 0 : -1;
    }
    if (sigs_installed) {
        sigs_installed = 0;
        sigaction(SIGWINCH, &old_sa_winch, NULL);
        sigaction(SIGINT, &old_sa_int, NULL);
        sigaction(SIGTERM, &old_sa_term, NULL);
        sigaction(SIGHUP, &old_sa_hup, NULL);
        sigaction(SIGQUIT, &old_sa_quit, NULL);
        sigaction(SIGTSTP, &old_sa_tstp, NULL);
        sigaction(SIGCONT, &old_sa_cont, NULL);
    }
    return rc;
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
 *   -3   : EOF / HUP / fatal read error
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
static int pushback_byte = -1;

static int read_byte_timeout(int timeout_ms) {
    if (pushback_byte >= 0) {
        int b = pushback_byte;
        pushback_byte = -1;
        return b;
    }
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r = poll(&pfd, 1, timeout_ms);
    if (r == 0) return -1;
    if (r < 0) {
        if (errno == EINTR) return -1;
        return -3;
    }
    if ((pfd.revents & POLLIN) == 0) {
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) return -3;
        return -1;
    }
    unsigned char ch = 0;
    ssize_t n = read(STDIN_FILENO, &ch, 1);
    if (n == 1) return (int)ch;
    if (n == 0) return (pfd.revents & POLLHUP) ? -3 : -1;
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return -1;
    return -3;
}

int32_t fontlab_term_read_key(int32_t timeout_ms) {
    if (winch_flag) {
        winch_flag = 0;
        return -2;
    }
    int b = read_byte_timeout(timeout_ms);
    if (b == -3) return -3;
    if (b < 0) {
        if (winch_flag) {
            winch_flag = 0;
            return -2;
        }
        return -1;
    }
    if (b != 27) return b;
    int b1 = read_byte_timeout(25);
    if (b1 == -3) return -3;
    if (b1 < 0) return 27;
    if (b1 == '[') {
        /* Consume complete CSI sequence: parameter bytes 0x30..0x3F,
         * intermediate bytes 0x20..0x2F, final byte 0x40..0x7E. */
        int params[16];
        int nparams = 0;
        int final_b = -1;
        for (int i = 0; i < 32; i++) {
            int c = read_byte_timeout(25);
            if (c == -3) return -3;
            if (c < 0) return (i == 0) ? 27 : -1;
            if (c >= 0x40 && c <= 0x7e) {
                final_b = c;
                break;
            }
            if (nparams < 16) params[nparams++] = c;
        }
        if (final_b < 0) return -1;
        if (nparams == 0) {
            if (final_b == 'A') return 1001;
            if (final_b == 'B') return 1002;
            if (final_b == 'D') return 1003;
            if (final_b == 'C') return 1004;
            if (final_b == 'Z') return 1005;
            if (final_b == 'H') return 1007;
            if (final_b == 'F') return 1008;
            return -1;
        }
        if (nparams == 1 && final_b == '~') {
            if (params[0] == '3') return 1006;
            if (params[0] == '1' || params[0] == '7') return 1007;
            if (params[0] == '4' || params[0] == '8') return 1008;
            if (params[0] == '5') return 1009;
            if (params[0] == '6') return 1010;
        }
        return -1;
    }
    if (b1 == 'O') {
        int b2 = read_byte_timeout(25);
        if (b2 == -3) return -3;
        if (b2 == 'A') return 1001;
        if (b2 == 'B') return 1002;
        if (b2 == 'D') return 1003;
        if (b2 == 'C') return 1004;
        if (b2 == 'H') return 1007;
        if (b2 == 'F') return 1008;
        return -1;
    }
    pushback_byte = b1;
    return 27;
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
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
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

/* Check that a candidate shared library matches our host ELF class/machine
 * and is not inside a fontlab proxy directory. */
static int elf_matches_host(const char *path) {
    char rp[PATH_MAX];
    if (realpath(path, rp) && strstr(rp, "/fontlab/") != NULL) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char hdr[20];
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    if (n != (ssize_t)sizeof(hdr)) return 0;
    if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') return 0;
#if UINTPTR_MAX > 0xffffffffULL
    if (hdr[EI_CLASS] != ELFCLASS64) return 0;
#else
    if (hdr[EI_CLASS] != ELFCLASS32) return 0;
#endif
    uint16_t emach = (uint16_t)hdr[18] | ((uint16_t)hdr[19] << 8);
#if defined(__x86_64__)
    if (emach != EM_X86_64) return 0;
#elif defined(__aarch64__)
    if (emach != EM_AARCH64) return 0;
#elif defined(__riscv) && (__riscv_xlen == 64)
    if (emach != EM_RISCV) return 0;
#endif
    return 1;
}

/* Locate real system libpango-1.0.so.0 (matching host ELF arch, skipping any /fontlab/ proxy dir). */
int32_t fontlab_real_pango_path(char *out, int32_t cap) {
    static const char *cands[] = {
        "/usr/lib64/libpango-1.0.so.0",
        "/usr/lib/x86_64-linux-gnu/libpango-1.0.so.0",
        "/usr/lib/aarch64-linux-gnu/libpango-1.0.so.0",
        "/usr/lib/riscv64-linux-gnu/libpango-1.0.so.0",
        "/usr/lib/libpango-1.0.so.0",
        NULL
    };
    if (!out || cap <= 1) return 0;
    for (int i = 0; cands[i]; i++) {
        if (access(cands[i], R_OK) == 0 && elf_matches_host(cands[i])) {
            size_t len = strlen(cands[i]);
            if ((int32_t)len < cap) {
                memcpy(out, cands[i], len + 1);
                return (int32_t)len;
            }
        }
    }
    return 0;
}

/* Verify that /etc/ld.so.cache resolves libpango-1.0.so.0 to proxy_so first
 * (for our host architecture flags). Returns 1 if active in cache, 0 otherwise. */
int32_t fontlab_proxy_in_ldcache(const char *proxy_so) {
    if (!proxy_so || proxy_so[0] != '/') return 0;
    int fd = open("/etc/ld.so.cache", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 64 || st.st_size > 64 * 1024 * 1024) {
        close(fd);
        return 0;
    }
    size_t sz = (size_t)st.st_size;
    unsigned char *map = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return 0;

    int32_t result = 0;
    static const char magic[] = "glibc-ld.so.cache1.1";
    unsigned char *hdr = memmem(map, sz, magic, sizeof(magic) - 1);
    if (hdr) {
        size_t base = (size_t)(hdr - map);
        size_t rem = sz - base;
        if (rem >= 48) {
            uint32_t nlibs = 0;
            memcpy(&nlibs, hdr + 20, 4);
            size_t ents_off = 48;
            if ((uint64_t)nlibs <= (rem - ents_off) / 24ULL) {
                /* Expected architecture flag bits in glibc ld.so.cache:
                 * FLAG_ELF_LIBC6 = 0x0003, FLAG_X8664_LIB64 = 0x0300,
                 * FLAG_AARCH64_LIB64 = 0x0a00, FLAG_RISCV_FLOAT_ABI_DOUBLE = 0x1000. */
                for (uint32_t i = 0; i < nlibs; i++) {
                    const unsigned char *ent = hdr + ents_off + (size_t)i * 24;
                    int32_t flags = 0;
                    uint32_t key = 0, val = 0;
                    memcpy(&flags, ent + 0, 4);
                    memcpy(&key, ent + 4, 4);
                    memcpy(&val, ent + 8, 4);
#if defined(__x86_64__)
                    if ((flags & 0xff00) != 0x0300) continue;
#elif defined(__aarch64__)
                    if ((flags & 0xff00) != 0x0a00) continue;
#endif
                    if ((size_t)key >= rem || (size_t)val >= rem) continue;
                    const char *ks = (const char *)(hdr + key);
                    const char *vs = (const char *)(hdr + val);
                    size_t kmax = rem - (size_t)key;
                    size_t vmax = rem - (size_t)val;
                    if (!memchr(ks, '\0', kmax) || !memchr(vs, '\0', vmax)) continue;
                    if (strcmp(ks, "libpango-1.0.so.0") == 0) {
                        /* First matching entry for our arch wins in glibc ld.so. */
                        result = (strcmp(vs, proxy_so) == 0) ? 1 : 0;
                        break;
                    }
                }
            }
        }
    }
    munmap(map, sz);
    return result;
}

/* Resolve current user's home directory from passwd DB (fallback when HOME is unset/empty). */
int32_t fontlab_home_dir(char *out, int32_t cap) {
    if (!out || cap <= 1) return 0;
    struct passwd pwd;
    struct passwd *res = NULL;
    char buf[4096];
    if (getpwuid_r(getuid(), &pwd, buf, sizeof(buf), &res) != 0 || !res || !res->pw_dir || res->pw_dir[0] != '/') {
        return 0;
    }
    size_t len = strlen(res->pw_dir);
    if ((int32_t)len >= cap) return 0;
    memcpy(out, res->pw_dir, len + 1);
    return (int32_t)len;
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

static int disc_skip_dir(const char *name, int profile_root) {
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
        "mise", "flatpak", "containers", "fontlab", "fontconfig",
        "ca-certificates", "hwdata", "iso-codes", "xml", "sgml", "hunspell",
        "myspell", "aspell", "dict", "X11", "wayland-sessions", "xsessions",
        "qml", "qml2", "site-packages", "dist-packages", "uv", "pip",
        "cargo", "rustup", "npm", "pnpm", "yarn", "jvm", "java",
        "emacs", "git-core", "gnupg", "openssh", "ssl", "grub", "initcpio",
        "pulse", "dconf", "ibus", "autostart", "menus", "sessionData",
        "User", "CachedData", "CachedExtensionVSIXs", "WebStorage", "Network",
        "Shared Dictionary", "libreoffice", "gimp", "vlc", "obs-studio", "blender",
        "inkscape",
        NULL
    };
    for (int i = 0; skips[i]; i++) {
        if (!strcmp(name, skips[i])) return 1;
    }
    /* Profile-only directory names: skip under ~/.config or ~/.cache, but never
     * under install roots (/usr/lib/chromium, /opt/obsidian, /opt/Steam, etc.). */
    if (profile_root) {
        static const char *const profile_skips[] = {
            "chromium", "google-chrome", "BraveSoftware", "mozilla", "zen",
            "Steam", "steam", "t3", "obsidian",
            NULL
        };
        for (int i = 0; profile_skips[i]; i++) {
            if (!strcmp(name, profile_skips[i])) return 1;
        }
    }
    return 0;
}

static int disc_is_profile_root(const char *root) {
    size_t len = strlen(root);
    if (len >= 8 && !strcmp(root + len - 8, "/.config")) return 1;
    if (len >= 7 && !strcmp(root + len - 7, "/.cache")) return 1;
    if (strstr(root, "/.config/") != NULL || strstr(root, "/.cache/") != NULL) return 1;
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

static void disc_walk(const char *dir, int depth, int max_depth, int profile_root, struct disc_out *out) {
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
                    if (nlibs < 16) {
                        char *dup = strdup(nm);
                        if (dup) libs[nlibs++] = dup;
                    }
                }
            } else if (nlibs == 0 && strcmp(nm, "chromedriver") != 0 &&
                       !disc_is_helper_exe(nm) && !disc_is_shared_lib(nm)) {
                struct stat st;
                if (fstatat(df, nm, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                    S_ISREG(st.st_mode) && st.st_size >= 20LL * 1024 * 1024 &&
                    disc_elf_head_ok(df, nm)) {
                    if (nbins < 16) {
                        char *dup = strdup(nm);
                        if (dup) bins[nbins++] = dup;
                    }
                }
            }
        }
        closedir(d);

        const char *slash = strrchr(dir, '/');
        const char *dir_base = slash ? slash + 1 : dir;
        char parent_label[PATH_MAX];
        if (strcmp(dir_base, "cef") == 0 && slash && slash > dir) {
            const char *p = slash - 1;
            while (p > dir && *p != '/') p--;
            const char *pstart = (*p == '/') ? p + 1 : p;
            size_t plen = (size_t)(slash - pstart);
            if (plen > 0 && plen < sizeof(parent_label)) {
                memcpy(parent_label, pstart, plen);
                parent_label[plen] = '\0';
                dir_base = parent_label;
            }
        }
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
        if (disc_skip_dir(nm, profile_root)) continue;
        if (ent->d_type == DT_UNKNOWN) {
            struct stat st;
            if (fstatat(df, nm, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode))
                continue;
        }
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", dir, nm) < (int)sizeof(child))
            disc_walk(child, depth + 1, max_depth, profile_root, out);
    }
    closedir(d);
}

struct disc_job {
    char *root;
    int max_depth;
    int profile_root;
    struct disc_out *out;
};

static void *disc_worker(void *arg) {
    struct disc_job *j = (struct disc_job *)arg;
    disc_walk(j->root, 0, j->max_depth, j->profile_root, j->out);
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
            jobs[njobs].profile_root = disc_is_profile_root(p);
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
            disc_walk(jobs[i].root, 0, jobs[i].max_depth, jobs[i].profile_root, &out);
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
    if (posix_spawn_file_actions_init(&fa) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    int fa_err = 0;
    if (pfd[1] != STDOUT_FILENO) {
        fa_err |= posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
        fa_err |= posix_spawn_file_actions_addclose(&fa, pfd[1]);
    }
    fa_err |= posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (pfd[0] != STDOUT_FILENO && pfd[0] != STDERR_FILENO) {
        fa_err |= posix_spawn_file_actions_addclose(&fa, pfd[0]);
    }
    if (fa_err != 0) {
        posix_spawn_file_actions_destroy(&fa);
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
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

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

int32_t fontlab_bg_collect(int32_t slot, char *out_buf, int32_t out_cap) {
    if (slot < 0 || slot >= 4 || !bg_slots[slot].active) return -1;
    int fd = bg_slots[slot].fd;
    pid_t pid = bg_slots[slot].pid;
    bg_slots[slot].active = 0;

    int64_t deadline = monotonic_ms() + 5000LL;
    int timed_out = 0;
    size_t total = 0;
    char drain[1024];

    for (;;) {
        int64_t rem = deadline - monotonic_ms();
        if (rem <= 0) {
            timed_out = 1;
            break;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            timed_out = 1;
            break;
        }
        if (out_buf && out_cap > 0 && total + 1 < (size_t)out_cap) {
            ssize_t n = read(fd, out_buf + total, (size_t)out_cap - 1 - total);
            if (n < 0) { if (errno == EINTR) continue; break; }
            if (n == 0) break;
            total += (size_t)n;
        } else {
            ssize_t n = read(fd, drain, sizeof(drain));
            if (n < 0) { if (errno == EINTR) continue; break; }
            if (n == 0) break;
        }
    }
    if (out_buf && out_cap > 0) out_buf[total] = '\0';
    close(fd);

    int status = 0;
    pid_t w = -1;
    if (timed_out) {
        kill(pid, SIGKILL);
        do { w = waitpid(pid, &status, 0); } while (w < 0 && errno == EINTR);
        return -1;
    }
    /* Wait for child exit within the same deadline. */
    for (;;) {
        w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (monotonic_ms() >= deadline) {
            kill(pid, SIGKILL);
            do { w = waitpid(pid, &status, 0); } while (w < 0 && errno == EINTR);
            return -1;
        }
        struct timespec ts = { 0, 5000000L }; /* 5 ms */
        nanosleep(&ts, NULL);
    }
    if (w != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return (int32_t)total;
}
