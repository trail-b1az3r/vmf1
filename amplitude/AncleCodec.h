// ANCLE codec for the Amplitude Audio SDK.
//
// Register it before the engine is initialized:
//
//     #include "AncleCodec.h"
//     SparkyStudios::Audio::Amplitude::AncleCodec::RegisterCodec();   // before amEngine->Initialize()
//
// or load the plugin library (libAmplitudeAncleCodec) with Engine::LoadPlugin(), which calls the
// same registration from its descriptor.
//
// Threading: Open() reads the whole file into memory and Load() decodes it entirely, both on the
// caller's thread. Stream() and Seek() only decode from memory (no file I/O) and are protected by
// a mutex, so the streaming thread never blocks on the disk. Encoder::Write() is thread-safe and
// only copies samples into a queue; a worker thread runs the encoder (MDCT, psychoacoustics and
// neural entropy coding) and writes packets to the file.
#pragma once

#include <SparkyStudios/Audio/Amplitude/Amplitude.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ancle {
class Decoder;
class Encoder;
class AnclReader;
class AnclWriter;
}  // namespace ancle

namespace SparkyStudios::Audio::Amplitude
{
    class AncleCodec final : public Codec
    {
    public:
        class AncleDecoder final : public Decoder
        {
        public:
            explicit AncleDecoder(const Codec* codec);
            ~AncleDecoder() override;

            bool Open(std::shared_ptr<File> file) override;
            bool Close() override;
            AmUInt64 Load(AudioBuffer* out) override;
            AmUInt64 Stream(AudioBuffer* out, AmUInt64 bufferOffset, AmUInt64 seekOffset, AmUInt64 length) override;
            bool Seek(AmUInt64 offset) override;

        private:
            bool SeekLocked(AmUInt64 offset);
            bool FillLocked(AmUInt64 frames);

            std::mutex _mutex;
            std::unique_ptr<ancle::AnclReader> _reader;
            std::unique_ptr<ancle::Decoder> _decoder;
            std::vector<AmReal32> _pcm;  // decoded, interleaved, not yet consumed
            AmUInt64 _pcmStart = 0;      // frame index of _pcm[0]
            AmUInt64 _position = 0;      // next frame Stream() will return without seeking
            bool _eof = false;
            bool _initialized = false;
        };

        class AncleEncoder final : public Encoder
        {
        public:
            explicit AncleEncoder(const Codec* codec);
            ~AncleEncoder() override;

            bool Open(std::shared_ptr<File> file) override;
            bool Close() override;
            void SetFormat(const SoundFormat& format) override;
            AmUInt64 Write(AudioBuffer* in, AmUInt64 offset, AmUInt64 length) override;

        private:
            void WorkerMain();

            std::shared_ptr<File> _file;
            std::unique_ptr<ancle::Encoder> _encoder;
            std::unique_ptr<ancle::AnclWriter> _writer;
            struct Sink;
            std::unique_ptr<Sink> _sink;
            std::mutex _mutex;
            std::condition_variable _cv;
            std::deque<std::vector<AmReal32>> _queue;
            std::thread _worker;
            std::atomic<bool> _closing{ false };
            AmUInt64 _written = 0;
            bool _formatSet = false;
            bool _initialized = false;
        };

        AncleCodec();
        ~AncleCodec() override = default;

        [[nodiscard]] std::shared_ptr<Decoder> CreateDecoder() override;
        [[nodiscard]] std::shared_ptr<Encoder> CreateEncoder() override;
        [[nodiscard]] bool CanHandleFile(std::shared_ptr<File> file) const override;

        // Encoder settings used by encoders created after the call.
        struct Settings
        {
            float quality = 6.0f;      // VBR quality 0..10
            AmUInt32 bitrate = 0;      // > 0: ABR at this many bits/s
            int layers = 1;            // 1..3
            int entropyMode = 2;       // 0 ACM, 1 LM, 2 MIX
        };
        void SetEncoderSettings(const Settings& s) { _settings = s; }
        [[nodiscard]] const Settings& GetEncoderSettings() const { return _settings; }

        // Registers a shared AncleCodec instance (call before Engine::Initialize()).
        static bool RegisterCodec();

    private:
        Settings _settings;
    };
} // namespace SparkyStudios::Audio::Amplitude
