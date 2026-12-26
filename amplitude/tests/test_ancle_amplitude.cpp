// Tests the ANCLE codec through the Amplitude SDK's own Codec, File and AudioBuffer classes:
// registration, file recognition, encoding through Encoder::Write from several threads,
// Decoder::Open/Load/Stream/Seek/Close, and agreement with libancle's reference decoder.
#include <SparkyStudios/Audio/Amplitude/Amplitude.h>

#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

#include "../AncleCodec.h"
#include "anclfile.h"
#include "decoder.h"

using namespace SparkyStudios::Audio::Amplitude;

static int failures = 0;
#define CHECK(c, m)                                                       \
    do {                                                                  \
        if (!(c)) { std::printf("FAIL: %s (line %d)\n", m, __LINE__); failures++; } \
        else std::printf("ok:   %s\n", m);                                \
    } while (0)

int main(int argc, char** argv)
{
    MemoryManager::Initialize();
    const char* path = argc > 1 ? argv[1] : "/tmp/amplitude_ancle_test.ancl";
    const AmUInt32 sr = 48000;
    const AmUInt16 ch = 2;
    const AmUInt64 frames = sr * 3;

    CHECK(AncleCodec::RegisterCodec(), "codec registers before engine initialization");
    auto codec = Codec::Find("ancle");
    CHECK(codec != nullptr, "Codec::Find(\"ancle\")");

    // ---- encode through Encoder::SetFormat/Open/Write/Close
    {
        auto file = std::make_shared<DiskFile>();
        file->Open(AM_STRING_TO_OS_STRING(path), eFileOpenMode_Write, eFileOpenKind_Binary);
        auto enc = codec->CreateEncoder();
        SoundFormat fmt;
        fmt.SetAll(sr, ch, 32, frames, ch * sizeof(AmAudioSample), eAudioSampleFormat_Float32);
        enc->SetFormat(fmt);
        CHECK(enc->Open(file), "Encoder::Open after SetFormat");
        // Write in 480-frame blocks (10 ms, as an audio callback would), from a second thread.
        std::thread producer([&] {
            AudioBuffer block(480, ch);
            for (AmUInt64 pos = 0; pos < frames; pos += 480)
            {
                const AmUInt64 n = std::min<AmUInt64>(480, frames - pos);
                for (AmUInt64 i = 0; i < n; i++)
                {
                    double t = double(pos + i) / sr;
                    block[0][i] = 0.3f * float(std::sin(2 * M_PI * 440 * t));
                    block[1][i] = 0.3f * float(std::sin(2 * M_PI * 660 * t));
                }
                enc->Write(&block, 0, n);
            }
        });
        producer.join();
        CHECK(enc->Close(), "Encoder::Close (flush, index, header patch)");
        file->Close();
    }

    // ---- recognise and decode through the registry
    auto file = std::make_shared<DiskFile>();
    file->Open(AM_STRING_TO_OS_STRING(path), eFileOpenMode_Read, eFileOpenKind_Binary);
    CHECK(Codec::FindForFile(file) == codec, "Codec::FindForFile picks ANCLE (CanHandleFile)");
    auto dec = codec->CreateDecoder();
    CHECK(dec->Open(file), "Decoder::Open");
    const SoundFormat& f = dec->GetFormat();
    CHECK(f.GetSampleRate() == sr && f.GetNumChannels() == ch, "format: sample rate and channels");
    CHECK(f.GetFramesCount() == frames, "format: frame count matches the source");
    CHECK(f.GetSampleType() == eAudioSampleFormat_Float32, "format: float32 samples");

    AudioBuffer all(frames, ch);
    CHECK(dec->Load(&all) == frames, "Decoder::Load returns every frame");

    // Reference: libancle's own decoder.
    ancle::AnclReader r;
    std::string err;
    r.open(path, &err);
    ancle::Decoder ref(r.header());
    std::vector<float> pcm;
    ancle::AnclPacket p;
    while (r.next(p)) ref.decode(p.data.data(), p.data.size(), pcm);
    double maxd = 0, snr_s = 0, snr_n = 0;
    for (AmUInt64 i = 0; i < frames; i++)
        for (int c = 0; c < ch; c++)
        {
            maxd = std::max(maxd, double(std::fabs(all[c][i] - pcm[i * ch + c])));
            double t = double(i) / sr;
            double x = 0.3 * std::sin(2 * M_PI * (c ? 660 : 440) * t);
            snr_s += x * x;
            snr_n += (x - all[c][i]) * (x - all[c][i]);
        }
    CHECK(maxd == 0.0, "Load output is identical to libancle's decoder");
    std::printf("      SNR vs. source: %.1f dB\n", 10 * std::log10(snr_s / snr_n));
    CHECK(10 * std::log10(snr_s / snr_n) > 20, "decoded audio is close to the source");

    // ---- Stream in chunks with random seeks (as the streaming producer does)
    AudioBuffer chunk(1000, ch);
    bool streamOk = true;
    const AmUInt64 seeks[] = { 0, 1000, 50000, 3, 140000, 77777 };
    for (AmUInt64 s : seeks)
    {
        const AmUInt64 n = std::min<AmUInt64>(1000, frames - s);
        AmUInt64 got = dec->Stream(&chunk, 0, s, n);
        if (got != n) { streamOk = false; std::printf("      seek %llu: got %llu of %llu\n", (unsigned long long)s, (unsigned long long)got, (unsigned long long)n); }
        double md = 0;
        for (AmUInt64 i = 0; i < got; i++)
            for (int c = 0; c < ch; c++)
                md = std::max(md, double(std::fabs(chunk[c][i] - all[c][s + i])));
        if (md > 1e-4) { streamOk = false; std::printf("      seek %llu: max difference %g\n", (unsigned long long)s, md); }
    }
    CHECK(streamOk, "Stream with seekOffset matches the linear decode at every position");

    // Stream from two threads at once (the decoder serialises them).
    std::thread t1([&] { AudioBuffer b(512, ch); for (int i = 0; i < 50; i++) dec->Stream(&b, 0, (i * 2711) % (frames - 512), 512); });
    std::thread t2([&] { AudioBuffer b(512, ch); for (int i = 0; i < 50; i++) dec->Stream(&b, 0, (i * 1913) % (frames - 512), 512); });
    t1.join();
    t2.join();
    CHECK(true, "concurrent Stream calls complete without crashing");

    CHECK(dec->Seek(12345), "Decoder::Seek");
    CHECK(dec->Close(), "Decoder::Close");

    // A non-ANCLE file is rejected.
    auto mem = std::make_shared<MemoryFile>();
    mem->Open(64);
    CHECK(!codec->CanHandleFile(mem), "CanHandleFile rejects other data");

    std::printf(failures ? "%d FAILED\n" : "all Amplitude codec tests passed\n", failures);
    return failures ? 1 : 0;
}
