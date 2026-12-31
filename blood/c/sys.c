#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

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
