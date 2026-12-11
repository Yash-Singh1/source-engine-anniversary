// Model data the mod reads inline: studio headers (with everything they reach through
// self-relative offsets), vertex files and animation blocks. The MDL cache keeps them in native
// memory; the mod gets a window copy per native block, made when the block first crosses.
// Every crossing checks that the native block still holds what was copied (studio headers: id,
// version, checksum and length; other blocks: size and their first and last bytes) and copies
// it again when not. Once another 64 MiB has been copied, copies whose native block no longer
// holds their data are freed. The mod's own writes to a copy (activity and event indices) stay
// in the copy; the engine never reads them.
//
// CEngineSprite: the engine allocates storage for the client's sprite object and hands it to
// IBaseClientDLL::InitSprite, ShutdownSprite and back through IVModelInfo::GetModelExtraData.
// The mod gets a zeroed window block per native block, made on first sight and freed after
// ShutdownSprite.
#include "sdk_headers.h"
#include "sdk_conv.h"
#include "studio.h"
#include "datacache/imdlcache.h"
#include "engine/ivmodelinfo.h"
#include "tier0/guestwindow.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <malloc/malloc.h>

#include <cstring>
#include <mutex>
#include <unordered_map>

namespace {

constexpr size_t Edge = 32;
constexpr size_t StudioHead = 96; // past studiohdr_t::length
constexpr size_t SweepBytes = 64u << 20;

struct Copy {
    const uint8_t *host;
    size_t size;
    uint8_t *window;
    bool studio;
    uint8_t head[StudioHead], tail[Edge];
};

std::mutex g_lock;
std::unordered_map<const void *, Copy *> g_byHost;
std::unordered_map<x86b_gptr, Copy *> g_byGuest;
size_t g_sinceSweep;

bool sameStudio(const studiohdr_t *a, const studiohdr_t *b) {
    return a->id == b->id && a->version == b->version && a->checksum == b->checksum && a->length == b->length;
}

// Whether `bytes` (the native block's current first and last bytes) still match the copy.
bool holds(const Copy &c, const uint8_t *head, const uint8_t *tail) {
    if (c.studio)
        return sameStudio(reinterpret_cast<const studiohdr_t *>(head), reinterpret_cast<const studiohdr_t *>(c.head));
    return !memcmp(head, c.head, Edge) && !memcmp(tail, c.tail, Edge);
}

size_t edge(const Copy &c) { return c.studio ? StudioHead : Edge; }

void drop(Copy *c) {
    g_byHost.erase(c->host);
    g_byGuest.erase(x86b_guest(c->window));
    GuestWindow_Free(c->window);
    delete c;
}

// Reads native memory that may have been freed and unmapped since.
bool safeRead(const uint8_t *p, void *out, size_t n) {
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(p), n, mach_vm_address_t(out), &got) ==
               KERN_SUCCESS &&
           got == n;
}

void sweep() {
    size_t freed = 0, kept = 0;
    for (auto it = g_byHost.begin(); it != g_byHost.end();) {
        Copy *c = (it++)->second;
        alignas(8) uint8_t head[StudioHead], tail[Edge];
        const bool readable = safeRead(c->host, head, edge(*c)) && (c->studio || safeRead(c->host + c->size - Edge, tail, Edge));
        if (readable && holds(*c, head, tail)) {
            ++kept;
            continue;
        }
        drop(c);
        ++freed;
    }
    xb::log("model data copies: %zu kept, %zu freed (native block gone)", kept, freed);
}

// The window copy of a native block of `size` bytes; studio headers are validated by their
// header fields, other blocks by their edges.
x86b_gptr copyOf(const void *host, size_t size, bool studio) {
    if (!host || !size) return 0;
    if (x86b_gptr g = x86b_guest(host)) return g;
    const auto *h = static_cast<const uint8_t *>(host);
    if (size < (studio ? StudioHead : Edge)) return 0;
    std::lock_guard guard(g_lock);
    if (auto it = g_byHost.find(host); it != g_byHost.end()) {
        Copy *c = it->second;
        if (c->studio == studio && c->size == size && holds(*c, h, studio ? nullptr : h + size - Edge))
            return x86b_guest(c->window);
        drop(c);
    }
    if (g_sinceSweep > SweepBytes) {
        g_sinceSweep = 0;
        sweep();
    }
    auto *window = static_cast<uint8_t *>(GuestWindow_Alloc(size));
    if (!window) {
        xb::log("model data: no window space for %zu bytes", size);
        return 0;
    }
    memcpy(window, h, size);
    auto *c = new Copy{h, size, window, studio, {}, {}};
    memcpy(c->head, h, studio ? (std::min)(StudioHead, size) : Edge);
    if (!studio) memcpy(c->tail, h + size - Edge, Edge);
    g_byHost[host] = c;
    g_byGuest[x86b_guest(window)] = c;
    g_sinceSweep += size;
    return x86b_guest(window);
}

void *hostOf(x86b_gptr g) {
    if (!g) return nullptr;
    {
        std::lock_guard guard(g_lock);
        if (auto it = g_byGuest.find(g); it != g_byGuest.end()) return const_cast<uint8_t *>(it->second->host);
    }
    return x86b_host(g);
}

x86b_gptr studioToGuest(const void *host) {
    const auto *hdr = static_cast<const studiohdr_t *>(host);
    return hdr ? copyOf(hdr, size_t(hdr->length), true) : 0;
}

// The size of a vertex file as the MDL cache keeps it (after fixups): header, vertices and
// tangents of the root LOD.
size_t vertexSize(const vertexFileHeader_t *v) {
    const size_t n = size_t(v->numLODVertexes[0]);
    size_t end = size_t(v->vertexDataStart) + n * sizeof(mstudiovertex_t);
    if (v->tangentDataStart) end = (std::max)(end, size_t(v->tangentDataStart) + n * sizeof(Vector4D));
    return end;
}

x86b_gptr animBlockToGuest(const studiohdr_t *hdr, int block, const void *data) {
    if (!hdr || !data || block <= 0 || block >= hdr->numanimblocks) return xb::opaque_to_guest(data, nullptr);
    const mstudioanimblock_t *b = hdr->pAnimBlock(block);
    return copyOf(data, size_t(b->dataend - b->datastart), false);
}

// ---- sprites ----
std::mutex g_spriteLock;
std::unordered_map<const void *, x86b_gptr> g_spriteGuest;
std::unordered_map<x86b_gptr, void *> g_spriteHost;

x86b_gptr spriteToGuest(const void *host) {
    if (!host) return 0;
    if (x86b_gptr g = x86b_guest(host)) return g;
    std::lock_guard guard(g_spriteLock);
    x86b_gptr &g = g_spriteGuest[host];
    if (!g) {
        const size_t size = malloc_size(host); // at least the GetSpriteSize bytes the engine asked for
        void *block = GuestWindow_Alloc(size ? size : 4096);
        memset(block, 0, size ? size : 4096);
        g = x86b_guest(block);
        g_spriteHost[g] = const_cast<void *>(host);
    }
    return g;
}

void *spriteToHost(x86b_gptr g) {
    if (!g) return nullptr;
    std::lock_guard guard(g_spriteLock);
    auto it = g_spriteHost.find(g);
    return it != g_spriteHost.end() ? it->second : x86b_host(g);
}

} // namespace

namespace xbsdk {

// vertexFileHeader_t *GetVertexData(MDLHandle_t)
void mdlcache_vertex_data(x86b_thread *t, IMDLCache *cache) {
    const vertexFileHeader_t *v = cache->GetVertexData(MDLHandle_t(x86b_arg(t, 0)));
    x86b_set_reg(t, X86B_EAX, v ? copyOf(v, vertexSize(v), false) : 0);
}

// unsigned char *GetAnimBlock(MDLHandle_t, int nBlock)
void mdlcache_anim_block(x86b_thread *t, IMDLCache *cache) {
    const MDLHandle_t handle = MDLHandle_t(x86b_arg(t, 0));
    const int block = int(x86b_arg(t, 1));
    const unsigned char *data = cache->GetAnimBlock(handle, block);
    x86b_set_reg(t, X86B_EAX, data ? animBlockToGuest(cache->GetStudioHdr(handle), block, data) : 0);
}

// byte *GetAnimBlock(const studiohdr_t *, int iBlock) const
void modelinfo_anim_block(x86b_thread *t, IVModelInfo *info) {
    const auto *hdr = static_cast<const studiohdr_t *>(hostOf(x86b_arg(t, 0)));
    const int block = int(x86b_arg(t, 1));
    const byte *data = hdr ? info->GetAnimBlock(hdr, block) : nullptr;
    x86b_set_reg(t, X86B_EAX, data ? animBlockToGuest(hdr, block, data) : 0);
}

// void *GetModelExtraData(const model_t *): a sprite model's CEngineSprite storage, a studio
// model's header.
void modelinfo_model_extra_data(x86b_thread *t, IVModelInfo *info) {
    const auto *model = static_cast<const model_t *>(xb::opaque_to_host(x86b_arg(t, 0), XB_TYPE("model_t")));
    void *data = model ? info->GetModelExtraData(model) : nullptr;
    x86b_gptr g = 0;
    if (data) {
        switch (info->GetModelType(model)) {
        case mod_sprite: g = spriteToGuest(data); break;
        case mod_studio: g = studioToGuest(data); break;
        default: g = xb::opaque_to_guest(data, nullptr); break;
        }
    }
    x86b_set_reg(t, X86B_EAX, g);
}

// void ShutdownSprite(CEngineSprite *): the window block goes after the client is done with it.
void client_shutdown_sprite(const xb::HostProxy *p, uint32_t off, uint32_t slot, const char *method, CEngineSprite *sprite) {
    {
        xb::Call c(p, off, slot, method, false);
        c.u32(spriteToGuest(sprite));
        c.run(X86B_RET_NONE);
    }
    if (!sprite || x86b_guest(sprite)) return;
    std::lock_guard guard(g_spriteLock);
    auto it = g_spriteGuest.find(sprite);
    if (it == g_spriteGuest.end()) return;
    g_spriteHost.erase(it->second);
    GuestWindow_Free(x86b_host(it->second));
    g_spriteGuest.erase(it);
}

void install_model_data_hooks() {
    auto *h = xb::type_hooks("studiohdr_t");
    h->to_guest.store(studioToGuest);
    h->to_host.store(hostOf);
    auto *s = xb::type_hooks("CEngineSprite");
    s->to_guest.store(spriteToGuest);
    s->to_host.store(spriteToHost);
}

} // namespace xbsdk
