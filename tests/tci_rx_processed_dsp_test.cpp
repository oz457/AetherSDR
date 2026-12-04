// RFC #6864: the per-slice processed-RX tap in AudioEngine.
//
// Socket-free. Drives AudioEngine::processTciSliceAudio() with injected PCM
// and reads tciSliceProcessedAudioReady. Covers: one tap per slice, the
// generation token coming back unchanged, nothing during TX, nothing for
// misaligned input, release per slice and for all, and with NR switched on:
// nothing until the slice's own NR instance exists, then audio that NR
// actually changed. The raw/processed source switch and the 500 ms fallback
// are covered at the TCI route level in tci_rx_audio_test.
#include "TestSettingsProfile.h"
#include "core/AudioEngine.h"

#include <QCoreApplication>
#include <QList>
#include <cmath>
#include <cstdio>

namespace AetherSDR {

class AudioEngineTciSliceTestAccess {
public:
    // The slice tap prepares its NR instance off the audio thread, on the
    // same task list as the Kiwi sources.
    static void waitForDspInitialization(AudioEngine& audio)
    {
        audio.m_dspInitializationTasks.waitForFinished();
    }
};

} // namespace AetherSDR

using namespace AetherSDR;

namespace {

int failures = 0;

void check(bool condition, const char* claim)
{
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", claim);
    failures += !condition;
}

constexpr int kFrames = 480; // 20 ms at 24 kHz

QByteArray toneBlock(int block)
{
    QByteArray pcm(kFrames * 2 * static_cast<int>(sizeof(float)), Qt::Uninitialized);
    auto* s = reinterpret_cast<float*>(pcm.data());
    for (int i = 0; i < kFrames; ++i) {
        const double t = static_cast<double>(block * kFrames + i) / 24000.0;
        const float v = 0.25f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 700.0 * t));
        s[2 * i] = v;
        s[2 * i + 1] = v;
    }
    return pcm;
}

struct Emitted {
    int slice;
    quint64 generation;
    QByteArray pcm;
};

void perSliceTap()
{
    AudioEngine audio;
    QList<Emitted> emitted;
    QObject::connect(&audio, &AudioEngine::tciSliceProcessedAudioReady,
                     [&emitted](int slice, quint64 generation, const QByteArray& pcm) {
                         emitted.append({slice, generation, pcm});
                     });

    check(audio.tciSliceDspCount() == 0, "no slice tap exists before any audio");
    audio.processTciSliceAudio(3, 7, toneBlock(0));
    audio.processTciSliceAudio(5, 9, toneBlock(0));
    check(audio.tciSliceDspCount() == 2, "each slice gets its own processing state");
    check(emitted.size() == 2 && emitted[0].slice == 3 && emitted[1].slice == 5,
          "processed audio comes back tagged with its own slice");
    check(emitted.size() == 2 && emitted[0].generation == 7 && emitted[1].generation == 9,
          "the generation token comes back unchanged");
    check(!emitted.isEmpty() && emitted[0].pcm.size() % (2 * int(sizeof(float))) == 0,
          "processed audio is whole 24 kHz stereo frames");
    check(audio.tciSliceDspBlocks() == 2, "the block counter follows the emitted blocks");

    const int before = emitted.size();
    QByteArray odd = toneBlock(1);
    odd.chop(4);
    audio.processTciSliceAudio(3, 7, odd);
    audio.processTciSliceAudio(3, 7, QByteArray());
    audio.processTciSliceAudio(-1, 7, toneBlock(1));
    check(emitted.size() == before, "misaligned, empty or slice-less input emits nothing");

    audio.setRadioTransmitting(true, true);
    audio.processTciSliceAudio(3, 7, toneBlock(2));
    check(emitted.size() == before, "nothing is emitted during TX, so raw takes over");
    audio.setRadioTransmitting(false, false);
    audio.processTciSliceAudio(3, 7, toneBlock(3));
    check(emitted.size() == before + 1, "processing resumes after TX");

    audio.releaseTciSliceDsp(3);
    check(audio.tciSliceDspCount() == 1, "releasing one slice keeps the others");
    audio.releaseTciSliceDsp(-1);
    check(audio.tciSliceDspCount() == 0, "releasing all drops every slice tap");
}

// #7380 review: with NR on, the tap must run the slice's own NR instance.
// RNNoise is always built, so this runs on every CI platform.
void noiseReductionRuns()
{
    AudioEngine audio;
    audio.setRn2Enabled(true);
    check(audio.rn2Enabled(), "RN2 switches on for the NR test");
    // The engine schedules the Kiwi sources' NR on enable; let that settle
    // so the tap's own scheduling is what is measured below.
    AudioEngineTciSliceTestAccess::waitForDspInitialization(audio);

    QList<Emitted> emitted;
    QObject::connect(&audio, &AudioEngine::tciSliceProcessedAudioReady,
                     [&emitted](int slice, quint64 generation, const QByteArray& pcm) {
                         emitted.append({slice, generation, pcm});
                     });

    audio.processTciSliceAudio(3, 1, toneBlock(0));
    check(emitted.isEmpty() && audio.tciSliceDspBlocks() == 0,
          "nothing is emitted before the slice's NR instance exists");
    check(audio.tciSliceDspCount() == 1, "the first block creates the slice tap");

    AudioEngineTciSliceTestAccess::waitForDspInitialization(audio);
    bool changed = false;
    for (int block = 1; block <= 25; ++block) {
        const QByteArray in = toneBlock(block);
        const int seen = emitted.size();
        audio.processTciSliceAudio(3, 1, in);
        if (emitted.size() > seen && emitted.last().pcm != in) {
            changed = true;
        }
    }
    check(!emitted.isEmpty(), "blocks are emitted once the NR instance is prepared");
    check(changed, "the emitted audio is what NR made of it, not the input");
    bool aligned = !emitted.isEmpty();
    for (const Emitted& e : emitted) {
        aligned = aligned && e.slice == 3 && e.generation == 1
            && !e.pcm.isEmpty() && e.pcm.size() % (2 * int(sizeof(float))) == 0;
    }
    check(aligned, "NR output is whole stereo frames tagged with slice and generation");

    audio.releaseTciSliceDsp(-1);
    audio.setRn2Enabled(false);
}

} // namespace

int main(int argc, char** argv)
{
    TestSettingsProfile profile(QStringLiteral("tci-rx-processed-dsp"));
    QCoreApplication app(argc, argv);
    if (!profile.isValid()) {
        std::printf("[FAIL] isolated settings profile\n");
        return 1;
    }
    perSliceTap();
    noiseReductionRuns();
    return failures ? 1 : 0;
}
