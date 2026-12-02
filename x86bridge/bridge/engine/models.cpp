// Studio model records the mod reads inline. Model data itself (studiohdr_t and what hangs
// off it through self-relative offsets, vertex data, anim blocks) is allocated in the window
// by the MDL cache, so it crosses unchanged. virtualmodel_t holds CUtlVectors and a mutex,
// so the mod gets an i386 copy per virtual model, kept in the window and rebuilt when the
// engine's model grows or is replaced. See ../../docs/native-abi-layouts.md, "Studio model data".
#include "sdk_headers.h"
#include "xb.h"
#include "studio.h"
#include "tier0/guestwindow.h"

#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

// i386 CUtlVector: CUtlMemory { m_pMemory, m_nAllocationCount, m_nGrowSize }, m_Size, m_pElements.
struct Vec32 {
    uint32_t memory;
    int32_t allocated, grow, size;
    uint32_t elements;
};
static_assert(sizeof(Vec32) == 20, "i386 CUtlVector");
// i386 virtualgroup_t: cache 0, seven CUtlVector<int> from 4.
struct Group32 {
    uint32_t cache;
    Vec32 maps[7];
};
static_assert(sizeof(Group32) == 144, "i386 virtualgroup_t");
// i386 virtualmodel_t: CThreadFastMutex (8) then eight vectors.
struct VModel32 {
    uint32_t lockOwner, lockDepth;
    Vec32 seq, anim, attachment, pose, group, node, iklock, autoplay;
};
static_assert(sizeof(VModel32) == 168 && offsetof(VModel32, seq) == 8 &&
              offsetof(VModel32, group) == 88 && offsetof(VModel32, autoplay) == 148,
              "i386 virtualmodel_t");
static_assert(sizeof(studiohdr_t) == 408 && offsetof(studiohdr_t, numbones) == 156 &&
              offsetof(studiohdr_t, boneindex) == 160, "shared i386 studiohdr_t");
static_assert(sizeof(studiohdr2_t) == 256, "shared i386 studiohdr2_t");

constexpr int32_t ExternalBuffer = -1; // CUtlMemory::EXTERNAL_BUFFER_MARKER: never grown or freed

struct Copy {
    VModel32 *guest = nullptr;
    std::vector<void *> blocks; // arrays owned by this copy
    std::vector<uintptr_t> signature; // what changed() compares
};
std::mutex g_lock;
std::unordered_map<const virtualmodel_t *, Copy> g_copies;
std::unordered_map<uint32_t, const virtualmodel_t *> g_hosts;

template <class T> void fill(Vec32 &d, const CUtlVector<T> &s, Copy &c) {
    d = {};
    d.grow = ExternalBuffer;
    d.size = d.allocated = s.Count();
    if (!s.Count()) return;
    static_assert(sizeof(T) == 4 || sizeof(T) == 8 || sizeof(T) == 16 || sizeof(T) == 2, "plain element");
    void *block = GuestWindow_Alloc(sizeof(T) * size_t(s.Count()));
    memcpy(block, s.Base(), sizeof(T) * size_t(s.Count()));
    c.blocks.push_back(block);
    d.memory = d.elements = GuestWindow_ToGuest(block);
}

// The counts of every vector, and each group's MDL handle. The engine frees a virtual model
// when its model unloads (a level change) and can build the next one at the same address
// with the same counts but other handles; groups are appended whole and their maps filled
// in later, which changes counts.
void signature(const virtualmodel_t *v, std::vector<uintptr_t> &out) {
    out.clear();
    for (int n : {v->m_seq.Count(), v->m_anim.Count(), v->m_attachment.Count(), v->m_pose.Count(),
                  v->m_group.Count(), v->m_node.Count(), v->m_iklock.Count(), v->m_autoplaySequences.Count()})
        out.push_back(uintptr_t(n));
    for (int i = 0; i < v->m_group.Count(); ++i) {
        const virtualgroup_t &s = v->m_group[i];
        out.push_back(uintptr_t(s.cache));
        for (const CUtlVector<int> *m : {&s.boneMap, &s.masterBone, &s.masterSeq, &s.masterAnim,
                                         &s.masterAttachment, &s.masterPose, &s.masterNode})
            out.push_back(uintptr_t(m->Count()));
    }
}

bool changed(const Copy &c, const virtualmodel_t *v) {
    thread_local std::vector<uintptr_t> now;
    signature(v, now);
    return now != c.signature;
}

void build(Copy &c, const virtualmodel_t *v) {
    for (void *b : c.blocks) GuestWindow_Free(b);
    c.blocks.clear();
    if (!c.guest) c.guest = static_cast<VModel32 *>(GuestWindow_Alloc(sizeof(VModel32)));
    VModel32 &g = *c.guest;
    g.lockOwner = g.lockDepth = 0;
    fill(g.seq, v->m_seq, c);
    fill(g.anim, v->m_anim, c);
    fill(g.attachment, v->m_attachment, c);
    fill(g.pose, v->m_pose, c);
    fill(g.node, v->m_node, c);
    fill(g.iklock, v->m_iklock, c);
    fill(g.autoplay, v->m_autoplaySequences, c);
    g.group = {};
    g.group.grow = ExternalBuffer;
    g.group.size = g.group.allocated = v->m_group.Count();
    if (v->m_group.Count()) {
        auto *groups = static_cast<Group32 *>(GuestWindow_Alloc(sizeof(Group32) * size_t(v->m_group.Count())));
        c.blocks.push_back(groups);
        for (int i = 0; i < v->m_group.Count(); ++i) {
            const virtualgroup_t &s = v->m_group[i];
            // The engine keeps an MDL handle in cache (IVModelInfo::FindModel takes it back).
            groups[i].cache = uint32_t(uintptr_t(s.cache));
            const CUtlVector<int> *maps[7] = {&s.boneMap, &s.masterBone, &s.masterSeq, &s.masterAnim,
                                               &s.masterAttachment, &s.masterPose, &s.masterNode};
            for (int m = 0; m < 7; ++m) fill(groups[i].maps[m], *maps[m], c);
        }
        g.group.memory = g.group.elements = GuestWindow_ToGuest(groups);
    }
    signature(v, c.signature);
}

x86b_gptr vmodelToGuest(const void *host) {
    auto *v = static_cast<const virtualmodel_t *>(host);
    if (x86b_gptr g = x86b_guest(v)) return g;
    std::lock_guard guard(g_lock);
    Copy &c = g_copies[v];
    if (!c.guest || changed(c, v)) {
        build(c, v);
        g_hosts[GuestWindow_ToGuest(c.guest)] = v;
    }
    return GuestWindow_ToGuest(c.guest);
}

void *vmodelToHost(x86b_gptr g) {
    std::lock_guard guard(g_lock);
    auto it = g_hosts.find(g);
    return it != g_hosts.end() ? const_cast<virtualmodel_t *>(it->second) : nullptr;
}

} // namespace

namespace xbabi {
void install_model_hooks() {
    auto *h = xb::type_hooks("virtualmodel_t");
    h->to_guest.store(vmodelToGuest);
    h->to_host.store(vmodelToHost);
}
} // namespace xbabi
