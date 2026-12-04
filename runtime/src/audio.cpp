// SPDX-License-Identifier: GPL-2.0-or-later
// AX microcode, emulated natively, plus host audio output.
//
// Each 3 ms audio frame the AX library sends the DSP a command list. We execute it here: walk the
// voice parameter blocks (PBs), decode each running voice (ADPCM / PCM16 / PCM8), resample it,
// apply its envelope / filter / mixer volumes into 96-sample buses, and write the final stereo
// mix into the RAM buffer that the AI DMA plays next. The AI DMA side (hw.cpp) hands every
// block it "plays" to audio_push(), which queues it on an XAudio2 voice.
//
// PB layout (this AX build, Dec 2009; 160 halfwords, confirmed from the AXSetVoice* setters):
//   0-1 next PB, 2-3 this PB, 4 SRC type, 5 coef select, 6-7 mixer control, 8 running, 9 stream,
//   10-31 mixer (volume/delta pairs: L, R, auxA L/R, auxB L/R, auxC L/R, S, auxA S, auxB S),
//   32-34 updates per ms, 35-36 update data, 53-54 volume envelope (volume, delta),
//   55 looping, 56 format, 57-58 loop addr, 59-60 end addr, 61-62 current addr,
//   63-78 ADPCM coefs, 79 gain, 80 pred/scale, 81-82 yn1/yn2, 83-84 SRC ratio (16.16),
//   85 SRC fraction, 86-89 last samples, 90-92 ADPCM loop pred/scale + yn1/yn2,
//   93-96 low-pass (on, yn1, a0, b0), 97-106 biquad.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xaudio2.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "rt.h"
#include "config.h"

namespace rt {

namespace {

constexpr int kFrame = 96;  // samples per AX frame (3 ms at 32 kHz)
constexpr int kMs = 32;     // samples per millisecond: PB updates are applied at this granularity

// Mix buses: main, aux A, aux B, aux C, each L / R / S (96 samples per frame).
enum Bus { MAIN_L, MAIN_R, MAIN_S, A_L, A_R, A_S, B_L, B_R, B_S, C_L, C_R, C_S, kBuses };
int32_t g_bus[kBuses][kFrame];
int32_t (&g_left)[kFrame] = g_bus[MAIN_L];
int32_t (&g_right)[kFrame] = g_bus[MAIN_R];
int32_t (&g_surround)[kFrame] = g_bus[MAIN_S];
uint16_t g_last_aux_volume[3] = {0x8000, 0x8000, 0x8000};  // aux return volume, ramped per frame

// WL_AUDIO_STATS: which AX features the game uses (logged every ~10 s).
struct AudioStats {
    uint64_t cmds[16] = {}, voice_frames = 0, fmt_adpcm = 0, fmt_pcm16 = 0, fmt_pcm8 = 0, fmt_other = 0;
    uint64_t gain_hist[4] = {};  // PCM voices: gain 0, 0x800, <0x800, >0x800
    uint64_t src[4] = {}, lpf = 0, biquad = 0, aux[3] = {}, surround = 0, out_vol_changes = 0;
    uint16_t bq_sample[5] = {}, pcm8_gain = 0, last_out_vol = 0;
    uint32_t biquad_pb = 0;
} g_as;
const bool g_audio_stats = std::getenv("WL_AUDIO_STATS") != nullptr;

// Voice sends: bus, PB mixer word (volume; delta follows), enable bit, ramp bit (mixer control).
struct Send { int bus, word; uint32_t on, ramp; };
constexpr Send kSends[] = {
    {MAIN_L, 10, 0x00000001, 0x00000004}, {MAIN_R, 12, 0x00000002, 0x00000004}, {MAIN_S, 26, 0x00000008, 0x00000010},
    {A_L, 14, 0x00010000, 0x00040000},    {A_R, 16, 0x00020000, 0x00040000},    {A_S, 28, 0x00080000, 0x00100000},
    {B_L, 18, 0x00200000, 0x00800000},    {B_R, 20, 0x00400000, 0x00800000},    {B_S, 30, 0x01000000, 0x02000000},
    {C_L, 22, 0x04000000, 0x10000000},    {C_R, 24, 0x08000000, 0x10000000},
};

// Linear ramp from the previous frame's volume to the new one over a frame.
void volume_ramp(uint16_t from, uint16_t to, int32_t out[kFrame]) {  // as the DSP / Dolphin: float steps, truncated
    float cur = from;
    for (int i = 0; i < kFrame; i++) {
        cur += ((int)to - (int)from) / (float)kFrame;
        out[i] = (uint16_t)cur;
    }
}

// Mixer state that lives across frames outside the PBs (saved at the start of an AX recording).
uint32_t g_comp_pos = 0;          // compressor: release frames left
std::vector<int16_t>* g_replay_out = nullptr;  // --audio-replay: the final stereo output (L, R)
uint16_t g_out_last_vol = 0x8000; // OUTPUT: master volume of the previous frame (ramped)

// ---- guest memory as the mixer sees it: recordable (WL_AUDIO_RECORD) ----
// An AX recording stores, for each command list, the guest bytes the mixer read that differ from what a
// replay's memory would hold at that point (a shadow of it: earlier patches + the mixer's own writes).
// The replay (--audio-replay) applies a frame's patches, then runs the same mixer: an exact, game-free
// reproduction, independent of how the mixer code reads (fixes can change read patterns).
struct AxRecorder {
    FILE* f = nullptr;
    std::vector<uint8_t> shadow;   // MEM1 (24 MB) then MEM2 (64 MB), by physical address
    std::vector<uint8_t> patches;  // this frame: {va u32, len u8, bytes}
    uint64_t start_tb = 0, frames_left = 0;
    bool active = false;           // recording this frame
} g_rec;
int64_t shadow_off(uint32_t va) {
    uint32_t pa = va & 0x1FFFFFFFu;
    if (pa < 0x01800000u) return pa;
    if (pa >= 0x10000000u && pa < 0x14000000u) return 0x01800000 + (int64_t)(pa - 0x10000000u);
    return -1;
}
void rec_note(uint32_t va, int n) {  // a read: log the bytes if the replay would not see them already
    int64_t o = shadow_off(va);
    if (o < 0 || o + n > (int64_t)g_rec.shadow.size()) return;
    const uint8_t* cur = ptr(va);
    if (std::memcmp(&g_rec.shadow[o], cur, n) == 0) return;
    std::memcpy(&g_rec.shadow[o], cur, n);
    uint8_t h[5] = {(uint8_t)va, (uint8_t)(va >> 8), (uint8_t)(va >> 16), (uint8_t)(va >> 24), (uint8_t)n};
    g_rec.patches.insert(g_rec.patches.end(), h, h + 5);
    g_rec.patches.insert(g_rec.patches.end(), cur, cur + n);
}
void rec_wrote(uint32_t va, int n) {  // a mixer write: the replay makes it too
    int64_t o = shadow_off(va);
    if (o >= 0 && o + n <= (int64_t)g_rec.shadow.size()) std::memcpy(&g_rec.shadow[o], ptr(va), n);
}
uint16_t ax_r16(uint32_t va) { if (g_rec.active) rec_note(va, 2); return r16(va); }
uint32_t ax_r32(uint32_t va) { if (g_rec.active) rec_note(va, 4); return r32(va); }
void ax_w16(uint32_t va, uint32_t v) { w16(va, v); if (g_rec.active) rec_wrote(va, 2); }
void ax_w32(uint32_t va, uint32_t v) { w32(va, v); if (g_rec.active) rec_wrote(va, 4); }

uint32_t hilo(uint32_t a) { return (uint32_t)ax_r16(a) << 16 | ax_r16(a + 2); }
int16_t clamp16(int32_t v) { return (int16_t)std::clamp(v, -32768, 32767); }

// Guest physical address of DSP-visible memory (MEM1 or MEM2) -> host-readable bytes (n of them read).
const uint8_t* aram(uint32_t byte_addr, int n = 1) {
    uint32_t va = p2v(byte_addr & 0x1FFFFFFFu);
    if (!mem::is_ram(va, 2)) return nullptr;
    if (g_rec.active) rec_note(va, n);
    return ptr(va);
}

struct Voice {
    uint16_t w[160];
    uint32_t get32(int i) const { return (uint32_t)w[i] << 16 | w[i + 1]; }
    void set32(int i, uint32_t v) { w[i] = (uint16_t)(v >> 16); w[i + 1] = (uint16_t)v; }
};

// Fetch the next input sample of a voice, advancing its current address (and looping / stopping).
int16_t fetch(Voice& v) {
    if (!v.w[8]) return 0;
    uint32_t cur = v.get32(61), end = v.get32(59);
    uint16_t fmt = v.w[56];
    int32_t s = 0;
    int step = 2;  // the accelerator's address step (+2 more when it reads an ADPCM frame header)
    if (fmt == 0x00) {  // DSP ADPCM: addresses in nibbles, 8-byte frames (header + 14 samples)
        if ((cur & 15) == 0) {  // positioned on a header (voice start): read it first
            if (const uint8_t* p = aram(cur >> 1)) v.w[80] = *p & 0x7F;
            cur += 2;
        }
        int scale = 1 << (v.w[80] & 15), idx = (v.w[80] >> 4) & 7;
        int32_t c1 = (int16_t)v.w[63 + idx * 2], c2 = (int16_t)v.w[64 + idx * 2];
        int nib = 0;
        if (const uint8_t* p = aram(cur >> 1)) nib = (cur & 1) ? (*p & 15) : (*p >> 4);
        if (nib >= 8) nib -= 16;
        int32_t yn1 = (int16_t)v.w[81], yn2 = (int16_t)v.w[82];
        s = clamp16((scale * nib) + ((0x400 + c1 * yn1 + c2 * yn2) >> 11));
        v.w[82] = v.w[81];
        v.w[81] = (uint16_t)s;
        cur++;
        // As the DSP accelerator: end addresses on a frame header loop without the end exception
        // (to start + 1, or start), otherwise crossing into a new frame reads its header.
        if ((end & 15) == 0 && cur == end) {
            cur = v.get32(57) + 1;
        } else if ((end & 15) == 1 && cur == end - 1) {
            cur = v.get32(57);
        } else if ((cur & 15) == 0) {
            if (const uint8_t* p = aram(cur >> 1)) v.w[80] = *p & 0x7F;
            cur += 2;
            step += 2;
        }
    } else if (fmt == 0x0A) {  // PCM16: addresses in samples
        if (const uint8_t* p = aram(cur * 2, 2)) s = (int16_t)(p[0] << 8 | p[1]);
        cur++;
    } else if (fmt == 0x19) {  // PCM8: addresses in bytes
        if (const uint8_t* p = aram(cur)) s = (int8_t)*p << 8;
        cur++;
    } else {
        v.w[8] = 0;
        return 0;
    }
    if (fmt != 0x00 && v.w[79] && v.w[79] != 0x800) s = clamp16(s * v.w[79] >> 11);
    // End of sample, as the accelerator detects it (cur == end + step - 1); a voice that is somehow
    // already well past its end is treated the same rather than reading on into other data.
    if (cur == end + step - 1 || cur > end + 16) {
        cur = v.get32(57);
        if (v.w[55]) {  // loop: the loop's predictor/scale; history too, unless streaming
            v.w[80] = v.w[90] & 0x7F;
            if (v.w[9] != 1) {
                v.w[81] = v.w[91];
                v.w[82] = v.w[92];
            }
        } else {
            v.w[8] = 0;  // end of a one-shot sample: the voice stops
        }
    }
    v.set32(61, cur);
    return (int16_t)s;
}

// Sample-rate conversion as the AX DSP does it (Dolphin's ResampleAudio): `last` holds the last four
// input samples (newest last). For each output sample the position advances by `ratio` (16.16) first,
// new input is pulled for every whole step, then the output interpolates the oldest two of the four.
// Type 0 (polyphase) needs the DSP ROM's coefficient table, which we don't have: linear, like Dolphin.
// Type 2 (nearest) reads input samples directly. Returns the new fractional position.
template <class In> uint32_t resample(In&& input, int16_t* out, int count, int16_t* last, uint32_t pos, uint32_t ratio,
                                      int type) {
    if (type == 2) {
        for (int i = 0; i < count; i++) out[i] = input();
        if (count >= 4) std::memcpy(last, out + count - 4, 4 * sizeof(int16_t));
        return pos;
    }
    int16_t t[4] = {last[0], last[1], last[2], last[3]};
    uint32_t idx = 4;
    for (int i = 0; i < count; i++) {
        pos += ratio;
        while (pos >= 0x10000) {
            t[idx++ & 3] = input();
            pos -= 0x10000;
        }
        uint16_t frac = (uint16_t)pos, inv = (uint16_t)-frac;
        if (frac) {
            int32_t s0 = t[idx & 3], s1 = t[(idx + 1) & 3];
            out[i] = (int16_t)((s0 * inv + s1 * frac) >> 16);
        } else {
            out[i] = t[idx & 3];
        }
    }
    last[3] = t[(idx - 1) & 3];
    last[2] = t[(idx - 2) & 3];
    last[1] = t[(idx - 3) & 3];
    last[0] = t[(idx - 4) & 3];
    return pos;
}

// Add a voice into a bus with its send volume (u16, 0x8000 = 1.0), ramped per sample when enabled.
// Each contribution is clamped to 16 bits and the volume wraps as a u16, as on the DSP.
void mix_add(int32_t* out, const int16_t* in, int n, uint16_t& vol, uint16_t delta, bool ramp) {
    if (!ramp) delta = 0;
    for (int i = 0; i < n; i++) {
        out[i] += clamp16((int32_t)(((int64_t)in[i] * vol) >> 15));
        vol = (uint16_t)(vol + delta);
    }
}

void low_pass(int16_t* s, int n, uint16_t* f) {  // f: on, yn1, a0, b0
    int32_t y = (int16_t)f[1], a0 = f[2], b0 = (int16_t)f[3];
    for (int i = 0; i < n; i++) y = s[i] = clamp16((a0 * s[i] + b0 * y) >> 15);
    f[1] = (uint16_t)y;
}

void biquad(int16_t* s, int n, uint16_t* f) {  // f: on, xn1, xn2, yn1, yn2, b0, b1, b2, a1, a2 (Q2.14)
    int32_t x1 = (int16_t)f[1], x2 = (int16_t)f[2], y1 = (int16_t)f[3], y2 = (int16_t)f[4];
    int32_t b0 = (int16_t)f[5], b1 = (int16_t)f[6], b2 = (int16_t)f[7], a1 = (int16_t)f[8], a2 = (int16_t)f[9];
    for (int i = 0; i < n; i++) {
        int64_t t = (int64_t)b0 * s[i] + (int64_t)b1 * x1 + (int64_t)b2 * x2 + (int64_t)a1 * y1 + (int64_t)a2 * y2;
        t <<= 2;
        t += (t & 0x10000) ? 0x8000 : 0x7FFF;
        int16_t y = clamp16((int32_t)(t >> 16));
        x2 = x1; x1 = s[i];
        y2 = y1; y1 = y;
        s[i] = y;
    }
    f[1] = (uint16_t)x1; f[2] = (uint16_t)x2; f[3] = (uint16_t)y1; f[4] = (uint16_t)y2;
}

// Wii Remote speaker path (PB words 107+: remote on, mixer control (2 bits per channel: on, ramp),
// 8 send volume/delta pairs main0/aux0 .. main3/aux3, dpop 125-132, SRC frac 133 + last samples 134-137,
// IIR 138-147). The voice is resampled to the remote's rate: 6 samples per 1 ms (ratio 96/18).
constexpr int kWmFrame = 18;
int32_t g_wm[8][kWmFrame];  // main0, aux0, main1, aux1, ... (per AX frame)
int g_wm_at = 0;            // write position of the current 1 ms chunk
uint16_t g_wm_seen[8] = {}; int g_wm_nseen = 0;  // replay statistics: distinct PB word 107 values
uint64_t g_wm_voices = 0;   // statistics: voice chunks that sent to a remote

// Process `n` output samples (one 1 ms chunk) of a voice into the buses at offset `at`, as the DSP's
// voice processing does: resample, volume envelope (u16, 0x8000 = 1.0, clamped result), low-pass,
// biquad, then the sends.
void render(Voice& v, int at, int n) {
    int16_t s[kMs];
    uint32_t pos = resample([&v] { return fetch(v); }, s, n, (int16_t*)&v.w[86], v.w[85], v.get32(83), v.w[4]);
    v.w[85] = (uint16_t)pos;
    for (int i = 0; i < n; i++) {
        s[i] = clamp16(((int32_t)s[i] * (int32_t)v.w[53]) >> 15);
        v.w[53] = (uint16_t)(v.w[53] + v.w[54]);
    }
    if (v.w[93]) low_pass(s, n, &v.w[93]);
    if (v.w[97]) biquad(s, n, &v.w[97]);
    // Mixer control. The ramp bits also switch their sends on (0x4: main L+R, 0x10: main S, ...).
    uint32_t ctrl = v.get32(6);
    for (const Send& sd : kSends)
        if (ctrl & (sd.on | sd.ramp)) mix_add(g_bus[sd.bus] + at, s, n, v.w[sd.word], v.w[sd.word + 1], (ctrl & sd.ramp) != 0);
    if (v.w[107]) {  // Wii Remote speaker sends
        g_wm_voices++;
        int16_t r[kMs];
        std::memcpy(r, s, sizeof(int16_t) * n);
        if (v.w[138] == 2) biquad(r, n, &v.w[138]);
        else if (v.w[138]) low_pass(r, n, &v.w[138]);
        int16_t wm[kWmFrame];
        int wn = n * kWmFrame / kFrame, k = 0;
        uint32_t wpos = resample([&r, &k, n] { return k < n ? r[k++] : r[n - 1]; }, wm, wn, (int16_t*)&v.w[134], v.w[133],
                                 0x55555, 1);
        v.w[133] = (uint16_t)wpos;
        uint16_t wctrl = v.w[108];
        for (int c = 0; c < 8; c++)
            if ((wctrl >> (2 * c)) & 3)
                mix_add(g_wm[c] + g_wm_at, wm, wn, v.w[109 + 2 * c], v.w[110 + 2 * c], ((wctrl >> (2 * c)) & 2) != 0);
    }
}

void process_pbs(uint32_t pb) {
    for (int guard = 0; pb && guard < 512; guard++) {
        uint32_t a = p2v(pb);
        if (!mem::is_ram(a, 320)) break;
        Voice v;
        for (int i = 0; i < 160; i++) v.w[i] = ax_r16(a + i * 2);
        uint32_t next = v.get32(0);
        static const bool trace = std::getenv("WL_TRACE_DSP") != nullptr;
        static uint64_t frames = 0;
        if (guard == 0) frames++;
        if (trace && v.w[8] && frames % 600 == 0)
            log("ax", "voice %08X fmt %02X ctrl %X L %04X/%04X R %04X/%04X S %04X env %04X/%04X ratio %08X cur %08X end %08X loop %d upd %d/%d/%d",
                pb, v.w[56], v.get32(6), v.w[10], v.w[11], v.w[12], v.w[13], v.w[26], v.w[53], v.w[54], v.get32(83),
                v.get32(61), v.get32(59), v.w[55], v.w[32], v.w[33], v.w[34]);
        if (v.w[8] && g_audio_stats) {
            auto& t = g_as;
            t.voice_frames++;
            uint16_t f = v.w[56];
            if (f == 0) t.fmt_adpcm++; else if (f == 0x0A) t.fmt_pcm16++; else if (f == 0x19) { t.fmt_pcm8++; t.pcm8_gain = v.w[79]; } else t.fmt_other++;
            if (f == 0x0A || f == 0x19) t.gain_hist[v.w[79] == 0 ? 0 : v.w[79] == 0x800 ? 1 : v.w[79] < 0x800 ? 2 : 3]++;
            t.src[std::min<uint16_t>(v.w[4], 3)]++;
            if (v.w[93]) t.lpf++;
            if (v.w[97]) { t.biquad++; t.biquad_pb = pb; for (int k = 0; k < 5; k++) t.bq_sample[k] = v.w[102 + k]; }
            uint32_t c = v.get32(6);
            if (c & 0x001B0000) t.aux[0]++;
            if (c & 0x03600000) t.aux[1]++;
            if (c & 0x1C000000) t.aux[2]++;
            if (c & 0x8) t.surround++;
        }
        if (v.w[8] && g_replay_out && g_wm_nseen < 8) {
            bool seen = false;
            for (int k = 0; k < g_wm_nseen; k++) seen |= g_wm_seen[k] == v.w[107];
            if (!seen) g_wm_seen[g_wm_nseen++] = v.w[107];
        }
        if (v.w[8]) {
            // Parameter updates: for each millisecond, (word index, value) pairs applied before it.
            uint32_t up = p2v(v.get32(35));
            bool have_updates = (v.w[32] | v.w[33] | v.w[34]) && mem::is_ram(up, 4);
            for (int ms = 0; ms < 3; ms++) {
                if (have_updates) {
                    for (int k = 0; k < v.w[32 + ms]; k++, up += 4) {
                        uint16_t idx = ax_r16(up), val = ax_r16(up + 2);
                        if (idx < 160 && (idx < 32 || idx > 36)) v.w[idx] = val;
                    }
                }
                g_wm_at = ms * (kWmFrame / 3);
                if (v.w[8]) render(v, ms * kMs, kMs);
            }
            // Write the voice state back, leaving the CPU-owned update fields alone.
            for (int i = 0; i < 160; i++)
                if (i < 32 || i > 36) ax_w16(a + i * 2, v.w[i]);
        }
        pb = next;
    }
}

// ---- host output (XAudio2): a queue of 32 kHz stereo blocks fed by the AI DMA ----
struct Host {
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* src = nullptr;
    std::vector<std::vector<int16_t>> ring;  // submitted buffers must stay alive while queued
    size_t ring_pos = 0;
    std::vector<int16_t> pending;
    bool failed = false;
    bool playing = false;  // voice started (after the jitter buffer filled)
    uint64_t last_played = 0, stall_since = 0;  // stall watchdog (SamplesPlayed not advancing)
    uint64_t retry_at = 0;                       // after a failed init: when to try again
} g_host;

// XAudio2 stops for good on a critical error (e.g. the output device was removed or switched).
struct EngineCallback : IXAudio2EngineCallback {
    std::atomic<bool> error{false};
    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { error = true; }
} g_engine_cb;

void host_shutdown(const char* why) {
    log("audio", "XAudio2 output lost (%s): reconnecting to the default device", why);
    if (g_host.src) { g_host.src->DestroyVoice(); g_host.src = nullptr; }
    if (g_host.master) { g_host.master->DestroyVoice(); g_host.master = nullptr; }
    if (g_host.xa) { g_host.xa->Release(); g_host.xa = nullptr; }
    g_host.playing = false;
    g_host.stall_since = 0;
    g_host.last_played = 0;
    g_host.pending.clear();
    g_engine_cb.error = false;
}

bool host_init() {
    if (g_host.src) {
        if (!g_engine_cb.error) return true;
        host_shutdown("critical error");
    }
    if (g_host.failed && GetTickCount64() < g_host.retry_at) return false;
    g_host.failed = true;
    g_host.retry_at = GetTickCount64() + 2000;  // no device right now: retry every 2 s
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!g_host.xa && FAILED(XAudio2Create(&g_host.xa, 0, XAUDIO2_DEFAULT_PROCESSOR))) return false;
    g_host.xa->RegisterForCallbacks(&g_engine_cb);
    if (!g_host.master && FAILED(g_host.xa->CreateMasteringVoice(&g_host.master))) return false;
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 32000;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = 32000 * 4;
    if (FAILED(g_host.xa->CreateSourceVoice(&g_host.src, &wf))) return false;
    g_host.ring.resize(64);  // > max queued (30): a buffer is never reused while XAudio2 holds it
    {
        const auto& cfg = config::get();
        g_host.src->SetVolume(cfg.mute ? 0.0f : cfg.volume);
    }
    g_host.failed = false;
    log("audio", "XAudio2 output ready (32 kHz stereo)");
    return true;
}

}  // namespace

void ax_command_list_impl(uint32_t addr, uint32_t size) {
    uint32_t p = p2v(addr), end = p + size;
    while (p < end) {
        uint16_t cmd = ax_r16(p);
        p += 2;
        if (g_audio_stats) {
            g_as.cmds[cmd & 15]++;
            static uint64_t lists = 0;
            if (cmd == 0x00 && ++lists % 3333 == 0) {
                auto& t = g_as;
                std::string h;
                for (int k = 0; k < 16; k++) if (t.cmds[k]) { char b[32]; std::snprintf(b, sizeof b, " %X:%llu", k, (unsigned long long)t.cmds[k]); h += b; }
                log("axstats", "commands%s | voice-frames %llu: adpcm %llu pcm16 %llu pcm8 %llu other %llu | PCM gain 0:%llu 0x800:%llu <:%llu >:%llu (pcm8 gain %04X) | src %llu/%llu/%llu/%llu | lpf %llu biquad %llu (pb %08X b0..a2 %04X %04X %04X %04X %04X) | aux A %llu B %llu C %llu surround %llu | out vol changes %llu (last %04X)",
                    h.c_str(), (unsigned long long)t.voice_frames, (unsigned long long)t.fmt_adpcm, (unsigned long long)t.fmt_pcm16, (unsigned long long)t.fmt_pcm8, (unsigned long long)t.fmt_other,
                    (unsigned long long)t.gain_hist[0], (unsigned long long)t.gain_hist[1], (unsigned long long)t.gain_hist[2], (unsigned long long)t.gain_hist[3], t.pcm8_gain,
                    (unsigned long long)t.src[0], (unsigned long long)t.src[1], (unsigned long long)t.src[2], (unsigned long long)t.src[3],
                    (unsigned long long)t.lpf, (unsigned long long)t.biquad, t.biquad_pb, t.bq_sample[0], t.bq_sample[1], t.bq_sample[2], t.bq_sample[3], t.bq_sample[4],
                    (unsigned long long)t.aux[0], (unsigned long long)t.aux[1], (unsigned long long)t.aux[2], (unsigned long long)t.surround,
                    (unsigned long long)t.out_vol_changes, t.last_out_vol);
            }
        }
        switch (cmd) {
        case 0x00:  // SETUP: start of a frame (the init values are only de-pop ramps)
            std::memset(g_bus, 0, sizeof g_bus);
            std::memset(g_wm, 0, sizeof g_wm);
            p += 4;
            break;
        case 0x01: case 0x02: case 0x03: {
            // Samples the game mixed on the CPU (FMOD software channels), added to main L/R as they are:
            // 01 ADD_ADD_1: L += v, R += v; 02 SUB_ADD_1: L -= v, R += v (96 s32 each);
            // 03 ADD_SUB_2: L += first 96, R -= next 96.
            uint32_t src = p2v(hilo(p));
            p += 4;
            uint32_t n = cmd == 0x03 ? 2 * kFrame : kFrame;
            if (!mem::is_ram(src, n * 4)) break;
            for (int i = 0; i < kFrame; i++) {
                int32_t v = (int32_t)ax_r32(src + i * 4);
                if (cmd == 0x01) { g_left[i] += v; g_right[i] += v; }
                else if (cmd == 0x02) { g_left[i] -= v; g_right[i] += v; }
                else g_left[i] += v;
            }
            if (cmd == 0x03)
                for (int i = 0; i < kFrame; i++) g_right[i] -= (int32_t)ax_r32(src + (kFrame + i) * 4);
            break;
        }
        case 0x04: process_pbs(hilo(p)); p += 4; break;
        case 0x05: case 0x06: case 0x07: {
            // MIX_AUXn: upload aux bus n (L, R, S: 96 s32 each) for the game's effect callback
            // (reverb etc. run on the CPU), then mix the processed buffers it returned back into main.
            int aux = cmd - 0x05;
            uint16_t vol = ax_r16(p);
            uint32_t wr = hilo(p + 2), rd = hilo(p + 6);
            p += 10;
            int base_bus = A_L + aux * 3;
            if (wr && mem::is_ram(p2v(wr), kFrame * 12))
                for (int c = 0; c < 3; c++)
                    for (int i = 0; i < kFrame; i++) ax_w32(p2v(wr) + (c * kFrame + i) * 4, (uint32_t)g_bus[base_bus + c][i]);
            int32_t ramp[kFrame];
            volume_ramp(g_last_aux_volume[aux], vol, ramp);
            g_last_aux_volume[aux] = vol;
            if (rd && mem::is_ram(p2v(rd), kFrame * 12))
                for (int c = 0; c < 3; c++)
                    for (int i = 0; i < kFrame; i++)
                        g_bus[MAIN_L + c][i] += (int32_t)(((int64_t)(int32_t)ax_r32(p2v(rd) + (c * kFrame + i) * 4) * ramp[i]) >> 15);
            static int seen = 0;
            if (seen++ < 1) log("ax", "aux %c in use (effects return mixed into main)", 'A' + aux);
            static const bool trace = std::getenv("WL_TRACE_DSP") != nullptr;
            static double e_in = 0, e_out = 0, e_main = 0;
            static uint64_t frames = 0;
            if (trace) {
                for (int i = 0; i < kFrame; i++) {
                    double x = g_bus[base_bus][i];
                    e_in += x * x;
                    e_main += (double)g_bus[MAIN_L][i] * g_bus[MAIN_L][i];
                    if (rd && mem::is_ram(p2v(rd), kFrame * 12)) {
                        double y = (int32_t)ax_r32(p2v(rd) + i * 4);
                        e_out += y * y;
                    }
                }
                if (++frames % 1000 == 0) {
                    log("ax", "aux %c over 3 s: send rms %.0f, effect return rms %.0f, main L rms %.0f", 'A' + aux,
                        std::sqrt(e_in / (1000.0 * kFrame)), std::sqrt(e_out / (1000.0 * kFrame)), std::sqrt(e_main / (1000.0 * kFrame)));
                    e_in = e_out = e_main = 0;
                }
            }
            break;
        }
        case 0x08: case 0x09: {
            // UPL_AUXn_MIX_LRSC (Dolby Pro Logic II path): upload aux L/R/S + aux C, mix four returns.
            int aux = cmd - 0x08;
            uint16_t vol = ax_r16(p);
            uint32_t a[6];
            for (int k = 0; k < 6; k++) a[k] = hilo(p + 2 + k * 4);
            p += 26;
            int base_bus = aux ? B_L : A_L;
            int cbus = aux ? C_S : C_R;
            if (a[0] && mem::is_ram(p2v(a[0]), kFrame * 12))
                for (int c = 0; c < 3; c++)
                    for (int i = 0; i < kFrame; i++) ax_w32(p2v(a[0]) + (c * kFrame + i) * 4, (uint32_t)g_bus[base_bus + c][i]);
            if (a[1] && mem::is_ram(p2v(a[1]), kFrame * 4))
                for (int i = 0; i < kFrame; i++) ax_w32(p2v(a[1]) + i * 4, (uint32_t)g_bus[cbus][i]);
            int32_t ramp[kFrame];
            volume_ramp(g_last_aux_volume[aux], vol, ramp);
            g_last_aux_volume[aux] = vol;
            const int dest[4] = {MAIN_L, MAIN_R, MAIN_S, C_L};
            for (int k = 0; k < 4; k++)
                if (a[2 + k] && mem::is_ram(p2v(a[2 + k]), kFrame * 4))
                    for (int i = 0; i < kFrame; i++)
                        g_bus[dest[k]][i] += (int32_t)(((int64_t)(int32_t)ax_r32(p2v(a[2 + k]) + i * 4) * ramp[i]) >> 15);
            break;
        }
        case 0x0A: {  // COMPRESSOR (limiter): when main L/R exceed the threshold, scale the frame by the
            // game's attack ramp, then release over `frames` frames (ramp table in RAM: 11 attack
            // ramps, then the release ramps; 96 u16 gains each, 1.15 fixed point).
            uint16_t threshold = ax_r16(p), release = ax_r16(p + 2);
            uint32_t table = hilo(p + 4);
            p += 8;
            uint32_t& pos = g_comp_pos;
            bool triggered = false;
            for (int i = 0; i < kFrame && !triggered; i++)
                triggered = std::abs(g_left[i]) > (int)threshold || std::abs(g_right[i]) > (int)threshold;
            uint32_t entry;
            if (triggered) { entry = pos; pos = release; }
            else if (pos) { --pos; entry = 11 + pos; }
            else break;
            uint32_t ramp = p2v(table + entry * kFrame * 2);
            if (!mem::is_ram(ramp, kFrame * 2)) break;
            for (int i = 0; i < kFrame; i++) {
                int64_t g = ax_r16(ramp + i * 2);
                g_left[i] = (int32_t)((g_left[i] * g) >> 15);
                g_right[i] = (int32_t)((g_right[i] * g) >> 15);
            }
            break;
        }
        case 0x0B: case 0x0C: {  // OUTPUT: volume, surround out, LR out (interleaved R, L)
            int32_t vol = ax_r16(p);
            if (g_audio_stats && (uint16_t)vol != g_as.last_out_vol) { g_as.out_vol_changes++; g_as.last_out_vol = (uint16_t)vol; }
            uint32_t surround = p2v(hilo(p + 2)), lr = p2v(hilo(p + 6));
            p += 10;
            if (mem::is_ram(surround, kFrame * 4))
                for (int i = 0; i < kFrame; i++) ax_w32(surround + i * 4, (uint32_t)g_surround[i]);
            if (cmd == 0x0C && mem::is_ram(surround + kFrame * 4, kFrame * 4))  // DPL2: aux C left after surround
                for (int i = 0; i < kFrame; i++) ax_w32(surround + (kFrame + i) * 4, (uint32_t)g_bus[C_L][i]);
            // Wii Remote speaker sounds through the PC ([Audio] RemoteSpeaker): the four remotes' buses,
            // upsampled from the remote's 6 kHz, added to both channels.
            if (config::get().remote_speaker) {
                static int32_t prev = 0;
                int32_t wm[kWmFrame];
                for (int i = 0; i < kWmFrame; i++) wm[i] = g_wm[0][i] + g_wm[2][i] + g_wm[4][i] + g_wm[6][i];
                for (int i = 0; i < kFrame; i++) {
                    int pos16 = (i + 1) * kWmFrame * 16 / kFrame;  // 1/16 steps into wm[]
                    int j = pos16 / 16 - 1, f = pos16 % 16;
                    int32_t a = j < 0 ? prev : wm[j], b = wm[std::min(j + 1, kWmFrame - 1)];
                    int32_t x = a + (b - a) * f / 16;
                    g_left[i] += x;
                    g_right[i] += x;
                }
                prev = wm[kWmFrame - 1];
            }
            int32_t ramp[kFrame];
            volume_ramp(g_out_last_vol, (uint16_t)vol, ramp);
            g_out_last_vol = (uint16_t)vol;
            if (mem::is_ram(lr, kFrame * 4)) audio_note_output(lr);
            if (mem::is_ram(lr, kFrame * 4))
                for (int i = 0; i < kFrame; i++) {
                    int16_t r = clamp16((int32_t)(((int64_t)g_right[i] * ramp[i]) >> 15));
                    int16_t l = clamp16((int32_t)(((int64_t)g_left[i] * ramp[i]) >> 15));
                    ax_w16(lr + i * 4, (uint16_t)r);
                    ax_w16(lr + i * 4 + 2, (uint16_t)l);
                    if (g_replay_out) { g_replay_out->push_back(l); g_replay_out->push_back(r); }
                }
            break;
        }
        case 0x0D: {  // WM_OUTPUT: the four remotes' speaker buffers (18 samples each) for the game to send
            for (int r = 0; r < 4; r++) {
                uint32_t a = p2v(hilo(p + r * 4));
                if (mem::is_ram(a, kWmFrame * 2))
                    for (int i = 0; i < kWmFrame; i++) ax_w16(a + i * 2, (uint16_t)clamp16(g_wm[2 * r][i]));
            }
            p += 16;
            break;
        }
        case 0x0E: return;
        default: {
            static int warned = 0;
            if (warned++ < 4) log("ax", "unknown command %04X in list %08X", cmd, addr);
            return;
        }
        }
    }
}

// WL_AUDIO_RECORD=file,start_s,seconds: record the AX frames from game time start_s on (see AxRecorder).
// File: "WLAX1\0\0\0", aux volumes[3] u16, compressor pos u32, output volume u16, then per command list:
// addr u32, size u32, patch bytes u32, patches ({va u32, len u8, bytes}). All little-endian.
void ax_command_list(uint32_t addr, uint32_t size) {
    static const char* spec = std::getenv("WL_AUDIO_RECORD");
    if (spec && !g_rec.f && g_rec.frames_left == 0 && !g_rec.start_tb) {
        std::string s = spec;
        size_t c1 = s.find(','), c2 = c1 == std::string::npos ? c1 : s.find(',', c1 + 1);
        double start = c1 == std::string::npos ? 0 : std::atof(s.c_str() + c1 + 1);
        double secs = c2 == std::string::npos ? 30 : std::atof(s.c_str() + c2 + 1);
        g_rec.start_tb = (uint64_t)(start * kTbHz) + 1;
        g_rec.frames_left = (uint64_t)(secs * 1000.0 / 3.0);
    }
    if (spec && !g_rec.f && g_rec.frames_left && timebase() >= g_rec.start_tb) {
        std::string path = std::string(spec).substr(0, std::string(spec).find(','));
        g_rec.f = std::fopen(path.c_str(), "wb");
        if (g_rec.f) {
            g_rec.shadow.assign(0x01800000 + 0x04000000, 0);
            const char magic[8] = {'W', 'L', 'A', 'X', '1', 0, 0, 0};
            std::fwrite(magic, 1, 8, g_rec.f);
            std::fwrite(g_last_aux_volume, 2, 3, g_rec.f);
            std::fwrite(&g_comp_pos, 4, 1, g_rec.f);
            std::fwrite(&g_out_last_vol, 2, 1, g_rec.f);
            log("audio", "recording %llu AX frames -> %s", (unsigned long long)g_rec.frames_left, path.c_str());
        } else {
            g_rec.frames_left = 0;
        }
    }
    g_rec.active = g_rec.f != nullptr;
    if (g_rec.active) g_rec.patches.clear();
    ax_command_list_impl(addr, size);
    if (g_rec.active) {
        uint32_t n = (uint32_t)g_rec.patches.size();
        std::fwrite(&addr, 4, 1, g_rec.f);
        std::fwrite(&size, 4, 1, g_rec.f);
        std::fwrite(&n, 4, 1, g_rec.f);
        std::fwrite(g_rec.patches.data(), 1, n, g_rec.f);
        g_rec.active = false;
        if (--g_rec.frames_left == 0) {
            std::fclose(g_rec.f);
            g_rec.f = nullptr;
            g_rec.shadow.clear();
            g_rec.shadow.shrink_to_fit();
            log("audio", "AX recording done");
        }
    }
}

// --audio-replay file out.wav: run the mixer over an AX recording, write the final output as a WAV.
int audio_replay(const char* in_path, const char* wav_path) {
    FILE* f = std::fopen(in_path, "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", in_path); return 1; }
    char magic[8];
    if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, "WLAX1", 5) != 0) { std::fclose(f); return 1; }
    std::fread(g_last_aux_volume, 2, 3, f);
    std::fread(&g_comp_pos, 4, 1, f);
    std::fread(&g_out_last_vol, 2, 1, f);
    std::vector<int16_t> out;
    g_replay_out = &out;
    std::vector<uint8_t> patches;
    uint64_t frames = 0;
    for (;;) {
        uint32_t addr, size, n;
        if (std::fread(&addr, 4, 1, f) != 1 || std::fread(&size, 4, 1, f) != 1 || std::fread(&n, 4, 1, f) != 1) break;
        patches.resize(n);
        if (std::fread(patches.data(), 1, n, f) != n) break;
        for (size_t i = 0; i + 5 <= n;) {
            uint32_t va = patches[i] | patches[i + 1] << 8 | patches[i + 2] << 16 | (uint32_t)patches[i + 3] << 24;
            int len = patches[i + 4];
            if (mem::is_ram(va, len)) std::memcpy(ptr(va), &patches[i + 5], len);
            i += 5 + len;
        }
        ax_command_list_impl(addr, size);
        frames++;
    }
    std::fclose(f);
    g_replay_out = nullptr;
    FILE* w = std::fopen(wav_path, "wb");
    if (!w) return 1;
    uint32_t data = (uint32_t)(out.size() * 2), riff = 36 + data, fmt_len = 16, rate = 32000, bps = 32000 * 4;
    uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
    std::fwrite("RIFF", 1, 4, w); std::fwrite(&riff, 4, 1, w); std::fwrite("WAVEfmt ", 1, 8, w);
    std::fwrite(&fmt_len, 4, 1, w); std::fwrite(&pcm, 2, 1, w); std::fwrite(&ch, 2, 1, w); std::fwrite(&rate, 4, 1, w);
    std::fwrite(&bps, 4, 1, w); std::fwrite(&align, 2, 1, w); std::fwrite(&bits, 2, 1, w);
    std::fwrite("data", 1, 4, w); std::fwrite(&data, 4, 1, w); std::fwrite(out.data(), 2, out.size(), w);
    std::fclose(w);
    std::printf("audio replay: %llu AX frames -> %s (%.1f s)\n", (unsigned long long)frames, wav_path, out.size() / 2 / 32000.0);
    std::printf("  voice chunks sent to a Wii Remote: %llu; PB word 107 values seen:", (unsigned long long)g_wm_voices);
    for (int k = 0; k < g_wm_nseen; k++) std::printf(" %04X", g_wm_seen[k]);
    std::printf("\n");
    return 0;
}

// ---- audio health ----
namespace {
struct Health {
    uint32_t written[4] = {}, played_gen[4] = {};  // per output buffer: AX writes counter, value at last play
    uint32_t latched_gen[4] = {};                   // value when the DMA last latched it
    uint64_t last_output_tb = 0;                    // timebase of the last AX OUTPUT
    uint64_t waits = 0;                             // DMA periods held back for a late AX frame
    uint32_t addr[4] = {};
    uint64_t blocks = 0, stale = 0, late = 0, max_late = 0;
    uint64_t window_start = 0, idle0 = 0;
    std::string last;
} g_health;
int health_slot(uint32_t a) {
    a &= 0x1FFFFFFFu;
    for (int i = 0; i < 4; i++)
        if (g_health.addr[i] == a) return i;
    for (int i = 0; i < 4; i++)
        if (!g_health.addr[i]) { g_health.addr[i] = a; return i; }
    return -1;
}
}  // namespace
void audio_note_output(uint32_t lr) {
    if (int s = health_slot(lr); s >= 0) g_health.written[s]++;
    g_health.last_output_tb = timebase();
}
bool audio_block_fresh(uint32_t addr) {
    if (timebase() - g_health.last_output_tb > kTbHz / 10) return true;  // AX not mixing (100 ms): plain DMA timing
    int s = health_slot(addr);
    if (s < 0 || g_health.written[s] != g_health.latched_gen[s]) return true;
    g_health.waits++;
    return false;
}
void audio_note_latch(uint32_t addr) {
    if (int s = health_slot(addr); s >= 0) g_health.latched_gen[s] = g_health.written[s];
}
void audio_note_dma_late(uint64_t t) {
    if (t > kTbHz / 1000 * 3) g_health.late++;  // a whole period (3 ms) behind
    g_health.max_late = std::max(g_health.max_late, t);
}
std::string audio_health() { return g_health.last; }
namespace {
bool health_on_play(uint32_t guest_addr) {  // true: this block was already played (no new AX mix)
    auto& h = g_health;
    bool stale = false;
    if (int s = health_slot(guest_addr); s >= 0) {
        if (h.written[s] == h.played_gen[s] && timebase() - h.last_output_tb < kTbHz / 10) {
            h.stale++;  // played again without a new AX mix
            stale = true;
        }
        h.played_gen[s] = h.written[s];
    }
    h.blocks++;
    uint64_t now = qpc();
    static const uint64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (uint64_t)f.QuadPart; }();
    if (!h.window_start) { h.window_start = now; h.idle0 = g_idle_qpc.load(); return stale; }
    if (now - h.window_start < freq * 5) return stale;
    double secs = (double)(now - h.window_start) / (double)freq;
    double idle = (double)(g_idle_qpc.load() - h.idle0) / (double)freq / secs * 100.0;
    char b[256];
    std::snprintf(b, sizeof b, "last %.0f s: %llu blocks, %llu replayed without a new mix, %llu serviced >3 ms late (max %.1f ms), %llu waits for AX | game thread idle %.0f%%",
                  secs, (unsigned long long)h.blocks, (unsigned long long)h.stale, (unsigned long long)h.late,
                  (double)h.max_late * 1000.0 / (double)kTbHz, (unsigned long long)h.waits, idle);
    h.last = b;
    if (h.stale || h.late) log("audio", "%s", b);
    h.blocks = h.stale = h.late = h.max_late = h.waits = 0;
    h.window_start = now;
    h.idle0 = g_idle_qpc.load();
    return stale;
}
}  // namespace

// Paused (in-game menu): stop the voice. audio_push starts it again once the jitter buffer refills.
void audio_pause() {
    if (!g_host.src || !g_host.playing) return;
    g_host.src->Stop();
    g_host.playing = false;
    g_host.stall_since = 0;
}

// One AI DMA block (big-endian s16 pairs, R then L) has been "played": send it to the host.
void audio_push(uint32_t guest_addr, uint32_t bytes) {
    bool stale = health_on_play(guest_addr);
    {   // Debug: WL_AUDIO_DUMP=file.raw writes the stream as played (s16 LE stereo, 32 kHz), also when muted.
        static FILE* dump = std::getenv("WL_AUDIO_DUMP") ? std::fopen(std::getenv("WL_AUDIO_DUMP"), "wb") : nullptr;
        uint32_t va = p2v(guest_addr & 0x1FFFFFFFu);
        if (dump && mem::is_ram(va, bytes)) {
            std::vector<int16_t> d;
            for (uint32_t i = 0; i + 4 <= bytes; i += 4) { d.push_back((int16_t)r16(va + i + 2)); d.push_back((int16_t)r16(va + i)); }
            std::fwrite(d.data(), 2, d.size(), dump);
            std::fflush(dump);
        }
    }
    static const bool mute = std::getenv("WL_MUTE") != nullptr;
    if (mute || !host_init()) return;
    {   // volume / mute can change at any time (in-game menu)
        static float applied = -1;
        const auto& cfg = config::get();
        float v = cfg.mute ? 0.0f : cfg.volume;
        if (v != applied) { g_host.src->SetVolume(v); applied = v; }
    }
    uint32_t a = p2v(guest_addr & 0x1FFFFFFFu);
    if (!mem::is_ram(a, bytes)) return;
    auto& h = g_host;
    // A block played again because the game was late with its mix (rare; the AI DMA waits for it up
    // to 40 ms) would repeat 3 ms of sound, an audible buzz. Instead fade the last sample out to
    // silence, and fade the next fresh block in over 1 ms: a soft dip instead of a glitch.
    static int16_t last_l = 0, last_r = 0;
    static bool fade_in = false;
    uint32_t frames = bytes / 4;
    for (uint32_t i = 0; i < frames; i++) {
        int16_t l = (int16_t)r16(a + i * 4 + 2), r = (int16_t)r16(a + i * 4);
        if (stale) {
            int32_t g = (int32_t)(frames - 1 - i) * 256 / std::max<uint32_t>(frames, 1);
            l = (int16_t)(last_l * g / 256);
            r = (int16_t)(last_r * g / 256);
        } else if (fade_in && i < 32) {
            l = (int16_t)(l * (int32_t)(i + 1) / 32);
            r = (int16_t)(r * (int32_t)(i + 1) / 32);
        }
        h.pending.push_back(l);
        h.pending.push_back(r);
    }
    if (stale) {
        fade_in = true;
        last_l = last_r = 0;
    } else {
        fade_in = false;
        if (frames) { last_l = (int16_t)r16(a + (frames - 1) * 4 + 2); last_r = (int16_t)r16(a + (frames - 1) * 4); }
    }
    if (h.pending.size() < 32000 / 100 * 2) return;  // submit in ~10 ms chunks
    // Jitter buffer: the game produces audio in bursts (AX only runs between graphics work), so
    // keep ~60 ms queued before playing, pause and refill after an underrun instead of stuttering
    // on every late block, and drop only when more than ~300 ms has piled up.
    XAUDIO2_VOICE_STATE st{};
    h.src->GetState(&st, 0);
    static uint64_t submits = 0, drops = 0, underruns = 0;
    if (++submits % 6000 == 0)
        log("audio", "host: playing %d, queued %u, samples played %llu, submits %llu, drops %llu, underruns %llu",
            (int)h.playing, st.BuffersQueued, (unsigned long long)st.SamplesPlayed, (unsigned long long)submits,
            (unsigned long long)drops, (unsigned long long)underruns);
    if (h.playing && st.BuffersQueued == 0) underruns++;
    // Stall watchdog: playing with data queued but nothing consumed for 0.5 s -> device is gone.
    if (h.playing && st.BuffersQueued > 0) {
        uint64_t now_ms = GetTickCount64();
        if (st.SamplesPlayed != h.last_played) { h.last_played = st.SamplesPlayed; h.stall_since = now_ms; }
        else if (!h.stall_since) h.stall_since = now_ms;
        else if (now_ms - h.stall_since > 500) { host_shutdown("playback stalled"); return; }
    }
    if (st.BuffersQueued > 30) {
        drops++;
        h.pending.clear();
        return;
    }
    if (h.playing && st.BuffersQueued == 0) {
        h.src->Stop();
        h.playing = false;
    }
    auto& buf = h.ring[h.ring_pos++ % h.ring.size()];
    buf.swap(h.pending);
    h.pending.clear();
    XAUDIO2_BUFFER xb{};
    xb.AudioBytes = (UINT32)(buf.size() * 2);
    xb.pAudioData = (const BYTE*)buf.data();
    h.src->SubmitSourceBuffer(&xb);
    if (!h.playing && st.BuffersQueued + 1 >= 6) {
        h.src->Start();
        h.playing = true;
    }
}

}  // namespace rt
