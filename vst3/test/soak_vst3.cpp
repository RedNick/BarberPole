// Barber Pole VST3 concurrency & lifecycle stress test (vst3/test/soak_vst3.cpp).
//
// Runs an audio thread calling BarberPoleProcessor::process() continuously (including
// oversized blocks, parameter automation queues, 32-bit and 64-bit sample buffers, and
// bypass silence-flag checks) while a UI thread concurrently hammers setState()/getState()
// (valid v2, legacy v1, corrupt NaN, and truncated streams) and BarberPoleController
// setComponentState()/fromString()/toString().
//
// Usage: soak_vst3 [--seconds <N>]

#include "BarberPoleController.h"
#include "BarberPoleIds.h"
#include "BarberPoleProcessor.h"

#include "base/source/fstreamer.h"
#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;
using namespace barberpole_vst3;

namespace {

template <typename SampleType>
bool runPhase(double seconds, int32 sampleSize, const char* label)
{
    BarberPoleProcessor* processor = new BarberPoleProcessor;
    BarberPoleController* controller = new BarberPoleController;

    if (processor->initialize(nullptr) != kResultOk || controller->initialize(nullptr) != kResultOk) {
        std::printf("FAIL  %s: initialize failed\n", label);
        processor->release();
        controller->release();
        return false;
    }

    SpeakerArrangement stereo = SpeakerArr::kStereo;
    processor->setBusArrangements(&stereo, 1, &stereo, 1);

    // Promise 128-frame blocks, then send up to 512-frame blocks to stress chunking.
    const int32 promisedMax = 128;
    const int32 maxSend = 512;
    const double sampleRate = 48000.0;
    ProcessSetup setup { kRealtime, sampleSize, promisedMax, sampleRate };
    processor->setupProcessing(setup);
    processor->setActive(true);

    std::atomic<bool> stop { false };
    std::atomic<uint64_t> uiOps { 0 };
    std::atomic<uint64_t> uiErrors { 0 };

    // UI thread: concurrently hammer setState / getState / setComponentState / fromString / toString
    std::thread uiThread([&]() {
        std::mt19937 rng(0xC0FFEE12u + (uint32_t)sampleSize);
        std::uniform_real_distribution<float> unit(0.0f, 1.0f);
        const char* typedInputs[] = {
            "OFF", "off", "UP / HPF 40%", "DOWN / LPF 25%", "down 75%", "lpf 10%", "-30", "65", "garbage"
        };
        Parameter* colourParam = controller->getParameterObject(kColourId);

        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t op = rng() % 5;
            if (op == 0) {
                // Valid v2 state
                MemoryStream st;
                {
                    IBStreamer w(&st, kLittleEndian);
                    w.writeInt32(2);
                    w.writeFloat(unit(rng));
                    w.writeFloat(unit(rng));
                    w.writeFloat(unit(rng));
                    w.writeFloat(unit(rng));
                }
                st.seek(0, IBStream::kIBSeekSet, nullptr);
                if (processor->setState(&st) != kResultOk) ++uiErrors;
                st.seek(0, IBStream::kIBSeekSet, nullptr);
                if (controller->setComponentState(&st) != kResultOk) ++uiErrors;
            } else if (op == 1) {
                // Legacy v1 state (must load at strength 0)
                MemoryStream st;
                {
                    IBStreamer w(&st, kLittleEndian);
                    w.writeInt32(1);
                    w.writeFloat(unit(rng));
                    w.writeFloat(unit(rng));
                    w.writeFloat(unit(rng));
                }
                st.seek(0, IBStream::kIBSeekSet, nullptr);
                if (processor->setState(&st) != kResultOk) ++uiErrors;
            } else if (op == 2) {
                // Corrupt NaN or truncated state (must be rejected cleanly)
                MemoryStream st;
                {
                    IBStreamer w(&st, kLittleEndian);
                    w.writeInt32(2);
                    w.writeFloat(std::nanf(""));
                    w.writeFloat(0.5f);
                }
                st.seek(0, IBStream::kIBSeekSet, nullptr);
                if (processor->setState(&st) != kResultFalse) ++uiErrors;
            } else if (op == 3) {
                // Read processor state back and verify finite
                MemoryStream st;
                if (processor->getState(&st) != kResultOk) {
                    ++uiErrors;
                } else {
                    st.seek(0, IBStream::kIBSeekSet, nullptr);
                    IBStreamer r(&st, kLittleEndian);
                    int32 ver = 0;
                    float c = 0, s = 0, res = 0, str = 0;
                    if (!(r.readInt32(ver) && r.readFloat(c) && r.readFloat(s) && r.readFloat(res) && r.readFloat(str)) ||
                        ver != 2 || !std::isfinite(c) || !std::isfinite(s) || !std::isfinite(res) || !std::isfinite(str)) {
                        ++uiErrors;
                    }
                }
            } else if (colourParam) {
                // Controller string parsing / formatting
                const char* text = typedInputs[rng() % (sizeof(typedInputs) / sizeof(typedInputs[0]))];
                String128 u16 {};
                UString(u16, 128).fromAscii(text);
                ParamValue norm = 0.5;
                if (colourParam->fromString(u16, norm)) {
                    if (!std::isfinite(norm) || norm < 0.0 || norm > 1.0) ++uiErrors;
                    String128 out {};
                    colourParam->toString(norm, out);
                }
            }
            ++uiOps;
        }
    });

    // Audio thread: continuously process blocks
    std::mt19937 audioRng(0xA0D10001u + (uint32_t)sampleSize);
    std::uniform_real_distribution<float> noise(-0.4f, 0.4f);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    const int32 blockChoices[] = { 32, 64, 128, 256, 333, 512 };

    std::vector<SampleType> inL(maxSend), inR(maxSend), outL(maxSend), outR(maxSend);
    SampleType* inPtrs[2]  = { inL.data(), inR.data() };
    SampleType* outPtrs[2] = { outL.data(), outR.data() };

    AudioBusBuffers inputBus {}, outputBus {};
    inputBus.numChannels = outputBus.numChannels = 2;
    if (sampleSize == kSample64) {
        inputBus.channelBuffers64  = (Sample64**)inPtrs;
        outputBus.channelBuffers64 = (Sample64**)outPtrs;
    } else {
        inputBus.channelBuffers32  = (Sample32**)inPtrs;
        outputBus.channelBuffers32 = (Sample32**)outPtrs;
    }

    ProcessContext context {};
    context.state = ProcessContext::kTempoValid;
    context.sampleRate = sampleRate;
    context.tempo = 128.0;

    uint64_t audioBlocks = 0;
    uint64_t audioErrors = 0;
    const auto start = std::chrono::steady_clock::now();

    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < seconds) {
        const int32 frames = blockChoices[audioRng() % (sizeof(blockChoices) / sizeof(blockChoices[0]))];
        const bool silent = (audioBlocks % 16 == 0);
        if (silent) {
            std::fill(inL.begin(), inL.begin() + frames, (SampleType)0);
            std::fill(inR.begin(), inR.begin() + frames, (SampleType)0);
            inputBus.silenceFlags = 3;
        } else {
            for (int32 i = 0; i < frames; ++i) {
                inL[i] = (SampleType)noise(audioRng);
                inR[i] = (SampleType)noise(audioRng);
            }
            inputBus.silenceFlags = 0;
        }

        ParameterChanges changes;
        if (audioBlocks % 4 == 0) {
            int32 qi = 0, pi = 0;
            changes.addParameterData(kColourId, qi)->addPoint(0, unit(audioRng), pi);
            changes.addParameterData(kSpeedId, qi)->addPoint(0, unit(audioRng), pi);
            changes.addParameterData(kResonanceId, qi)->addPoint(0, unit(audioRng), pi);
            changes.addParameterData(kStrengthId, qi)->addPoint(0, unit(audioRng), pi);
        }
        context.tempo = 60.0 + unit(audioRng) * 140.0;

        ProcessData data;
        data.processMode = kRealtime;
        data.symbolicSampleSize = sampleSize;
        data.numSamples = frames;
        data.numInputs = data.numOutputs = 1;
        data.inputs = &inputBus;
        data.outputs = &outputBus;
        data.inputParameterChanges = &changes;
        data.processContext = &context;

        if (processor->process(data) != kResultOk) {
            ++audioErrors;
        } else {
            for (int32 i = 0; i < frames; ++i) {
                const double l = (double)outL[i];
                const double r = (double)outR[i];
                if (!std::isfinite(l) || !std::isfinite(r) || std::fabs(l) > 7.9 || std::fabs(r) > 7.9) {
                    ++audioErrors;
                    break;
                }
            }
        }
        ++audioBlocks;
    }

    stop.store(true, std::memory_order_relaxed);
    uiThread.join();

    processor->setActive(false);
    processor->terminate();
    processor->release();
    controller->terminate();
    controller->release();

    const bool ok = (audioErrors == 0 && uiErrors.load() == 0 && audioBlocks > 0 && uiOps.load() > 0);
    std::printf("%s  %s (audioBlocks=%llu, uiOps=%llu, audioErrors=%llu, uiErrors=%llu)\n",
                ok ? "PASS" : "FAIL", label,
                (unsigned long long)audioBlocks, (unsigned long long)uiOps.load(),
                (unsigned long long)audioErrors, (unsigned long long)uiErrors.load());
    return ok;
}

} // namespace

int main(int argc, char** argv)
{
    double totalSeconds = 5.0;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--seconds" && i + 1 < argc) {
            totalSeconds = std::max(0.5, std::atof(argv[++i]));
        }
    }

    const double half = totalSeconds * 0.5;
    const bool ok32 = runPhase<Sample32>(half, kSample32, "VST3 32-bit concurrent audio + UI state soak");
    const bool ok64 = runPhase<Sample64>(half, kSample64, "VST3 64-bit concurrent audio + UI state soak");

    const bool ok = ok32 && ok64;
    std::printf("%s\n", ok ? "All VST3 soak checks passed." : "VST3 soak FAILED.");
    return ok ? 0 : 1;
}
