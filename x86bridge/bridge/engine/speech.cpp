// Speech records the mod reads inline, for lip sync.
//
// CMouthInfo lives inside every client entity (C_BaseAnimating::m_mouth) in its i386 layout
// (64 bytes; 84 natively). The engine's mixer gets it through IClientEntity::GetMouth (and
// IBaseClientDLL::GetClientUIMouthInfo) and writes the mouth envelope and the voice sources
// into it. The engine gets a native copy per mod record, loaded from the mod's record on every
// GetMouth. Its writes go back to the mod's record at the next GetMouth of that record and
// whenever guest code next runs on the game thread, unless the mod's record changed meanwhile
// (another entity's record at the same address). The voice sources' CAudioSource pointers
// cross as the same opaque tokens IVEngineClient::GetSentence takes back.
//
// CSentence (IVEngineClient::GetSentence) holds CUtlVectors of phoneme tags and emphasis
// samples. The mod gets an i386 copy per engine sentence, kept in the window and rebuilt
// when the engine's sentence changes. The mod reads only the runtime phonemes and the
// emphasis samples (C_BaseFlex::ProcessVisemes); the words and text stay empty.
#include "sdk_headers.h"
#include "xb.h"
#include "xbabi.h"
#include "mouthinfo.h"
#include "sentence.h"
#include "tier0/guestwindow.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <atomic>


namespace {

// ---- CMouthInfo ------------------------------------------------------------------------------

// i386 (MSVC, pack 4): vfptr 0, mouthopen 4, sndcount 5, sndavg 8, m_nVoiceSources 12,
// m_needsEnvelope 14, CVoiceData[4] from 16 (m_flElapsed, m_pAudioSource, m_bIgnorePhonemes).
struct Voice32 {
    float elapsed;
    uint32_t source;
    uint8_t ignorePhonemes, pad[3];
};
static_assert(sizeof(Voice32) == 12 && offsetof(Voice32, source) == 4 &&
              offsetof(Voice32, ignorePhonemes) == 8, "i386 CVoiceData");
struct Mouth32 {
    uint32_t vfptr;
    uint8_t mouthopen, sndcount, pad[2];
    int32_t sndavg;
    int16_t voiceSources, needsEnvelope;
    Voice32 voices[4];
};
static_assert(sizeof(Mouth32) == 64 && offsetof(Mouth32, mouthopen) == 4 &&
              offsetof(Mouth32, sndavg) == 8 && offsetof(Mouth32, voiceSources) == 12 &&
              offsetof(Mouth32, voices) == 16, "i386 CMouthInfo");

// The native layout, spelled out because the voice fields are private.
#pragma pack(push, 4)
struct VoiceHost {
    float elapsed;
    CAudioSource *source;
    bool ignorePhonemes;
};
struct MouthHost {
    void *vfptr;
    byte mouthopen, sndcount;
    int sndavg;
    short voiceSources, needsEnvelope;
    VoiceHost voices[4];
};
#pragma pack(pop)
static_assert(sizeof(MouthHost) == sizeof(CMouthInfo), "native CMouthInfo");
static_assert(sizeof(VoiceHost) == sizeof(CVoiceData), "native CVoiceData");
static_assert(offsetof(MouthHost, mouthopen) == offsetof(CMouthInfo, mouthopen), "native CMouthInfo");
static_assert(offsetof(MouthHost, sndavg) == offsetof(CMouthInfo, sndavg), "native CMouthInfo");

// The native copy of a mod record, and the mod's record as the bridge last left it: the engine's
// writes go back only while the mod's record still holds that (it is the same entity's).
struct MouthTwin {
    CMouthInfo host;
    Mouth32 seen;
    x86b_gptr guest;
};
std::mutex g_mouthLock;
std::unordered_map<x86b_gptr, MouthTwin *> g_mouths;
std::unordered_map<const CMouthInfo *, MouthTwin *> g_mouthTwins;
std::vector<MouthTwin *> g_mouthsOut; // handed to the engine since the game thread last ran guest code
std::atomic<bool> g_mouthOut{false};

int clampVoices(int n) { return n < 0 ? 0 : n > 4 ? 4 : n; }

void loadMouth(CMouthInfo *host, const Mouth32 &g) {
    auto &h = *reinterpret_cast<MouthHost *>(host);
    h.mouthopen = g.mouthopen;
    h.sndcount = g.sndcount;
    h.sndavg = g.sndavg;
    h.voiceSources = int16_t(clampVoices(g.voiceSources));
    h.needsEnvelope = g.needsEnvelope;
    for (int i = 0; i < 4; ++i) {
        const Voice32 &s = g.voices[i];
        VoiceHost &d = h.voices[i];
        d.elapsed = s.elapsed;
        d.ignorePhonemes = s.ignorePhonemes != 0;
        d.source = i < h.voiceSources && s.source
                       ? static_cast<CAudioSource *>(xb::opaque_to_host(s.source, XB_TYPE("CAudioSource")))
                       : nullptr;
    }
}

void storeMouth(Mouth32 &g, const CMouthInfo *host) {
    const auto &h = *reinterpret_cast<const MouthHost *>(host);
    g.mouthopen = h.mouthopen;
    g.sndcount = h.sndcount;
    g.sndavg = h.sndavg;
    g.voiceSources = int16_t(clampVoices(h.voiceSources));
    g.needsEnvelope = h.needsEnvelope;
    for (int i = 0; i < g.voiceSources; ++i) {
        const VoiceHost &s = h.voices[i];
        Voice32 &d = g.voices[i];
        d.elapsed = s.elapsed;
        d.ignorePhonemes = s.ignorePhonemes ? 1 : 0;
        d.source = xb::opaque_to_guest(s.source, XB_TYPE("CAudioSource"));
    }
}

// The engine's writes to the copy go into the mod's record.
void storeBack(MouthTwin &t) {
    auto *guest = static_cast<Mouth32 *>(x86b_host(t.guest));
    if (memcmp(guest, &t.seen, sizeof(Mouth32)) != 0) return;
    storeMouth(*guest, &t.host);
    t.seen = *guest;
    static const bool debug = getenv("X86B_DEBUG_SPEECH") != nullptr;
    static unsigned stores;
    if (debug && guest->voiceSources && (stores++ % 32) == 0)
        xb::log("mouth 0x%08x: open %d, %d voice sources, first at %.3f s (source 0x%08x)", t.guest, guest->mouthopen,
                guest->voiceSources, guest->voices[0].elapsed, guest->voices[0].source);
}

void *mouthToHost(x86b_gptr g) {
    if (!g) return nullptr;
    auto *guest = static_cast<Mouth32 *>(x86b_host(g));
    if (!guest) return nullptr;
    std::lock_guard guard(g_mouthLock);
    MouthTwin *&t = g_mouths[g];
    if (!t) {
        t = new MouthTwin();
        t->guest = g;
        g_mouthTwins[&t->host] = t;
    } else {
        storeBack(*t);
    }
    loadMouth(&t->host, *guest);
    t->seen = *guest;
    g_mouthsOut.push_back(t);
    g_mouthOut.store(true, std::memory_order_release);
    return &t->host;
}

x86b_gptr mouthToGuest(const void *host) {
    if (x86b_gptr g = x86b_guest(host)) return g;
    std::lock_guard guard(g_mouthLock);
    auto it = g_mouthTwins.find(static_cast<const CMouthInfo *>(host));
    return it != g_mouthTwins.end() ? it->second->guest : xb::opaque_to_guest(host);
}

// ---- CSentence -------------------------------------------------------------------------------

// i386 CUtlVector: CUtlMemory { m_pMemory, m_nAllocationCount, m_nGrowSize }, m_Size, m_pElements.
struct Vec32 {
    uint32_t memory;
    int32_t allocated, grow, size;
    uint32_t elements;
};
static_assert(sizeof(Vec32) == 20, "i386 CUtlVector");
// i386 CSentence (PHONEME_EDITOR): m_szText 0, m_Words 4, m_RunTimePhonemes 24,
// m_nResetWordBase 44, m_EmphasisSamples 48, m_uCheckSum 68, four bool : 8 from 72.
struct Sentence32 {
    uint32_t text;
    Vec32 words, phonemes;
    int32_t resetWordBase;
    Vec32 emphasis;
    uint32_t checksum;
    uint8_t isValid, storeChecksum, shouldVoiceDuck, isCached;
};
static_assert(sizeof(Sentence32) == 76 && offsetof(Sentence32, phonemes) == 24 &&
              offsetof(Sentence32, emphasis) == 48 && offsetof(Sentence32, checksum) == 68 &&
              offsetof(Sentence32, isValid) == 72, "i386 CSentence");
// CBasePhonemeTag and CEmphasisSample have no pointers: 12 bytes on both sides.
struct Phoneme32 {
    float start, end;
    uint16_t code, pad;
};
static_assert(sizeof(Phoneme32) == 12 && sizeof(CBasePhonemeTag) == 12, "CBasePhonemeTag");
struct Emphasis32 {
    float time, value;
    uint8_t selected, pad[3];
};
static_assert(sizeof(Emphasis32) == 12 && sizeof(CEmphasisSample) == 12, "CEmphasisSample");

constexpr int32_t ExternalBuffer = -1; // CUtlMemory::EXTERNAL_BUFFER_MARKER: never grown or freed

// One window block per copy: the sentence, the phoneme pointer array, the phonemes, the samples.
struct SentenceCopy {
    Sentence32 *guest = nullptr;
};
std::mutex g_sentenceLock;
std::unordered_map<const CSentence *, SentenceCopy> g_sentences;
std::unordered_map<x86b_gptr, const CSentence *> g_sentenceHosts;
// Replaced copies, freed a while later: the mod reads a copy only during the frame that got it.
std::deque<void *> g_retiredSentences;

const Phoneme32 *guestPhoneme(const Sentence32 &g, int i) {
    auto *ptrs = static_cast<const uint32_t *>(x86b_host(g.phonemes.elements));
    return static_cast<const Phoneme32 *>(x86b_host(ptrs[i]));
}

bool sameSentence(const Sentence32 &g, const CSentence &s) {
    if (g.phonemes.size != s.m_RunTimePhonemes.Count() || g.emphasis.size != s.m_EmphasisSamples.Count())
        return false;
    if (g.checksum != s.m_uCheckSum || g.isValid != uint8_t(s.m_bIsValid) ||
        g.shouldVoiceDuck != uint8_t(s.m_bShouldVoiceDuck) || g.isCached != uint8_t(s.m_bIsCached))
        return false;
    for (int i = 0; i < g.phonemes.size; ++i) {
        const CBasePhonemeTag *p = s.m_RunTimePhonemes[i];
        const Phoneme32 *q = guestPhoneme(g, i);
        if (!p || q->start != p->GetStartTime() || q->end != p->GetEndTime() || q->code != uint16_t(p->GetPhonemeCode()))
            return false;
    }
    auto *samples = static_cast<const Emphasis32 *>(x86b_host(g.emphasis.elements));
    for (int i = 0; i < g.emphasis.size; ++i) {
        const CEmphasisSample &e = s.m_EmphasisSamples[i];
        if (samples[i].time != e.time || samples[i].value != e.value) return false;
    }
    return true;
}

Sentence32 *buildSentence(const CSentence &s) {
    int phonemes = 0;
    for (int i = 0; i < s.m_RunTimePhonemes.Count(); ++i)
        if (s.m_RunTimePhonemes[i]) ++phonemes;
    if (phonemes != s.m_RunTimePhonemes.Count()) phonemes = 0; // never seen; keep the copy consistent
    const int samples = s.m_EmphasisSamples.Count();
    const size_t size = sizeof(Sentence32) + 4 * size_t(phonemes) + sizeof(Phoneme32) * size_t(phonemes) +
                        sizeof(Emphasis32) * size_t(samples);
    auto *block = static_cast<uint8_t *>(GuestWindow_Alloc(size));
    auto *g = reinterpret_cast<Sentence32 *>(block);
    auto *ptrs = reinterpret_cast<uint32_t *>(block + sizeof(Sentence32));
    auto *tags = reinterpret_cast<Phoneme32 *>(block + sizeof(Sentence32) + 4 * size_t(phonemes));
    auto *emph = reinterpret_cast<Emphasis32 *>(reinterpret_cast<uint8_t *>(tags) + sizeof(Phoneme32) * size_t(phonemes));
    g->words.grow = g->phonemes.grow = g->emphasis.grow = ExternalBuffer;
    g->phonemes.size = g->phonemes.allocated = phonemes;
    if (phonemes) g->phonemes.memory = g->phonemes.elements = GuestWindow_ToGuest(ptrs);
    for (int i = 0; i < phonemes; ++i) {
        const CBasePhonemeTag *p = s.m_RunTimePhonemes[i];
        tags[i].start = p->GetStartTime();
        tags[i].end = p->GetEndTime();
        tags[i].code = uint16_t(p->GetPhonemeCode());
        ptrs[i] = GuestWindow_ToGuest(&tags[i]);
    }
    g->emphasis.size = g->emphasis.allocated = samples;
    if (samples) g->emphasis.memory = g->emphasis.elements = GuestWindow_ToGuest(emph);
    for (int i = 0; i < samples; ++i) {
        const CEmphasisSample &e = s.m_EmphasisSamples[i];
        emph[i].time = e.time;
        emph[i].value = e.value;
        emph[i].selected = e.selected ? 1 : 0;
    }
    g->resetWordBase = s.m_nResetWordBase;
    g->checksum = s.m_uCheckSum;
    g->isValid = s.m_bIsValid;
    g->storeChecksum = s.m_bStoreCheckSum;
    g->shouldVoiceDuck = s.m_bShouldVoiceDuck;
    g->isCached = s.m_bIsCached;
    return g;
}

x86b_gptr sentenceToGuest(const void *host) {
    if (!host) return 0;
    if (x86b_gptr g = x86b_guest(host)) return g;
    auto *s = static_cast<const CSentence *>(host);
    std::lock_guard guard(g_sentenceLock);
    SentenceCopy &c = g_sentences[s];
    if (!c.guest || !sameSentence(*c.guest, *s)) {
        if (c.guest) {
            g_sentenceHosts.erase(GuestWindow_ToGuest(c.guest));
            g_retiredSentences.push_back(c.guest);
            if (g_retiredSentences.size() > 64) {
                GuestWindow_Free(g_retiredSentences.front());
                g_retiredSentences.pop_front();
            }
        }
        c.guest = buildSentence(*s);
        g_sentenceHosts[GuestWindow_ToGuest(c.guest)] = s;
        static const bool debug = getenv("X86B_DEBUG_SPEECH") != nullptr;
        if (debug)
            xb::log("sentence %p: %d phonemes, %d emphasis samples, %d words -> guest 0x%08x", host,
                    c.guest->phonemes.size, c.guest->emphasis.size, s->m_Words.Count(), GuestWindow_ToGuest(c.guest));
    }
    return GuestWindow_ToGuest(c.guest);
}

void *sentenceToHost(x86b_gptr g) {
    std::lock_guard guard(g_sentenceLock);
    auto it = g_sentenceHosts.find(g);
    return it != g_sentenceHosts.end() ? const_cast<CSentence *>(it->second) : xb::opaque_to_host(g);
}

} // namespace

namespace xbabi {
void mouths_to_guest() {
    if (!g_mouthOut.load(std::memory_order_acquire)) return;
    std::lock_guard guard(g_mouthLock);
    for (MouthTwin *t : g_mouthsOut) storeBack(*t);
    g_mouthsOut.clear();
    g_mouthOut.store(false, std::memory_order_relaxed);
}

void install_speech_hooks() {
    auto *m = xb::type_hooks("CMouthInfo");
    m->to_host.store(mouthToHost);
    m->to_guest.store(mouthToGuest);
    auto *s = xb::type_hooks("CSentence");
    s->to_guest.store(sentenceToGuest);
    s->to_host.store(sentenceToHost);
}
} // namespace xbabi
