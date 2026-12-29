// qcam: borrow the quest's camera buffers from the sensors HAL once, then read them
// directly. the HAL keeps every camera frame as a dma-buf. those can't be read from another
// process (process_vm_readv faults on them), so we ptrace the HAL just long enough to make it
// send us the buffer fds over a socket. after that we own the fds and map them ourselves, so
// reading frames is plain userspace with nothing paused.
#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <linux/sockios.h>
#include <sys/un.h>
#include <poll.h>
#include <time.h>
#include <pthread.h>
#include <stdatomic.h>

#include "../src/squeeze.h"

// one strip of one picture to pack
struct pack_job {
    const uint8_t* src;  // the camera's own 640x480 picture
    int factor, top;     // rows start here in the smaller one
    int w, h;
    uint8_t *img, *out;  // out starts with its size
    size_t len;          // to send, size included
    atomic_int done;
};
struct pack_run {
    struct pack_job** jobs;
    int n;
    atomic_int next;
};
static void pack_one(struct pack_job* j) {
    for (int y = 0; y < j->h; y++) {
        const uint8_t* row = j->src + (size_t)(j->top + y) * j->factor * 640;
        uint8_t* o = j->img + (size_t)y * j->w;
        if (j->factor == 1) memcpy(o, row, j->w);
        else for (int x = 0; x < j->w; x++) o[x] = row[x * j->factor];
    }
    // the top bit marks a strip sent as is, if packing didn't make it smaller
    uint32_t raw = (uint32_t)(j->w * j->h), size = (uint32_t)sq_pack(j->img, j->w, j->h, j->out + 4);
    if (size >= raw) {
        memcpy(j->out + 4, j->img, raw);
        size = raw | 0x80000000u;
    }
    memcpy(j->out, &size, 4);
    j->len = 4 + (size & 0x7fffffffu);
    atomic_store(&j->done, 1);
}
static int pack_next(struct pack_run* r) {
    int i = atomic_fetch_add(&r->next, 1);
    if (i >= r->n) return 0;
    pack_one(r->jobs[i]);
    return 1;
}
static void* pack_some(void* arg) {
    while (pack_next(arg)) {}
    return NULL;
}

#include <sys/wait.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

// arm64 syscall numbers
enum { SYS_socket = 198, SYS_connect = 203, SYS_sendmsg = 211, SYS_close = 57, SYS_mmap_ = 222 };

#define MAX_FDS 256
#define STREAM_W 640
#define STREAM_H 480
#define IMG_BYTES ((size_t)STREAM_W * STREAM_H)  // 307200, a 640x480 grayscale frame
#define NC 4                                     // cameras shown in the 2x2 grid
#undef NSIG
#define NSIG 192                                 // 16x12 content signature

static int writeall(int fd, const void* buf, size_t n) {
    const char* p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) return -1;  // peer gone
        p += w; n -= w;
    }
    return 0;
}

// packs strips on four threads, this one included, and sends each in order as soon as it's ready,
// so the wifi is already busy with the first while the rest are being packed
static int pack_and_send(int fd, struct pack_job** jobs, int n, uint64_t* sent) {
    enum { kHelpers = 3 };
    struct pack_run run = {jobs, n, 0};
    pthread_t t[kHelpers];
    int started = 0, bad = 0;
    for (int i = 0; i < n; i++) atomic_store(&jobs[i]->done, 0);
    while (started < kHelpers && !pthread_create(&t[started], NULL, pack_some, &run)) started++;
    for (int i = 0; i < n && !bad; i++) {
        while (!atomic_load(&jobs[i]->done))
            if (!pack_next(&run)) usleep(100);
        bad = writeall(fd, jobs[i]->out, jobs[i]->len);
        *sent += jobs[i]->len;
    }
    if (bad) atomic_store(&run.next, n);
    for (int i = 0; i < started; i++) pthread_join(t[i], NULL);
    return bad;
}

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

// a viewer has to send this before it gets any pictures, so nobody else on the network can watch.
// whoever starts the helper picks it and passes it in QCAM_KEY
#define KEY_MIN 16
#define KEY_MAX 64
static char view_key[KEY_MAX + 1];
static size_t view_key_len;

static int knows_key(int fd) {
    char got[KEY_MAX];
    size_t n = 0;
    long long end = now_ms() + 2000;
    while (n < view_key_len) {
        long long left = end - now_ms();
        struct pollfd p = {fd, POLLIN, 0};
        if (left <= 0 || poll(&p, 1, (int)left) <= 0) return 0;
        ssize_t r = read(fd, got + n, view_key_len - n);
        if (r <= 0) return 0;
        n += r;
    }
    // looks at every letter, so the time it takes gives nothing away
    unsigned char diff = 0;
    for (size_t i = 0; i < view_key_len; i++) diff |= got[i] ^ view_key[i];
    return diff == 0;
}

// waits for a viewer with the right key; gives up after a while with nobody, so a helper left
// behind (the pc went away, steamvr was closed without stopping it) doesn't linger
static int accept_viewer(int ls) {
    long long end = now_ms() + 120 * 1000;
    for (;;) {
        long long left = end - now_ms();
        struct pollfd p = {ls, POLLIN, 0};
        if (left <= 0 || poll(&p, 1, (int)left) <= 0) return -1;
        int fd = accept(ls, 0, 0);
        if (fd < 0) continue;
        if (knows_key(fd)) return fd;
        close(fd);
        fprintf(stderr, "turned away a viewer without the key\n");
    }
}

static long ptr(int req, pid_t pid, void* addr, void* data) { return ptrace(req, pid, addr, data); }

// nearest-neighbour downsample of a 640x480 frame by an integer factor
static void downsample(const uint8_t* src, int f, uint8_t* out) {
    int ow = STREAM_W / f, oh = STREAM_H / f;
    for (int oy = 0; oy < oh; oy++)
        for (int ox = 0; ox < ow; ox++)
            out[oy * ow + ox] = src[(oy * f) * STREAM_W + ox * f];
}

// a 16x12 grid of samples plus their spatial variance, to tell live cameras from blank buffers
static void sig_var(const uint8_t* buf, float* sig, float* var) {
    float mean = 0;
    int i = 0;
    for (int by = 0; by < 12; by++)
        for (int bx = 0; bx < 16; bx++) {
            sig[i] = buf[(by * 40) * STREAM_W + bx * 40];
            mean += sig[i++];
        }
    mean /= NSIG;
    float v = 0;
    for (int k = 0; k < NSIG; k++) { float d = sig[k] - mean; v += d * d; }
    *var = v / NSIG;
}

// fingerprint of a frame: 128 pixels from each of 30 rows. catches even sensor noise, so a covered
// (near-black) camera still shows up as getting new frames
static uint64_t frame_hash(const uint8_t* buf) {
    uint64_t h = 1469598103934665603ULL;
    for (int y = 8; y < STREAM_H; y += 16) {
        const uint64_t* row = (const uint64_t*)(buf + y * STREAM_W + 256);
        for (int k = 0; k < 16; k++) h = (h ^ row[k]) * 1099511628211ULL;
    }
    return h;
}

#define PER_CAM 10

// average brightness over the whole frame, dense enough that noise barely moves it
static float frame_level(const uint8_t* buf) {
    uint32_t s = 0;
    for (size_t p = 0; p < IMG_BYTES; p += 61) s += buf[p];
    return s / (IMG_BYTES / 61.0f);
}

// split a camera's buffers into bright room pictures and dark tracking ones. in a dim room the
// two are only a few levels apart (both sit near the sensor's black level), so this goes by each
// buffer's smoothed level and skips buffers the camera has stopped using, whose old pictures
// would throw the split off. if they all look alike (covered camera) keep the last split
static void classify(const float* bright, const int* live, int* room, int c) {
    int base = c * PER_CAM, n = 0;
    for (int i = base; i < base + PER_CAM; i++) n += live[i];
    float lo = 1e9f, hi = -1e9f;
    for (int i = base; i < base + PER_CAM; i++) {
        if (n >= 2 && !live[i]) continue;
        if (bright[i] < lo) lo = bright[i];
        if (bright[i] > hi) hi = bright[i];
    }
    if (hi - lo < 1) return;
    for (int i = base; i < base + PER_CAM; i++) room[i] = (n < 2 || live[i]) && bright[i] > (lo + hi) / 2;
}

// find a process by the start of its argv[0]
static pid_t find_pid(const char* name) {
    DIR* d = opendir("/proc");
    struct dirent* e;
    pid_t self = getpid(), found = 0;
    while ((e = readdir(d))) {
        pid_t p = atoi(e->d_name);
        if (p <= 0 || p == self) continue;
        char path[64], buf[256] = {0};
        snprintf(path, sizeof path, "/proc/%d/cmdline", p);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        int n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n > 0 && strstr(buf, name)) { found = p; break; }
    }
    closedir(d);
    return found;
}

// pick a thread that isn't the main one, so the camera/main threads keep running
static pid_t pick_thread(pid_t pid) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task", pid);
    DIR* d = opendir(path);
    struct dirent* e;
    pid_t pick = pid, fallback = pid;
    while ((e = readdir(d))) {
        pid_t t = atoi(e->d_name);
        if (t <= 0 || t == pid) continue;
        char cp[96], comm[64] = {0};
        snprintf(cp, sizeof cp, "/proc/%d/task/%d/comm", pid, t);
        int fd = open(cp, O_RDONLY);
        if (fd >= 0) { read(fd, comm, sizeof comm - 1); close(fd); }
        if (!strncmp(comm, "binder", 6)) { pick = t; break; }
        fallback = t;
    }
    closedir(d);
    return pick != pid ? pick : fallback;
}

// the HAL's open camera dma-buf fds, newest-looking first isn't knowable yet, so just list them
static int list_dmabuf_fds(pid_t pid, int* out, int max) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/fd", pid);
    DIR* d = opendir(path);
    struct dirent* e;
    int n = 0;
    while ((e = readdir(d)) && n < max) {
        int fd = atoi(e->d_name);
        if (fd <= 0) continue;
        char lp[96], tgt[128] = {0};
        snprintf(lp, sizeof lp, "/proc/%d/fd/%d", pid, fd);
        int k = readlink(lp, tgt, sizeof tgt - 1);
        if (k > 0 && strstr(tgt, "dmabuf")) out[n++] = fd;
    }
    closedir(d);
    return n;
}

// an existing `svc #0` in libc, so we can drive syscalls by pointing pc at it
static uint64_t find_svc(pid_t pid) {
    char mp[64];
    snprintf(mp, sizeof mp, "/proc/%d/maps", pid);
    FILE* f = fopen(mp, "r");
    char line[512];
    uint64_t start = 0, size = 0;
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, "r-xp") && strstr(line, "libc.so")) {
            uint64_t s, e;
            if (sscanf(line, "%lx-%lx", &s, &e) == 2) { start = s; size = e - s; break; }
        }
    }
    fclose(f);
    if (!size) return 0;
    char memp[64];
    snprintf(memp, sizeof memp, "/proc/%d/mem", pid);
    int fd = open(memp, O_RDONLY);
    if (fd < 0) return 0;
    uint8_t* buf = malloc(size);
    uint64_t svc = 0;
    if (pread(fd, buf, size, start) > 0) {
        for (uint64_t i = 0; i + 4 <= size; i += 4)
            if (buf[i] == 0x01 && buf[i + 1] == 0x00 && buf[i + 2] == 0x00 && buf[i + 3] == 0xd4) {
                svc = start + i;
                break;
            }
    }
    free(buf);
    close(fd);
    return svc;
}

#define NREGS 34
#define R_PC 32
static uint64_t g_saved[NREGS];
static uint64_t g_svc;
static pid_t g_tid;

static int get_regs(uint64_t* r) {
    struct iovec io = {r, NREGS * 8};
    return ptr(PTRACE_GETREGSET, g_tid, (void*)NT_PRSTATUS, &io);
}
static int set_regs(uint64_t* r) {
    struct iovec io = {r, NREGS * 8};
    return ptr(PTRACE_SETREGSET, g_tid, (void*)NT_PRSTATUS, &io);
}

// run one syscall in the target by single-stepping its existing svc
static uint64_t rsys(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    uint64_t r[NREGS];
    memcpy(r, g_saved, sizeof r);
    r[8] = nr;
    r[0] = a0; r[1] = a1; r[2] = a2; r[3] = a3; r[4] = a4; r[5] = a5;
    r[R_PC] = g_svc;
    set_regs(r);
    ptr(PTRACE_SINGLESTEP, g_tid, 0, 0);
    int ws;
    waitpid(g_tid, &ws, __WALL);
    uint64_t out[NREGS];
    get_regs(out);
    return out[0];
}

// pokes into the traced thread; threads share the address space but ptrace needs the right tid
static void poke_bytes(uint64_t addr, const void* data, size_t len) {
    const uint8_t* b = data;
    for (size_t i = 0; i < len; i += 8) {
        uint64_t word = 0;
        size_t n = len - i < 8 ? len - i : 8;
        memcpy(&word, b + i, n);
        ptr(PTRACE_POKEDATA, g_tid, (void*)(addr + i), (void*)word);
    }
}

// file offset-free address of an exported symbol, read from the library on disk
static uint64_t elf_sym(const char* path, const char* name) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    fstat(fd, &st);
    uint8_t* m = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return 0;
    Elf64_Ehdr* eh = (Elf64_Ehdr*)m;
    Elf64_Shdr* sh = (Elf64_Shdr*)(m + eh->e_shoff);
    uint64_t out = 0;
    for (int i = 0; i < eh->e_shnum && !out; i++) {
        if (sh[i].sh_type != SHT_DYNSYM) continue;
        Elf64_Sym* sym = (Elf64_Sym*)(m + sh[i].sh_offset);
        const char* str = (const char*)(m + sh[sh[i].sh_link].sh_offset);
        for (uint64_t k = 0; k < sh[i].sh_size / sizeof(Elf64_Sym); k++)
            if (sym[k].st_value && !strcmp(str + sym[k].st_name, name)) { out = sym[k].st_value; break; }
    }
    munmap(m, st.st_size);
    return out;
}

// base address and path of a library mapped in the target
static uint64_t lib_base(pid_t pid, const char* lib, char* path_out) {
    char mp[64], line[512];
    snprintf(mp, sizeof mp, "/proc/%d/maps", pid);
    FILE* f = fopen(mp, "r");
    if (!f) return 0;
    uint64_t base = 0;
    while (fgets(line, sizeof line, f)) {
        char* p = strchr(line, '/');
        if (!p) continue;
        p[strcspn(p, "\n")] = 0;
        size_t n = strlen(p), l = strlen(lib);
        if (n < l || strcmp(p + n - l, lib) || p[n - l - 1] != '/') continue;
        uint64_t s, off;
        if (sscanf(line, "%lx-%*s %*s %lx", &s, &off) == 2 && off == 0) { base = s; strcpy(path_out, p); break; }
    }
    fclose(f);
    return base;
}

static pid_t find_pid_exact(const char* name) {
    DIR* d = opendir("/proc");
    struct dirent* e;
    pid_t found = 0;
    while ((e = readdir(d))) {
        pid_t p = atoi(e->d_name);
        if (p <= 0) continue;
        char path[64], buf[256] = {0};
        snprintf(path, sizeof path, "/proc/%d/cmdline", p);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        int n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n > 0 && !strcmp(buf, name)) { found = p; break; }
    }
    closedir(d);
    return found;
}

// call fn(a0, a1) in the stopped thread; it returns to address 0 and faults, which ends the call
static int64_t rcall(uint64_t fn, uint64_t a0, uint64_t a1, int* ok) {
    uint64_t r[NREGS];
    memcpy(r, g_saved, sizeof r);
    r[0] = a0; r[1] = a1; r[30] = 0;
    r[31] = (g_saved[31] - 0x800) & ~0xfULL;
    r[R_PC] = fn;
    set_regs(r);
    ptr(PTRACE_CONT, g_tid, 0, 0);
    *ok = 0;
    for (;;) {
        int ws;
        if (waitpid(g_tid, &ws, __WALL) < 0 || !WIFSTOPPED(ws)) return 0;
        int sig = WSTOPSIG(ws);
        uint64_t out[NREGS];
        get_regs(out);
        if (sig == SIGSEGV && out[R_PC] == 0) { *ok = 1; return out[0]; }
        if (sig == SIGSEGV || sig == SIGBUS) { fprintf(stderr, "crashed at %lx\n", out[R_PC]); return 0; }
        ptr(PTRACE_CONT, g_tid, 0, (void*)(long)(sig == SIGSTOP ? 0 : sig));
    }
}

// load a library into a running app: qcam inject <process name> <library path> [wait seconds]
static int do_inject(const char* name, const char* lib, int wait_s) {
    pid_t pid = 0;
    for (int i = 0; i < wait_s * 100 && !pid; i++) {
        pid = find_pid_exact(name);
        if (!pid) usleep(10000);
    }
    if (!pid) { fprintf(stderr, "%s isn't running\n", name); return 1; }
    char dlpath[256] = {0};
    uint64_t base = lib_base(pid, "libdl.so", dlpath);
    uint64_t off = base ? elf_sym(dlpath, "dlopen") : 0;
    if (!off) { fprintf(stderr, "no dlopen in %s\n", name); return 1; }
    g_tid = pick_thread(pid);
    g_svc = find_svc(pid);
    if (!g_svc) { fprintf(stderr, "no svc in libc\n"); return 1; }
    if (ptr(PTRACE_ATTACH, g_tid, 0, 0)) { perror("attach"); return 1; }
    int ws;
    waitpid(g_tid, &ws, __WALL);
    get_regs(g_saved);
    int ok = 0;
    int64_t handle = 0;
    uint64_t scratch = rsys(SYS_mmap_, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (scratch <= 0xFFFFFFFFFFFFF000ULL) {
        poke_bytes(scratch, lib, strlen(lib) + 1);
        handle = rcall(base + off, scratch, 2 /* RTLD_NOW */, &ok);
        rsys(215 /* munmap */, scratch, 4096, 0, 0, 0, 0);
    }
    set_regs(g_saved);
    ptr(PTRACE_DETACH, g_tid, 0, 0);
    fprintf(stderr, "pid=%d tid=%d dlopen -> %lx%s\n", pid, g_tid, handle, ok ? "" : " (call failed)");
    return handle ? 0 : 1;
}

int main(int argc, char** argv) {
    // usage: qcam [stream|tcp|net|probe|diag|rate] [factor] [port] [camera mask] [top factor] [pack]
    const char* mode = argc > 1 ? argv[1] : "stream";
    if (!strcmp(mode, "inject") && argc > 3) return do_inject(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 0);
    if (!strcmp(mode, "net") || !strcmp(mode, "tcp")) {
        const char* k = getenv("QCAM_KEY");
        view_key_len = k ? strlen(k) : 0;
        if (view_key_len < KEY_MIN || view_key_len > KEY_MAX) {
            fprintf(stderr, "failed: QCAM_KEY has to be %d to %d characters\n", KEY_MIN, KEY_MAX);
            return 1;
        }
        memcpy(view_key, k, view_key_len);
    }
    int factor = argc > 2 ? atoi(argv[2]) : 2;
    int interval = argc > 3 ? atoi(argv[3]) : 0;
    int cell_mask = argc > 4 ? atoi(argv[4]) & 15 : 15;  // which cameras to send (bit per camera)
    if (!cell_mask) cell_mask = 15;
    if (factor < 1) factor = 1;
    // the top pair (cells 0 and 3) can go at a lower resolution, since they only fill the edges
    int top_factor = argc > 5 ? atoi(argv[5]) : factor;
    if (top_factor < 1) top_factor = 1;
    // packed pictures take about half the wi-fi time. older viewers don't ask for them
    int pack = argc > 6 && atoi(argv[6]) == 1;
    const char* name = "vendor.oculus.hardware.sensors@1.0-service";
    const char* sockname = "qcam-fds";  // abstract unix socket

    pid_t pid = find_pid(name);
    if (!pid) { fprintf(stderr, "HAL not found\n"); return 1; }

    int hal_fds[MAX_FDS];
    int nfd = list_dmabuf_fds(pid, hal_fds, MAX_FDS);
    fprintf(stderr, "HAL pid=%d, %d dmabuf fds\n", pid, nfd);
    if (nfd == 0) return 1;

    // listen on an abstract socket before we make the HAL connect to it
    int lsock = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    sa.sun_path[0] = 0;
    memcpy(sa.sun_path + 1, sockname, strlen(sockname));
    socklen_t salen = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(sockname);
    if (bind(lsock, (struct sockaddr*)&sa, salen)) { perror("bind"); return 1; }
    listen(lsock, 1);

    g_tid = pick_thread(pid);
    g_svc = find_svc(pid);
    if (!g_svc) { fprintf(stderr, "no svc in libc\n"); return 1; }
    fprintf(stderr, "tid=%d svc=%lx\n", g_tid, g_svc);

    if (ptr(PTRACE_ATTACH, g_tid, 0, 0)) { perror("attach"); return 1; }
    int ws;
    waitpid(g_tid, &ws, __WALL);
    get_regs(g_saved);

    // scratch page in the target to build the socket address, msghdr, iovec and cmsg
    uint64_t scratch = rsys(SYS_mmap_, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (scratch <= 0xFFFFFFFFFFFFF000ULL) {
        // remote socket, connect to our abstract address
        uint64_t rsock = rsys(SYS_socket, AF_UNIX, SOCK_STREAM, 0, 0, 0, 0);
        if ((int64_t)rsock >= 0) {
            // lay out the target's scratch:
            //   [0]    sockaddr_un
            //   [128]  one dummy data byte for the iovec
            //   [136]  iovec {base, len}
            //   [152]  msghdr
            //   [224]  cmsg buffer (cmsghdr + fd ints)
            uint64_t a_data = scratch + 128, a_iov = scratch + 136;
            uint64_t a_msg = scratch + 152, a_cmsg = scratch + 224;

            uint8_t page[4096] = {0};
            *(uint16_t*)(page + 0) = AF_UNIX;
            memcpy(page + 2 + 1, sockname, strlen(sockname));  // leading NUL for abstract
            page[128] = 1;                                     // dummy data byte
            *(uint64_t*)(page + 136) = a_data;                 // iovec.base
            *(uint64_t*)(page + 144) = 1;                      // iovec.len
            size_t fdbytes = nfd * sizeof(int);
            size_t cmsglen = sizeof(struct cmsghdr) + fdbytes; // CMSG_LEN
            size_t cmsgspace = (cmsglen + 7) & ~7UL;           // CMSG_SPACE (align 8)
            *(uint64_t*)(page + 224 + 0) = cmsglen;            // cmsg_len
            *(int*)(page + 224 + 8) = SOL_SOCKET;              // cmsg_level
            *(int*)(page + 224 + 12) = SCM_RIGHTS;             // cmsg_type
            memcpy(page + 224 + 16, hal_fds, fdbytes);         // the HAL's own fd numbers
            *(uint64_t*)(page + 152 + 16) = a_iov;             // msg_iov
            *(uint64_t*)(page + 152 + 24) = 1;                 // msg_iovlen
            *(uint64_t*)(page + 152 + 32) = a_cmsg;            // msg_control
            *(uint64_t*)(page + 152 + 40) = cmsgspace;         // msg_controllen
            poke_bytes(scratch, page, 224 + 16 + fdbytes);

            uint64_t cret = rsys(SYS_connect, rsock, scratch, salen, 0, 0, 0);
            if ((int64_t)cret < 0)
                fprintf(stderr, "remote connect failed (%ld)\n", (int64_t)cret);
            else {
                uint64_t sret = rsys(SYS_sendmsg, rsock, a_msg, 0, 0, 0, 0);
                fprintf(stderr, "remote sendmsg returned %ld\n", (int64_t)sret);
            }
            rsys(SYS_close, rsock, 0, 0, 0, 0, 0);
        } else {
            fprintf(stderr, "remote socket failed\n");
        }
    } else {
        fprintf(stderr, "mmap failed\n");
    }

    set_regs(g_saved);
    ptr(PTRACE_DETACH, g_tid, 0, 0);

    // receive the fds (don't hang forever if the inject didn't connect)
    alarm(5);
    int conn = accept(lsock, 0, 0);
    if (conn < 0) { perror("accept"); return 1; }
    int got[MAX_FDS];
    char cbuf[CMSG_SPACE(MAX_FDS * sizeof(int))];
    char dummy;
    struct iovec iov = {&dummy, 1};
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    ssize_t rn = recvmsg(conn, &msg, 0);
    alarm(0);  // got them: cancel the accept timeout so it can't fire mid-stream
    if (rn < 0) { perror("recvmsg"); return 1; }
    int ngot = 0;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            ngot = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            memcpy(got, CMSG_DATA(c), ngot * sizeof(int));
        }
    fprintf(stderr, "received %d fds\n", ngot);
    if (ngot == 0) return 1;

    // map every buffer that's at least one 640x480 image; the first IMG_BYTES is the picture
    uint8_t* img[MAX_FDS];
    size_t imgsz[MAX_FDS];
    int nimg = 0;
    for (int k = 0; k < ngot; k++) {
        struct stat st;
        if (fstat(got[k], &st) || (size_t)st.st_size < IMG_BYTES) continue;
        void* m = mmap(0, st.st_size, PROT_READ, MAP_SHARED, got[k], 0);
        if (m != MAP_FAILED) { imgsz[nimg] = st.st_size; img[nimg++] = m; }
    }
    fprintf(stderr, "mapped %d image buffers\n", nimg);
    if (nimg == 0) return 1;

    if (!strcmp(mode, "diag")) {
        // which buffers are being written right now? (two reads a moment apart)
        static float s1[MAX_FDS][NSIG], s2[MAX_FDS][NSIG];
        float v;
        for (int i = 0; i < nimg; i++) sig_var(img[i], s1[i], &v);
        struct timespec ts = {0, 60 * 1000000L};
        nanosleep(&ts, NULL);
        for (int i = 0; i < nimg; i++) sig_var(img[i], s2[i], &v);
        int live307 = 0, live385 = 0;
        for (int i = 0; i < nimg; i++) {
            int changed = memcmp(s1[i], s2[i], sizeof s1[i]) != 0;
            if (changed) { if (imgsz[i] == IMG_BYTES) live307++; else live385++; }
        }
        fprintf(stderr, "live (changed in 60ms): %d of size-307200, %d of larger\n", live307, live385);
        // dump headers/trailers of the first larger buffer to look for frame metadata
        for (int i = 0; i < nimg; i++) {
            if (imgsz[i] == IMG_BYTES) continue;
            fprintf(stderr, "larger buf size=%zu, extra=%zu bytes\n", imgsz[i], imgsz[i] - IMG_BYTES);
            fprintf(stderr, "  first 32 bytes:");
            for (int b = 0; b < 32; b++) fprintf(stderr, " %02x", img[i][b]);
            fprintf(stderr, "\n  trailer (at 307200), 64 bytes:");
            for (int b = 0; b < 64; b++) fprintf(stderr, " %02x", img[i][IMG_BYTES + b]);
            fprintf(stderr, "\n");
            break;
        }
        // same trailer region across 3 larger buffers, to spot per-frame counters
        int shown = 0;
        for (int i = 0; i < nimg && shown < 3; i++) {
            if (imgsz[i] == IMG_BYTES) continue;
            size_t extra = imgsz[i] - IMG_BYTES;
            fprintf(stderr, "buf[%d] last 48 bytes:", i);
            for (size_t b = imgsz[i] - 48; b < imgsz[i]; b++) fprintf(stderr, " %02x", img[i][b]);
            fprintf(stderr, " (extra=%zu)\n", extra);
            shown++;
        }
        return 0;
    }

    if (!strcmp(mode, "probe")) {
        for (int i = 0; i < nimg; i++) {
            if (imgsz[i] != IMG_BYTES) continue;
            float sig[NSIG], vr;
            sig_var(img[i], sig, &vr);
            float mean = 0;
            for (int k = 0; k < NSIG; k++) mean += sig[k];
            mean /= NSIG;
            fprintf(stderr, "buf %d: mean=%.0f var=%.0f\n", i, mean, vr);
        }
        return 0;
    }

    // where frames go: stdout for `stream` (adb exec-out), or a tcp client for `tcp`
    // (adb forward tcp:PORT, which carries data much faster than exec-out).
    int out_fd = STDOUT_FILENO, listen_fd = -1;
    int is_net = !strcmp(mode, "net");  // like tcp, but reachable over wifi directly (no adb tunnel)
    if (!strcmp(mode, "tcp") || is_net) {
        int port = interval ? interval : 27800;
        int ls = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in in = {0};
        in.sin_family = AF_INET;
        in.sin_port = htons(port);
        in.sin_addr.s_addr = htonl(is_net ? INADDR_ANY : INADDR_LOOPBACK);
        if (bind(ls, (struct sockaddr*)&in, sizeof in) || listen(ls, 8)) { perror("tcp bind"); return 1; }
        fprintf(stderr, "QCAM_LISTENING port=%d\n", port);
        out_fd = accept_viewer(ls);
        if (out_fd < 0) { fprintf(stderr, "nobody connected, stopping\n"); return 1; }
        listen_fd = ls;  // kept open so a viewer can reconnect without restarting us
        signal(SIGPIPE, SIG_IGN);
        setsockopt(out_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        interval = 0;  // in tcp mode interval was the port, not a pacing delay
    }

    // use only the true 640x480 buffers (the larger ones are a different format, they'd show as
    // stripes). each camera also alternates two exposures: a normal frame that shows the room, and
    // a near-black frame used to track the controllers' IR leds (that was the "black cell with a
    // moving dot"). we only show the room ones.
    uint8_t* cam[MAX_FDS];
    int ncam = 0;
    for (int i = 0; i < nimg; i++)
        if (imgsz[i] == IMG_BYTES) cam[ncam++] = img[i];
    if (ncam == 0) { fprintf(stderr, "no 640x480 camera buffers\n"); return 1; }

    if (!strcmp(mode, "rate")) {
        // how often buffers get new pictures, split by room/dark exposure
        static float ls[MAX_FDS][NSIG];
        int nroom = 0, ndark = 0, ev = 0;
        struct timespec t0, t;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        double tl[4096]; int tn = 0;
        for (int i = 0; i < ncam; i++) { float v; sig_var(cam[i], ls[i], &v); }
        for (;;) {
            clock_gettime(CLOCK_MONOTONIC, &t);
            double el = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
            if (el > 3) break;
            for (int i = 0; i < ncam; i++) {
                float s[NSIG], v, m = 0;
                sig_var(cam[i], s, &v);
                if (!memcmp(s, ls[i], sizeof s)) continue;
                memcpy(ls[i], s, sizeof s);
                for (int k = 0; k < NSIG; k++) m += s[k];
                if (m / NSIG >= 50) { nroom++; if (tn < 4096) tl[tn++] = el * 1000; } else ndark++;
                ev++;
            }
            usleep(500);
        }
        fprintf(stderr, "room changes/s %.1f  dark changes/s %.1f\n", nroom / 3.0, ndark / 3.0);
        for (int i = 1; i < tn && i < 80; i++) fprintf(stderr, "%.1f ", tl[i] - tl[i - 1]);
        fprintf(stderr, "\n");
        return 0;
    }

    int cell_factor[NC], cell_len[NC], outlen = 0;
    for (int c = 0; c < NC; c++) {
        cell_factor[c] = (c == 0 || c == 3) ? top_factor : factor;
        cell_len[c] = (STREAM_W / cell_factor[c]) * (STREAM_H / cell_factor[c]);
        if (cell_len[c] > outlen) outlen = cell_len[c];
    }
    uint8_t* ds = malloc(outlen);
    struct pack_job jobs[NC * SQ_STRIPS];
    for (int c = 0; c < NC; c++) {
        for (int i = 0; i < SQ_STRIPS && pack; i++) {
            struct pack_job* j = &jobs[c * SQ_STRIPS + i];
            int w = STREAM_W / cell_factor[c], h = STREAM_H / cell_factor[c];
            j->w = w;
            j->h = sq_strip_rows(h, i);
            j->factor = cell_factor[c];
            j->top = sq_strip_top(h, i);
            j->img = malloc((size_t)j->w * j->h);
            j->out = malloc(4 + sq_bound(j->w, j->h));
        }
    }
    if (pack) fprintf(stderr, "packing pictures\n");
    uint64_t raw_bytes = 0, sent_bytes = 0;
    long sets_sent = 0;
    static uint64_t hash[MAX_FDS], last[MAX_FDS];
    int have_last[MAX_FDS];
    memset(have_last, 0, sizeof have_last);

    // the HAL keeps 10 buffers per camera, in camera order. each camera alternates room pictures
    // with dark controller-tracking ones, and which slots get which changes from boot to boot, so
    // tell them apart by brightness, kept up to date as frames come in
    if (ncam < NC * PER_CAM) { fprintf(stderr, "only %d camera buffers\n", ncam); return 1; }
    int camof[MAX_FDS], room[MAX_FDS], live[MAX_FDS], cur[NC];
    float bright[MAX_FDS];
    long done_at[MAX_FDS];  // tick each buffer last got a finished picture
    for (int i = 0; i < ncam; i++) {
        camof[i] = i < NC * PER_CAM ? i / PER_CAM : -1;
        room[i] = 1;
        live[i] = 0;
        done_at[i] = 0;
        bright[i] = camof[i] >= 0 ? frame_level(cam[i]) : 0;
    }
    for (int c = 0; c < NC; c++) {
        classify(bright, live, room, c);
        cur[c] = c * PER_CAM;
        while (!room[cur[c]] && cur[c] < (c + 1) * PER_CAM - 1) cur[c]++;
    }
    fprintf(stderr, "room buffers:");
    for (int i = 0; i < NC * PER_CAM; i++) if (room[i]) fprintf(stderr, " %d", i);
    fprintf(stderr, "\n");

    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    int sent[NC], sent_ok = 0;
    uint64_t sent_hash[NC];
    const long pace_ns = 4000000L;  // check every 4ms; a cell is sent as soon as its camera has a new frame

    static long changed_at[MAX_FDS];
    static uint32_t changed_ms[MAX_FDS];  // when each buffer started getting its newest picture
    long tick = 0;
    for (;;) {
        tick++;
        // note when each buffer gets a new picture; one that is still changing is mid-write
        long fresh[MAX_FDS];
        for (int i = 0; i < ncam; i++) {
            if (camof[i] < 0) continue;
            hash[i] = frame_hash(cam[i]);
            int changed = have_last[i] && hash[i] != last[i];
            if (changed && changed_at[i] != tick - 1) {
                struct timespec ct;
                clock_gettime(CLOCK_MONOTONIC, &ct);
                changed_ms[i] = (uint32_t)(ct.tv_sec * 1000 + ct.tv_nsec / 1000000);
            }
            if (!changed && have_last[i] && changed_at[i] == tick - 1) {  // just finished
                float lv = frame_level(cam[i]);
                // the HAL moves which buffers it uses now and then, and one coming back into use
                // may now hold the other kind of picture, so start it over rather than smoothing
                bright[i] = done_at[i] && tick - done_at[i] < 100 ? bright[i] * 0.7f + lv * 0.3f : lv;
                done_at[i] = tick;
            }
            live[i] = done_at[i] && tick - done_at[i] < 250;  // got a picture in the last second
            if (changed) changed_at[i] = tick;
            fresh[i] = have_last[i] && !changed ? changed_at[i] : 0;
            last[i] = hash[i];
            have_last[i] = 1;
        }

        // each cell shows its camera's newest finished room picture
        int pick[NC];
        static int logged[MAX_FDS];
        int moved = 0;
        for (int c = 0; c < NC; c++) classify(bright, live, room, c);
        for (int i = 0; i < NC * PER_CAM; i++) if (room[i] != logged[i]) { moved = 1; logged[i] = room[i]; }
        if (moved) {
            fprintf(stderr, "room buffers now:");
            for (int i = 0; i < NC * PER_CAM; i++) if (room[i]) fprintf(stderr, " %d", i);
            fprintf(stderr, "\n");
        }
        for (int c = 0; c < NC; c++) {
            int best = -1;
            long bf = 0;
            for (int i = 0; i < ncam; i++)
                if (camof[i] == c && room[i] && fresh[i] > bf) { bf = fresh[i]; best = i; }
            if (best >= 0) cur[c] = best;
            pick[c] = cur[c];
        }

        // only send cells that got a new picture; unchanged ones the viewer keeps showing.
        // if wifi is backed up, skip this tick rather than queue frames that'd arrive in a burst.
        int queued = 0;
        if (listen_fd >= 0) {
            char b;
            ssize_t r = recv(out_fd, &b, 1, MSG_DONTWAIT | MSG_PEEK);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) goto client_gone;
        }
        if (out_fd != STDOUT_FILENO) ioctl(out_fd, SIOCOUTQ, &queued);
        if (queued < outlen) {
            uint8_t mask = 0;
            for (int c = 0; c < NC; c++)
                if ((cell_mask & (1 << c)) && (!sent_ok || pick[c] != sent[c] || hash[pick[c]] != sent_hash[c]))
                    mask |= 1 << c;
            if (mask) {
                // header: magic, which cells follow, and when the picture arrived from the camera (ms).
                // the viewer paces frames by it, and steamvr uses it to line passthrough up with head motion
                uint32_t ms = 0;
                for (int c = 0; c < NC; c++)
                    if (mask & (1 << c)) { ms = changed_ms[pick[c]]; break; }
                uint8_t hdr[13];
                memcpy(hdr, pack ? "QC6FRAME" : "QC4FRAME", 8);
                hdr[8] = mask;
                memcpy(hdr + 9, &ms, 4);
                if (writeall(out_fd, hdr, 13)) goto client_gone;
                if (pack) {
                    int njobs = 0;
                    struct pack_job* todo[NC * SQ_STRIPS];
                    for (int c = 0; c < NC; c++) {
                        if (!(mask & (1 << c))) continue;
                        for (int i = 0; i < SQ_STRIPS; i++) {
                            jobs[c * SQ_STRIPS + i].src = cam[pick[c]];
                            todo[njobs++] = &jobs[c * SQ_STRIPS + i];
                        }
                        raw_bytes += cell_len[c];
                    }
                    if (pack_and_send(out_fd, todo, njobs, &sent_bytes)) goto client_gone;
                }
                for (int c = 0; c < NC; c++) {
                    if (!(mask & (1 << c))) continue;
                    if (!pack) {
                        downsample(cam[pick[c]], cell_factor[c], ds);
                        if (writeall(out_fd, ds, cell_len[c])) goto client_gone;
                    }
                    sent[c] = pick[c];
                    sent_hash[c] = hash[pick[c]];
                }
                sent_ok = 1;
                if (pack && ++sets_sent % 1500 == 0)
                    fprintf(stderr, "pictures packed to %.0f%% of their size\n", 100.0 * sent_bytes / raw_bytes);
            }
        }
        if (out_fd == STDOUT_FILENO && getppid() == 1) return 0;  // exec-out: adb died
        if (0) {
        client_gone:
            if (listen_fd < 0) return 0;
            close(out_fd);
            out_fd = accept_viewer(listen_fd);
            if (out_fd < 0) return 0;
            int one = 1;
            setsockopt(out_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            sent_ok = 0;
            clock_gettime(CLOCK_MONOTONIC, &next);
            continue;
        }

        // keep an even cadence so the frame rate stays steady instead of swinging
        next.tv_nsec += pace_ns;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > next.tv_sec || (now.tv_sec == next.tv_sec && now.tv_nsec > next.tv_nsec))
            next = now;  // fell behind (a stall): carry on from now instead of rushing to catch up
        else
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
}
