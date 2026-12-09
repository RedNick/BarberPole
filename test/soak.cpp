// Barber Pole DSP Reliability & Audio Glitch Soak Runner (test/soak.cpp).
//
// Plain C++11 with no SDK dependencies. Exercises multiple independent BarberPole instances
// across sample rates, block sizes (including odd/prime sizes), synthetic signal types,
// parameter slams, BPM sweeps, dead-zone bypass checks, and injected NaN/Inf fault recovery.
//
// Build:
//   Linux/macOS: g++ -O2 -std=c++11 -Isrc -o test/bp_soak test/soak.cpp
//   Windows:     cl /O2 /EHsc /Isrc test\soak.cpp /Fe:test\bp_soak.exe
//
// Usage:
//   bp_soak --minutes 480 --decks 4 --report-dir soak-reports
//   bp_soak --minutes 0.25 --allow-vm-jitter --report-dir soak-reports

#include "barberpole_dsp.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <thread>
#else
#include <sys/stat.h>
#include <thread>
#endif

using barberpole::BarberPole;

namespace {

struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) : state(seed ? seed : 0x5EEDCAFEBABE1234ull) {}
    uint64_t nextU64() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return state;
    }
    uint32_t nextU32() { return (uint32_t)(nextU64() >> 32); }
    double nextUnit() { return (double)(nextU64() >> 11) * (1.0 / 9007199254740992.0); } // [0, 1)
    float nextSigned() { return (float)(nextUnit() * 2.0 - 1.0); }
    int nextInt(int bound) { return bound > 0 ? (int)(nextU32() % (uint32_t)bound) : 0; }
};

enum SignalMode {
    kSignalSmoothTone = 0,
    kSignalPinkNoise,
    kSignalTransients,
    kSignalSilence,
    kSignalClippedHot,
    kSignalModeCount
};

const char *signalModeName(SignalMode m) {
    switch (m) {
    case kSignalSmoothTone: return "smooth_tone";
    case kSignalPinkNoise:  return "pink_noise";
    case kSignalTransients: return "transients";
    case kSignalSilence:    return "silence";
    case kSignalClippedHot: return "clipped_hot";
    default: return "unknown";
    }
}

struct PinkState {
    double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
    float next(Rng &rng) {
        const double white = (double)rng.nextSigned();
        b0 = 0.99886 * b0 + white * 0.0555179;
        b1 = 0.99332 * b1 + white * 0.0750759;
        b2 = 0.96900 * b2 + white * 0.1538520;
        b3 = 0.86650 * b3 + white * 0.3104856;
        b4 = 0.55000 * b4 + white * 0.5329522;
        b5 = -0.7616 * b5 - white * 0.0168980;
        const double pink = b0 + b1 + b2 + b3 + b4 + b5 + b6 + white * 0.5362;
        b6 = white * 0.115926;
        return (float)(pink * 0.045);
    }
};

struct GlitchEvent {
    double elapsedSecs = 0.0;
    uint64_t block = 0;
    int deck = 0;
    int sampleRate = 48000;
    int blockFrames = 256;
    std::string action;
    std::string kind;
    double value = 0.0;
};

struct DeckState {
    BarberPole fx;
    float color = 0.5f;
    float speed = 0.5f;
    float resonance = 0.4f;
    float strength = 0.5f;
    double bpm = 126.0;
    SignalMode signal = kSignalSmoothTone;
    double tonePhase1 = 0.0;
    double tonePhase2 = 0.0;
    double transientPhase = 0.0;
    PinkState pinkL, pinkR;
    float prevL = 0.0f;
    float prevR = 0.0f;
    int skipClickBlocks = 2;
    std::string lastAction = "init";

    // ~2 s ring buffer of stereo output for first-glitch WAV capture
    std::vector<float> ring;
    size_t ringWriteFrame = 0;
    size_t ringFilledFrames = 0;

    void initRing(int sampleRate) {
        const size_t cap = (size_t)std::max(sampleRate * 2, 44100);
        ring.assign(cap * 2, 0.0f);
        ringWriteFrame = 0;
        ringFilledFrames = 0;
    }

    void pushRing(const float *buf, int frames) {
        if (ring.empty()) return;
        const size_t cap = ring.size() / 2;
        for (int i = 0; i < frames; ++i) {
            ring[2 * ringWriteFrame]     = buf[2 * i];
            ring[2 * ringWriteFrame + 1] = buf[2 * i + 1];
            ringWriteFrame = (ringWriteFrame + 1) % cap;
            if (ringFilledFrames < cap) ++ringFilledFrames;
        }
    }
};

void ensureDir(const std::string &path) {
    if (path.empty() || path == ".") return;
#ifdef _WIN32
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:   out += c; break;
        }
    }
    return out;
}

// Writes a standard 32-bit IEEE float stereo WAV file from a deck's ring buffer.
bool writeFloatWav(const std::string &path, int sampleRate, const DeckState &deck) {
    if (deck.ring.empty() || deck.ringFilledFrames == 0) return false;
    const size_t cap = deck.ring.size() / 2;
    const size_t frames = deck.ringFilledFrames;
    const size_t startFrame = (deck.ringWriteFrame + cap - frames) % cap;

    std::ofstream f(path.c_str(), std::ios::binary);
    if (!f) return false;

    const uint32_t dataBytes = (uint32_t)(frames * 2 * sizeof(float));
    const uint32_t riffSize = 36 + dataBytes;
    const uint16_t audioFormat = 3; // IEEE float
    const uint16_t channels = 2;
    const uint32_t sr = (uint32_t)sampleRate;
    const uint32_t byteRate = sr * channels * sizeof(float);
    const uint16_t blockAlign = channels * sizeof(float);
    const uint16_t bitsPerSample = 32;
    const uint32_t fmtSize = 16;

    f.write("RIFF", 4);
    f.write(reinterpret_cast<const char *>(&riffSize), 4);
    f.write("WAVE", 4);
    f.write("fmt ", 4);
    f.write(reinterpret_cast<const char *>(&fmtSize), 4);
    f.write(reinterpret_cast<const char *>(&audioFormat), 2);
    f.write(reinterpret_cast<const char *>(&channels), 2);
    f.write(reinterpret_cast<const char *>(&sr), 4);
    f.write(reinterpret_cast<const char *>(&byteRate), 4);
    f.write(reinterpret_cast<const char *>(&blockAlign), 2);
    f.write(reinterpret_cast<const char *>(&bitsPerSample), 2);
    f.write("data", 4);
    f.write(reinterpret_cast<const char *>(&dataBytes), 4);

    for (size_t i = 0; i < frames; ++i) {
        const size_t idx = (startFrame + i) % cap;
        float lr[2] = { deck.ring[2 * idx], deck.ring[2 * idx + 1] };
        if (!std::isfinite(lr[0])) lr[0] = 0.0f;
        if (!std::isfinite(lr[1])) lr[1] = 0.0f;
        f.write(reinterpret_cast<const char *>(lr), sizeof(lr));
    }
    return f.good();
}

void generateBlock(DeckState &d, int sampleRate, float *buf, int frames, Rng &rng) {
    const double invSr = 1.0 / (double)sampleRate;
    const double twoPi = 2.0 * barberpole::kPi;
    switch (d.signal) {
    case kSignalSmoothTone: {
        const double inc1 = twoPi * 220.0 * invSr;
        const double inc2 = twoPi * 440.0 * invSr;
        for (int i = 0; i < frames; ++i) {
            const float l = (float)(0.18 * std::sin(d.tonePhase1) + 0.07 * std::sin(d.tonePhase2));
            const float r = (float)(0.18 * std::sin(d.tonePhase1 + 0.3) + 0.07 * std::sin(d.tonePhase2 + 0.6));
            d.tonePhase1 += inc1;
            d.tonePhase2 += inc2;
            if (d.tonePhase1 >= twoPi) d.tonePhase1 -= twoPi;
            if (d.tonePhase2 >= twoPi) d.tonePhase2 -= twoPi;
            buf[2 * i] = l;
            buf[2 * i + 1] = r;
        }
        break;
    }
    case kSignalPinkNoise:
        for (int i = 0; i < frames; ++i) {
            buf[2 * i] = d.pinkL.next(rng);
            buf[2 * i + 1] = d.pinkR.next(rng);
        }
        break;
    case kSignalTransients: {
        const double beatInc = (128.0 / 60.0) * invSr;
        for (int i = 0; i < frames; ++i) {
            d.transientPhase += beatInc;
            if (d.transientPhase >= 1.0) d.transientPhase -= 1.0;
            const double env = std::exp(-d.transientPhase * 18.0);
            const double kick = env * std::sin(twoPi * (55.0 + 90.0 * env) * d.transientPhase * 0.45);
            const double click = (d.transientPhase < 0.01 ? 0.15 * rng.nextSigned() : 0.0);
            const float s = (float)(0.35 * kick + click);
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
        }
        break;
    }
    case kSignalSilence:
        std::memset(buf, 0, (size_t)frames * 2 * sizeof(float));
        break;
    case kSignalClippedHot:
        for (int i = 0; i < frames; ++i) {
            float l = rng.nextSigned() * 1.8f;
            float r = rng.nextSigned() * 1.8f;
            if (l > 0.95f) l = 0.95f; else if (l < -0.95f) l = -0.95f;
            if (r > 0.95f) r = 0.95f; else if (r < -0.95f) r = -0.95f;
            buf[2 * i] = l;
            buf[2 * i + 1] = r;
        }
        break;
    default:
        std::memset(buf, 0, (size_t)frames * 2 * sizeof(float));
        break;
    }
}

} // namespace

int main(int argc, char **argv) {
    double minutes = 1.0;
    int deckCount = 4;
    uint64_t seed = 0x5EEDCAFEBABE1234ull;
    std::string reportDir = "soak-reports";
    bool realtime = false;
    bool allowVmJitter = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--minutes" && i + 1 < argc) {
            minutes = std::atof(argv[++i]);
        } else if (arg == "--decks" && i + 1 < argc) {
            deckCount = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--seed" && i + 1 < argc) {
            seed = std::strtoull(argv[++i], nullptr, 0);
        } else if (arg == "--report-dir" && i + 1 < argc) {
            reportDir = argv[++i];
        } else if (arg == "--realtime") {
            realtime = true;
        } else if (arg == "--allow-vm-jitter") {
            allowVmJitter = true;
        }
    }

    const double targetSecs = std::max(1.0, minutes * 60.0);
    Rng rng(seed);

    const int sampleRates[] = { 44100, 48000, 88200, 96000, 192000 };
    const int blockSizes[]  = { 16, 32, 37, 64, 128, 131, 256, 509, 512, 1024, 2048 };
    const int kNumRates = (int)(sizeof(sampleRates) / sizeof(sampleRates[0]));
    const int kNumBlocks = (int)(sizeof(blockSizes) / sizeof(blockSizes[0]));

    int sampleRate = 48000;
    int blockFrames = 256;

    std::vector<DeckState> decks((size_t)deckCount);
    for (int d = 0; d < deckCount; ++d) {
        decks[d].fx.setStrength(decks[d].strength);
        decks[d].fx.prepare(sampleRate);
        decks[d].initRing(sampleRate);
        decks[d].signal = (d == 0) ? kSignalSmoothTone : (SignalMode)(d % kSignalModeCount);
    }

    std::vector<float> buf(2048 * 2);
    std::vector<float> inputCopy(2048 * 2);

    uint64_t blocksRendered = 0;
    uint64_t actionsExecuted = 0;
    uint64_t xruns = 0;
    uint64_t nanCount = 0;
    uint64_t runawayCount = 0;
    uint64_t clickCount = 0;
    uint64_t bypassViolations = 0;
    uint64_t faultRecoveriesChecked = 0;
    uint64_t faultRecoveryFailures = 0;
    double audioSecsRendered = 0.0;

    std::vector<double> blockCpuPct;
    blockCpuPct.reserve(200000);
    std::vector<double> blockMsSamples;
    blockMsSamples.reserve(200000);
    std::vector<GlitchEvent> sampleGlitches;

    // First-glitch WAV capture state
    int captureDeck = -1;
    int captureSr = 48000;
    int captureRemainingFrames = 0;
    bool wavWritten = false;
    std::string wavPath = reportDir + "/soak-glitch-first.wav";

    auto recordGlitch = [&](double elapsedSecs, int deckIdx, const std::string &kind, double val) {
        if (sampleGlitches.size() < 25) {
            GlitchEvent ev;
            ev.elapsedSecs = elapsedSecs;
            ev.block = blocksRendered;
            ev.deck = deckIdx;
            ev.sampleRate = sampleRate;
            ev.blockFrames = blockFrames;
            ev.action = decks[deckIdx].lastAction;
            ev.kind = kind;
            ev.value = val;
            sampleGlitches.push_back(ev);
        }
        if (captureDeck < 0 && !wavWritten) {
            captureDeck = deckIdx;
            captureSr = sampleRate;
            captureRemainingFrames = sampleRate; // ~1 s post-glitch
        }
    };

    std::printf("=== Barber Pole DSP Stress & Soak ===\n");
    std::printf("Target wall-clock: %.2f min | Decks: %d | Seed: 0x%llx | Realtime: %s | VM jitter: %s\n",
                minutes, deckCount, (unsigned long long)seed,
                realtime ? "true" : "false", allowVmJitter ? "true" : "false");
    std::fflush(stdout);

    const auto start = std::chrono::steady_clock::now();
    double nextLogSec = 10.0;

    while (true) {
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (elapsed >= targetSecs) break;

        // Fuzz action every 24 blocks
        bool injectFaultThisBlock = false;
        int faultDeck = -1;
        if (blocksRendered % 24 == 0) {
            const int op = rng.nextInt(12);
            const int d = rng.nextInt(deckCount);
            ++actionsExecuted;
            char desc[128];
            switch (op) {
            case 0: { // Colour knob slam (full left / centre / full right)
                const float choices[3] = { 0.0f, 0.5f, 1.0f };
                decks[d].color = choices[rng.nextInt(3)];
                std::snprintf(desc, sizeof(desc), "deck%d_color_slam_%.2f", d, decks[d].color);
                decks[d].lastAction = desc;
                break;
            }
            case 1: { // Colour knob continuous / random position
                decks[d].color = (float)rng.nextUnit();
                std::snprintf(desc, sizeof(desc), "deck%d_color_%.3f", d, decks[d].color);
                decks[d].lastAction = desc;
                break;
            }
            case 2: { // Dead-zone jitter around centre (0.475..0.525)
                decks[d].color = 0.475f + (float)(rng.nextUnit() * 0.05);
                std::snprintf(desc, sizeof(desc), "deck%d_deadzone_%.4f", d, decks[d].color);
                decks[d].lastAction = desc;
                break;
            }
            case 3: { // Speed slam
                decks[d].speed = (float)rng.nextUnit();
                std::snprintf(desc, sizeof(desc), "deck%d_speed_%.2f", d, decks[d].speed);
                decks[d].lastAction = desc;
                break;
            }
            case 4: { // Resonance slam
                decks[d].resonance = (rng.nextInt(2) == 0) ? (float)rng.nextUnit() : (rng.nextInt(2) ? 1.0f : 0.0f);
                std::snprintf(desc, sizeof(desc), "deck%d_reso_%.2f", d, decks[d].resonance);
                decks[d].lastAction = desc;
                break;
            }
            case 5: { // Strength slam (0% Traktor <-> 100% max)
                const float sChoices[4] = { 0.0f, 0.5f, 1.0f, (float)rng.nextUnit() };
                decks[d].strength = sChoices[rng.nextInt(4)];
                std::snprintf(desc, sizeof(desc), "deck%d_strength_%.2f", d, decks[d].strength);
                decks[d].lastAction = desc;
                break;
            }
            case 6: { // BPM sweep / edge tempo (including 0 = unknown fallback & extreme values)
                const int mode = rng.nextInt(5);
                if (mode == 0) decks[d].bpm = 0.0;
                else if (mode == 1) decks[d].bpm = 1000.0;
                else if (mode == 2) decks[d].bpm = 1.0;
                else decks[d].bpm = 60.0 + rng.nextUnit() * 140.0;
                std::snprintf(desc, sizeof(desc), "deck%d_bpm_%.1f", d, decks[d].bpm);
                decks[d].lastAction = desc;
                break;
            }
            case 7: { // Switch synthetic signal mode (keep deck 0 biased toward smooth tone for click checks)
                decks[d].signal = (d == 0 && rng.nextInt(2) == 0)
                    ? kSignalSmoothTone
                    : (SignalMode)rng.nextInt(kSignalModeCount);
                decks[d].skipClickBlocks = 2;
                std::snprintf(desc, sizeof(desc), "deck%d_signal_%s", d, signalModeName(decks[d].signal));
                decks[d].lastAction = desc;
                break;
            }
            case 8: { // Vary block size (including odd/prime sizes)
                blockFrames = blockSizes[rng.nextInt(kNumBlocks)];
                std::snprintf(desc, sizeof(desc), "blocksize_%d", blockFrames);
                decks[d].lastAction = desc;
                break;
            }
            case 9: { // Reset a single deck mid-stream
                decks[d].fx.reset();
                decks[d].skipClickBlocks = 2;
                std::snprintf(desc, sizeof(desc), "deck%d_reset", d);
                decks[d].lastAction = desc;
                break;
            }
            case 10: { // Sample rate change across all decks (rare: ~1/5 of op 10)
                if (rng.nextInt(5) == 0 && captureDeck < 0) {
                    sampleRate = sampleRates[rng.nextInt(kNumRates)];
                    for (int k = 0; k < deckCount; ++k) {
                        decks[k].fx.setStrength(decks[k].strength);
                        decks[k].fx.prepare(sampleRate);
                        decks[k].initRing(sampleRate);
                        decks[k].skipClickBlocks = 2;
                        std::snprintf(desc, sizeof(desc), "samplerate_%d", sampleRate);
                        decks[k].lastAction = desc;
                    }
                }
                break;
            }
            default: { // Injected NaN / Inf single-sample fault recovery test (only when effect is active, not dead-zone bypassed)
                const bool activeColor = std::fabs((double)decks[d].color - 0.5) * 2.0 > BarberPole::kDeadZone;
                if (decks[d].signal != kSignalSilence && activeColor && captureDeck < 0) {
                    injectFaultThisBlock = true;
                    faultDeck = d;
                    decks[d].skipClickBlocks = 3;
                    std::snprintf(desc, sizeof(desc), "deck%d_nan_inf_fault", d);
                    decks[d].lastAction = desc;
                }
                break;
            }
            }
        }

        const double budgetMs = ((double)blockFrames / (double)sampleRate) * 1000.0;
        const auto b0 = std::chrono::steady_clock::now();

        for (int d = 0; d < deckCount; ++d) {
            DeckState &deck = decks[d];
            generateBlock(deck, sampleRate, buf.data(), blockFrames, rng);
            const bool isFaultBlock = (injectFaultThisBlock && d == faultDeck && blockFrames >= 4);
            if (isFaultBlock) {
                buf[0] = std::numeric_limits<float>::quiet_NaN();
                buf[3] = std::numeric_limits<float>::infinity();
            }

            const bool inDeadZone = std::fabs((double)deck.color - 0.5) * 2.0 <= BarberPole::kDeadZone;
            const bool expectExactBypass = inDeadZone && deck.fx.bypassed() && !isFaultBlock;
            if (expectExactBypass) {
                std::memcpy(inputCopy.data(), buf.data(), (size_t)blockFrames * 2 * sizeof(float));
            }

            deck.fx.setStrength(deck.strength);
            deck.fx.setParams(deck.color, deck.speed, deck.resonance, deck.bpm / 60.0);
            deck.fx.process(buf.data(), blockFrames);

            if (expectExactBypass) {
                if (std::memcmp(inputCopy.data(), buf.data(), (size_t)blockFrames * 2 * sizeof(float)) != 0) {
                    ++bypassViolations;
                    recordGlitch(elapsed, d, "bypass_violation", (double)deck.color);
                }
            }

            deck.pushRing(buf.data(), blockFrames);

            // Inspect output samples
            const bool checkClicks = (deck.signal == kSignalSmoothTone && deck.skipClickBlocks == 0);
            for (int i = 0; i < blockFrames; ++i) {
                const float l = buf[2 * i];
                const float r = buf[2 * i + 1];
                if (!std::isfinite(l) || !std::isfinite(r)) {
                    ++nanCount;
                    recordGlitch(elapsed, d, "nan_or_inf", 0.0);
                    continue;
                }
                const float peak = std::fmax(std::fabs(l), std::fabs(r));
                if (peak > 7.9f) {
                    ++runawayCount;
                    recordGlitch(elapsed, d, "runaway_peak", (double)peak);
                }
                if (checkClicks) {
                    const float delta = std::fmax(std::fabs(l - deck.prevL), std::fabs(r - deck.prevR));
                    if (delta > 0.22f) {
                        ++clickCount;
                        recordGlitch(elapsed, d, "click_discontinuity", (double)delta);
                    }
                }
                deck.prevL = l;
                deck.prevR = r;
            }
            if (deck.skipClickBlocks > 0) --deck.skipClickBlocks;

            // If we injected a NaN/Inf fault, run an immediate follow-up block of smooth tone
            // and verify the deck recovered to finite, non-zero audio (didn't latch NaN).
            if (isFaultBlock) {
                ++faultRecoveriesChecked;
                const SignalMode prevSig = deck.signal;
                deck.signal = kSignalSmoothTone;
                generateBlock(deck, sampleRate, buf.data(), 256, rng);
                deck.fx.process(buf.data(), 256);
                deck.signal = prevSig;
                double energy = 0.0;
                bool allFinite = true;
                for (int i = 0; i < 512; ++i) {
                    if (!std::isfinite(buf[i])) allFinite = false;
                    else energy += (double)buf[i] * (double)buf[i];
                }
                if (!allFinite || std::sqrt(energy / 512.0) < 1e-4) {
                    ++faultRecoveryFailures;
                    recordGlitch(elapsed, d, "fault_recovery_failed", energy);
                }
            }

            if (captureDeck == d && !wavWritten) {
                captureRemainingFrames -= blockFrames;
                if (captureRemainingFrames <= 0) {
                    ensureDir(reportDir);
                    wavWritten = writeFloatWav(wavPath, captureSr, deck);
                    captureDeck = -1;
                }
            }
        }

        const double blockMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - b0).count();
        const double cpuPct = (blockMs / budgetMs) * 100.0;
        if (blockMsSamples.size() < 200000) {
            blockMsSamples.push_back(blockMs);
            blockCpuPct.push_back(cpuPct);
        }
        if (blockMs > budgetMs) ++xruns;

        ++blocksRendered;
        audioSecsRendered += (double)blockFrames / (double)sampleRate;

        if (realtime) {
            const double sleepMs = budgetMs - blockMs;
            if (sleepMs > 0.5) {
                std::this_thread::sleep_for(std::chrono::microseconds((int64_t)(sleepMs * 1000.0)));
            }
        }

        if (elapsed >= nextLogSec) {
            std::printf("[%6.1fs] audio=%.1fs blocks=%llu actions=%llu xruns=%llu clicks=%llu nans=%llu runaway=%llu bypass=%llu\n",
                        elapsed, audioSecsRendered,
                        (unsigned long long)blocksRendered,
                        (unsigned long long)actionsExecuted,
                        (unsigned long long)xruns,
                        (unsigned long long)clickCount,
                        (unsigned long long)nanCount,
                        (unsigned long long)runawayCount,
                        (unsigned long long)bypassViolations);
            std::fflush(stdout);
            nextLogSec += 10.0;
        }
    }

    // Flush pending first-glitch WAV capture if soak ended before 1 s post-glitch elapsed
    if (captureDeck >= 0 && !wavWritten) {
        ensureDir(reportDir);
        wavWritten = writeFloatWav(wavPath, captureSr, decks[captureDeck]);
    }

    const double totalWallSecs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    std::sort(blockMsSamples.begin(), blockMsSamples.end());
    std::sort(blockCpuPct.begin(), blockCpuPct.end());
    auto pct = [](const std::vector<double> &v, double p) -> double {
        if (v.empty()) return 0.0;
        const size_t idx = (size_t)((double)(v.size() - 1) * p);
        return v[idx];
    };

    const double p50Ms = pct(blockMsSamples, 0.50);
    const double p95Ms = pct(blockMsSamples, 0.95);
    const double p99Ms = pct(blockMsSamples, 0.99);
    const double maxMs = pct(blockMsSamples, 1.00);
    const double p99CpuPct = pct(blockCpuPct, 0.99);
    const double maxCpuPct = pct(blockCpuPct, 1.00);

    const bool latencyOk = allowVmJitter ? (p99CpuPct < 100.0) : (xruns == 0);
    const bool passed = (nanCount == 0) && (runawayCount == 0) && (clickCount == 0) &&
                        (bypassViolations == 0) && (faultRecoveryFailures == 0) && latencyOk;

    ensureDir(reportDir);
    const std::string jsonPath = reportDir + "/soak-report-latest.json";
    const std::string mdPath   = reportDir + "/soak-report-latest.md";

    {
        std::ofstream jf(jsonPath.c_str());
        if (jf) {
            jf << "{\n"
               << "  \"passed\": " << (passed ? "true" : "false") << ",\n"
               << "  \"seed\": " << seed << ",\n"
               << "  \"decks\": " << deckCount << ",\n"
               << "  \"duration_secs\": " << totalWallSecs << ",\n"
               << "  \"audio_secs_rendered\": " << audioSecsRendered << ",\n"
               << "  \"blocks_rendered\": " << blocksRendered << ",\n"
               << "  \"actions_executed\": " << actionsExecuted << ",\n"
               << "  \"xruns\": " << xruns << ",\n"
               << "  \"nan_or_inf_count\": " << nanCount << ",\n"
               << "  \"runaway_count\": " << runawayCount << ",\n"
               << "  \"click_discontinuity_count\": " << clickCount << ",\n"
               << "  \"bypass_violations\": " << bypassViolations << ",\n"
               << "  \"fault_recoveries_checked\": " << faultRecoveriesChecked << ",\n"
               << "  \"fault_recovery_failures\": " << faultRecoveryFailures << ",\n"
               << "  \"p50_block_ms\": " << p50Ms << ",\n"
               << "  \"p95_block_ms\": " << p95Ms << ",\n"
               << "  \"p99_block_ms\": " << p99Ms << ",\n"
               << "  \"max_block_ms\": " << maxMs << ",\n"
               << "  \"p99_cpu_pct\": " << p99CpuPct << ",\n"
               << "  \"max_cpu_pct\": " << maxCpuPct << ",\n"
               << "  \"first_glitch_wav\": " << (wavWritten ? ("\"" + jsonEscape(wavPath) + "\"") : "null") << ",\n"
               << "  \"sample_glitches\": [\n";
            for (size_t i = 0; i < sampleGlitches.size(); ++i) {
                const auto &g = sampleGlitches[i];
                jf << "    {\"elapsed_secs\": " << g.elapsedSecs
                   << ", \"block\": " << g.block
                   << ", \"deck\": " << g.deck
                   << ", \"sample_rate\": " << g.sampleRate
                   << ", \"block_frames\": " << g.blockFrames
                   << ", \"action\": \"" << jsonEscape(g.action) << "\""
                   << ", \"kind\": \"" << jsonEscape(g.kind) << "\""
                   << ", \"value\": " << g.value << "}"
                   << (i + 1 < sampleGlitches.size() ? "," : "") << "\n";
            }
            jf << "  ]\n}\n";
        }
    }

    {
        std::ofstream mf(mdPath.c_str());
        if (mf) {
            mf << "# Barber Pole DSP Soak Report\n\n"
               << "- **Status:** " << (passed ? "PASS" : "FAIL") << "\n"
               << "- **Seed:** `" << seed << "`\n"
               << "- **Wall-Clock:** " << totalWallSecs << " s\n"
               << "- **Audio Rendered:** " << audioSecsRendered << " s (" << (audioSecsRendered / 3600.0)
               << " h across " << deckCount << " decks, " << blocksRendered << " blocks)\n"
               << "- **Actions Executed:** " << actionsExecuted << "\n"
               << "- **Xruns:** " << xruns << "\n"
               << "- **Clicks / Discontinuities:** " << clickCount << "\n"
               << "- **NaN / Inf:** " << nanCount << "\n"
               << "- **Runaway Peaks (> 7.9):** " << runawayCount << "\n"
               << "- **Dead-Zone Bypass Violations:** " << bypassViolations << "\n"
               << "- **Fault Recoveries:** " << faultRecoveriesChecked << " checked, " << faultRecoveryFailures << " failed\n"
               << "- **Block Latency (ms):** p50=" << p50Ms << ", p95=" << p95Ms << ", p99=" << p99Ms << ", max=" << maxMs << "\n"
               << "- **CPU Budget Usage (%):** p99=" << p99CpuPct << "%, max=" << maxCpuPct << "%\n";
            if (wavWritten) {
                mf << "- **First Glitch WAV:** `" << wavPath << "`\n";
            }
            if (!sampleGlitches.empty()) {
                mf << "\n## Sample Glitches\n\n";
                for (const auto &g : sampleGlitches) {
                    mf << "- `[" << g.elapsedSecs << "s]` deck " << g.deck << " blk " << g.block
                       << " (" << g.sampleRate << " Hz / " << g.blockFrames << " f) **" << g.kind
                       << "** val=" << g.value << " action=`" << g.action << "`\n";
                }
            }
        }
    }

    std::printf("\n=== SOAK %s ===\n", passed ? "PASSED" : "FAILED");
    std::printf("Audio rendered: %.1fs (%.2fh x %d decks) | Actions: %llu | p99 CPU: %.2f%% | Xruns: %llu | Clicks: %llu | NaNs: %llu | Runaway: %llu | Bypass: %llu | Faults: %llu/%llu\n",
                audioSecsRendered, audioSecsRendered / 3600.0, deckCount,
                (unsigned long long)actionsExecuted, p99CpuPct,
                (unsigned long long)xruns, (unsigned long long)clickCount,
                (unsigned long long)nanCount, (unsigned long long)runawayCount,
                (unsigned long long)bypassViolations,
                (unsigned long long)(faultRecoveriesChecked - faultRecoveryFailures),
                (unsigned long long)faultRecoveriesChecked);
    std::printf("Report: %s\n", mdPath.c_str());
    return passed ? 0 : 1;
}
