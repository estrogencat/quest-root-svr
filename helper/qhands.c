// loaded into virtual desktop's headset app by `qcam inject` while it starts. when vd makes its
// hand trackers, this saves meta's hand mesh (the one vd draws) to vd's cache folder as
// handmesh_1.bin (left) and handmesh_2.bin (right), so the add-on can turn it into steamvr models.
// it changes nothing about how vd runs. built against bionic without the ndk, so the few libc
// bits used are declared here.
#include <stdint.h>
#include <stddef.h>

int __android_log_print(int prio, const char* tag, const char* fmt, ...);
int strcmp(const char*, const char*);
void* memset(void*, int, size_t);
void* malloc(size_t);
void free(void*);
int mprotect(void*, size_t, int);
int open(const char*, int, ...);
long write(int, const void*, size_t);
int close(int);
int snprintf(char*, size_t, const char*, ...);

#define LOG(...) __android_log_print(4, "questhands", __VA_ARGS__)

// --- elf bits for finding libdl's got slot ---
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; } Phdr;
typedef struct { int64_t d_tag; uint64_t d_val; } Dyn;
typedef struct { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx; uint64_t st_value, st_size; } Sym;
typedef struct { uint64_t r_offset, r_info; int64_t r_addend; } Rela;
struct dl_phdr_info { uint64_t dlpi_addr; const char* dlpi_name; const Phdr* dlpi_phdr; uint16_t dlpi_phnum; };
int dl_iterate_phdr(int (*)(struct dl_phdr_info*, size_t, void*), void*);

// --- openxr bits ---
typedef int32_t XrResult;
typedef uint64_t XrInstance, XrSession, XrHandTrackerEXT;
typedef void (*PFN_xrVoidFunction)(void);
typedef struct { float x, y, z, w; } XrQuat;
typedef struct { float x, y, z; } XrVec3;
typedef struct { XrQuat orientation; XrVec3 position; } XrPosef;
typedef struct { int32_t type; const void* next; int32_t hand; int32_t handJointSet; } XrHandTrackerCreateInfoEXT;
typedef struct {
    int32_t type; void* next;
    uint32_t jointCap, jointCount; XrPosef* bindPoses; float* radii; int32_t* parents;
    uint32_t vertCap, vertCount; XrVec3* pos; XrVec3* nrm; float* uv; int16_t* blendIdx; float* blendW;
    uint32_t idxCap, idxCount; int16_t* idx;
} XrHandMesh;
#define XR_TYPE_HAND_TRACKING_MESH_FB 1000110001

typedef XrResult (*GIPA)(XrInstance, const char*, PFN_xrVoidFunction*);
typedef XrResult (*CreateInstance)(const void*, XrInstance*);
typedef XrResult (*CreateHandTracker)(XrSession, const XrHandTrackerCreateInfoEXT*, XrHandTrackerEXT*);
typedef XrResult (*GetHandMesh)(XrHandTrackerEXT, XrHandMesh*);

static GIPA real_gipa;
static CreateInstance real_create_instance;
static CreateHandTracker real_create_tracker;
static XrInstance g_instance;
static int g_saved[3];

static void save_mesh(XrHandTrackerEXT t, int hand) {
    PFN_xrVoidFunction f = 0;
    if (!real_gipa || !g_instance || real_gipa(g_instance, "xrGetHandMeshFB", &f) < 0 || !f) return;
    GetHandMesh gm = (GetHandMesh)f;
    XrHandMesh m;
    memset(&m, 0, sizeof m);
    m.type = XR_TYPE_HAND_TRACKING_MESH_FB;
    XrResult r = gm(t, &m);
    if (r < 0 || !m.vertCount || !m.idxCount || !m.jointCount) { LOG("no hand mesh (%d)", r); return; }
    m.jointCap = m.jointCount; m.vertCap = m.vertCount; m.idxCap = m.idxCount;
    m.bindPoses = malloc(sizeof(XrPosef) * m.jointCap); m.radii = malloc(4 * m.jointCap); m.parents = malloc(4 * m.jointCap);
    m.pos = malloc(12 * m.vertCap); m.nrm = malloc(12 * m.vertCap); m.uv = malloc(8 * m.vertCap);
    m.blendIdx = malloc(8 * m.vertCap); m.blendW = malloc(16 * m.vertCap); m.idx = malloc(2 * m.idxCap);
    r = gm(t, &m);
    if (r >= 0) {
        // layout: counts (verts, indices, joints), positions, normals, uvs, indices, joint rest poses,
        // joint parents, then each point's four joints and how much it follows each
        char path[128];
        snprintf(path, sizeof path, "/data/data/VirtualDesktop.Android/cache/handmesh_%d.bin", hand);
        int fd = open(path, 0x241, 0644);  // O_WRONLY | O_CREAT | O_TRUNC
        if (fd >= 0) {
            uint32_t head[3] = {m.vertCount, m.idxCount, m.jointCount};
            write(fd, head, sizeof head);
            write(fd, m.pos, 12 * m.vertCount);
            write(fd, m.nrm, 12 * m.vertCount);
            write(fd, m.uv, 8 * m.vertCount);
            write(fd, m.idx, 2 * m.idxCount);
            write(fd, m.bindPoses, sizeof(XrPosef) * m.jointCount);
            write(fd, m.parents, 4 * m.jointCount);
            write(fd, m.blendIdx, 8 * m.vertCount);
            write(fd, m.blendW, 16 * m.vertCount);
            close(fd);
            g_saved[hand] = 1;
            LOG("saved hand mesh %d (%u points)", hand, m.vertCount);
        }
    }
    free(m.bindPoses); free(m.radii); free(m.parents); free(m.pos); free(m.nrm); free(m.uv);
    free(m.blendIdx); free(m.blendW); free(m.idx);
}

static XrResult hk_create_instance(const void* info, XrInstance* out) {
    XrResult r = real_create_instance(info, out);
    if (r >= 0) g_instance = *out;
    return r;
}

static XrResult hk_create_tracker(XrSession s, const XrHandTrackerCreateInfoEXT* info, XrHandTrackerEXT* out) {
    XrResult r = real_create_tracker(s, info, out);
    if (r >= 0 && (info->hand == 1 || info->hand == 2) && !g_saved[info->hand]) save_mesh(*out, info->hand);
    return r;
}

static XrResult hk_gipa(XrInstance inst, const char* name, PFN_xrVoidFunction* fn);

// the functions we wrap, whether vd finds them through dlsym or xrGetInstanceProcAddr
static int wrap(const char* name, void* real, void** out) {
    struct { const char* n; void** real; void* hook; } t[] = {
        {"xrGetInstanceProcAddr", (void**)&real_gipa, (void*)hk_gipa},
        {"xrCreateInstance", (void**)&real_create_instance, (void*)hk_create_instance},
        {"xrCreateHandTrackerEXT", (void**)&real_create_tracker, (void*)hk_create_tracker},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        if (strcmp(name, t[i].n)) continue;
        if (!*t[i].real) *t[i].real = real;
        *out = t[i].hook;
        return 1;
    }
    return 0;
}

static XrResult hk_gipa(XrInstance inst, const char* name, PFN_xrVoidFunction* fn) {
    XrResult r = real_gipa(inst, name, fn);
    void* hook;
    if (r >= 0 && *fn && wrap(name, (void*)*fn, &hook)) *fn = (PFN_xrVoidFunction)hook;
    return r;
}

typedef void* (*LoaderDlsym)(void*, const char*, const void*);
static LoaderDlsym real_dlsym;

static void* hk_dlsym(void* handle, const char* sym, const void* caller) {
    void* p = real_dlsym(handle, sym, caller);
    if (p && sym && sym[0] == 'x' && sym[1] == 'r') {
        void* hook;
        if (wrap(sym, p, &hook)) return hook;
    }
    return p;
}

// every dlsym in the process goes through libdl's one call to the linker, so swap that entry
static int find_libdl(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    const char* n = info->dlpi_name;
    if (!n) return 0;
    size_t len = 0;
    while (n[len]) len++;
    if (len < 8 || strcmp(n + len - 8, "libdl.so")) return 0;
    const Dyn* dyn = 0;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == 2) dyn = (const Dyn*)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    if (!dyn) return 0;
    const Sym* symtab = 0; const char* strtab = 0; const Rela* jmprel = 0; uint64_t relsz = 0;
    for (; dyn->d_tag; dyn++) {
        if (dyn->d_tag == 6) symtab = (const Sym*)(info->dlpi_addr + dyn->d_val);
        if (dyn->d_tag == 5) strtab = (const char*)(info->dlpi_addr + dyn->d_val);
        if (dyn->d_tag == 23) jmprel = (const Rela*)(info->dlpi_addr + dyn->d_val);
        if (dyn->d_tag == 2) relsz = dyn->d_val;
    }
    if (!symtab || !strtab || !jmprel) return 0;
    for (uint64_t i = 0; i < relsz / sizeof(Rela); i++) {
        const Sym* s = &symtab[jmprel[i].r_info >> 32];
        if (strcmp(strtab + s->st_name, "__loader_dlsym")) continue;
        void** slot = (void**)(info->dlpi_addr + jmprel[i].r_offset);
        uintptr_t page = (uintptr_t)slot & ~(uintptr_t)4095;
        if (mprotect((void*)page, 4096, 3)) return 1;
        real_dlsym = (LoaderDlsym)*slot;
        *slot = (void*)hk_dlsym;
        mprotect((void*)page, 4096, 1);
        *(int*)data = 1;
        return 1;
    }
    return 0;
}

__attribute__((constructor)) static void qhands_init(void) {
    int ok = 0;
    dl_iterate_phdr(find_libdl, &ok);
    LOG(ok ? "waiting for vd's hand trackers" : "couldn't hook libdl");
}
