#include "AncleCodec.h"

#include <algorithm>
#include <cstring>

#include "anclfile.h"
#include "decoder.h"
#include "encoder.h"

namespace SparkyStudios::Audio::Amplitude
{
    namespace
    {
        constexpr AmUInt8 kMagic[4] = { 'A', 'N', 'C', 'L' };

        bool ReadWholeFile(const std::shared_ptr<File>& file, std::vector<uint8_t>& out)
        {
            const AmSize length = file->Length();
            out.resize(length);
            file->Seek(0, eFileSeekOrigin_Start);
            AmSize got = 0;
            while (got < length)
            {
                const AmSize r = file->Read(out.data() + got, length - got);
                if (r == 0)
                    break;
                got += r;
            }
            out.resize(got);
            return got == length;
        }
    } // namespace

    // ------------------------------------------------------------------ decoder

    AncleCodec::AncleDecoder::AncleDecoder(const Codec* codec)
        : Decoder(codec)
    {}

    AncleCodec::AncleDecoder::~AncleDecoder()
    {
        Close();
    }

    bool AncleCodec::AncleDecoder::Open(std::shared_ptr<File> file)
    {
        std::lock_guard lock(_mutex);
        if (!file || !m_codec->CanHandleFile(file))
        {
            amLogError("The ANCLE codec cannot handle this file.");
            return false;
        }
        std::vector<uint8_t> data;
        if (!ReadWholeFile(file, data))
        {
            amLogError("Cannot read the ANCLE file.");
            return false;
        }
        _reader = std::make_unique<ancle::AnclReader>();
        std::string err;
        if (!_reader->openMemory(std::move(data), &err))
        {
            amLogError("Invalid ANCLE file: %s", err.c_str());
            _reader.reset();
            return false;
        }
        try
        {
            _decoder = std::make_unique<ancle::Decoder>(_reader->header());
        }
        catch (const std::exception& e)
        {
            amLogError("Cannot create the ANCLE decoder: %s", e.what());
            _reader.reset();
            return false;
        }
        const auto& h = _reader->header();
        AmUInt64 frames = h.total_samples;
        if (frames == 0 && _reader->frameCount() > 1)
            frames = static_cast<AmUInt64>(_reader->frameCount() - 1) * ancle::kFrame;
        m_format.SetAll(
            h.sample_rate, h.channels, 32, frames, h.channels * sizeof(AmAudioSample), eAudioSampleFormat_Float32);
        _pcm.clear();
        _pcmStart = 0;
        _position = 0;
        _eof = false;
        _initialized = true;
        return true;
    }

    bool AncleCodec::AncleDecoder::Close()
    {
        std::lock_guard lock(_mutex);
        _decoder.reset();
        _reader.reset();
        _pcm.clear();
        _initialized = false;
        m_format = SoundFormat();
        return true;
    }

    bool AncleCodec::AncleDecoder::SeekLocked(AmUInt64 offset)
    {
        const AmUInt64 channels = m_format.GetNumChannels();
        const AmUInt64 cached = _pcm.size() / channels;
        if (offset >= _pcmStart && offset <= _pcmStart + cached)
        {
            // Inside the decoded cache: just drop what is before the target.
            _pcm.erase(_pcm.begin(), _pcm.begin() + static_cast<std::ptrdiff_t>((offset - _pcmStart) * channels));
            _pcmStart = offset;
            _position = offset;
            return true;
        }
        const int64_t frame = static_cast<int64_t>(offset / ancle::kFrame);
        const int64_t key = _reader->seekFrame(frame);
        _decoder->resetForSeek(key, static_cast<int64_t>(offset) - key * ancle::kFrame);
        _pcm.clear();
        _pcmStart = offset;
        _position = offset;
        _eof = false;
        return true;
    }

    bool AncleCodec::AncleDecoder::FillLocked(AmUInt64 frames)
    {
        const AmUInt64 channels = m_format.GetNumChannels();
        ancle::AnclPacket p;
        while (!_eof && _pcm.size() / channels < frames)
        {
            if (!_reader->next(p))
            {
                _eof = true;
                break;
            }
            _decoder->decodeFrame(p.frame_index, p.data.data(), p.data.size(), _pcm, 0, p.page_ok);
        }
        return !_pcm.empty();
    }

    bool AncleCodec::AncleDecoder::Seek(AmUInt64 offset)
    {
        std::lock_guard lock(_mutex);
        if (!_initialized)
            return false;
        return SeekLocked(offset);
    }

    AmUInt64 AncleCodec::AncleDecoder::Stream(AudioBuffer* out, AmUInt64 bufferOffset, AmUInt64 seekOffset, AmUInt64 length)
    {
        std::lock_guard lock(_mutex);
        if (!_initialized || out == nullptr)
            return 0;
        if (seekOffset != _position && !SeekLocked(seekOffset))
            return 0;
        FillLocked(length);
        const AmUInt64 channels = m_format.GetNumChannels();
        const AmUInt64 n = std::min<AmUInt64>(length, _pcm.size() / channels);
        const AmUInt64 outChannels = std::min<AmUInt64>(channels, out->GetChannelCount());
        for (AmUInt64 c = 0; c < outChannels; ++c)
        {
            auto& ch = (*out)[c];
            for (AmUInt64 i = 0; i < n; ++i)
                ch[bufferOffset + i] = _pcm[i * channels + c];
        }
        _pcm.erase(_pcm.begin(), _pcm.begin() + static_cast<std::ptrdiff_t>(n * channels));
        _pcmStart += n;
        _position += n;
        return n;
    }

    AmUInt64 AncleCodec::AncleDecoder::Load(AudioBuffer* out)
    {
        return Stream(out, 0, 0, m_format.GetFramesCount());
    }

    // ------------------------------------------------------------------ encoder

    struct AncleCodec::AncleEncoder::Sink final : ancle::ByteSink
    {
        std::shared_ptr<File> file;
        bool write(const uint8_t* p, size_t n) override
        {
            return file->Write(p, n) == n;
        }
        bool seekTo(uint64_t pos) override
        {
            file->Seek(static_cast<AmInt64>(pos), eFileSeekOrigin_Start);
            return file->Position() == pos;
        }
    };

    AncleCodec::AncleEncoder::AncleEncoder(const Codec* codec)
        : Encoder(codec)
    {}

    AncleCodec::AncleEncoder::~AncleEncoder()
    {
        Close();
    }

    void AncleCodec::AncleEncoder::SetFormat(const SoundFormat& format)
    {
        if (_initialized)
        {
            amLogError("Cannot set the format of an open ANCLE encoder.");
            return;
        }
        m_format = format;
        _formatSet = true;
    }

    bool AncleCodec::AncleEncoder::Open(std::shared_ptr<File> file)
    {
        if (!_formatSet)
        {
            amLogError("The ANCLE encoder needs SetFormat() before Open().");
            return false;
        }
        const auto& s = static_cast<const AncleCodec*>(m_codec)->GetEncoderSettings();
        ancle::EncoderConfig c;
        c.sample_rate = m_format.GetSampleRate();
        c.channels = m_format.GetNumChannels();
        c.quality = s.quality;
        if (s.bitrate > 0)
        {
            c.bitrate_mode = 1;
            c.bitrate = s.bitrate;
        }
        c.layers = s.layers;
        c.entropy_mode = s.entropyMode;
        try
        {
            _encoder = std::make_unique<ancle::Encoder>(c);
        }
        catch (const std::exception& e)
        {
            amLogError("Cannot create the ANCLE encoder: %s", e.what());
            return false;
        }
        if (m_format.GetFramesCount() > 0)
            _encoder->setTotalSamples(m_format.GetFramesCount());
        _file = file;
        _sink = std::make_unique<Sink>();
        _sink->file = file;
        _writer = std::make_unique<ancle::AnclWriter>();
        _writer->open(_sink.get(), _encoder->header());
        _closing = false;
        _written = 0;
        _initialized = true;
        _worker = std::thread(&AncleEncoder::WorkerMain, this);
        return true;
    }

    void AncleCodec::AncleEncoder::WorkerMain()
    {
        ancle::EncodedPacket p;
        while (true)
        {
            std::vector<AmReal32> chunk;
            {
                std::unique_lock lock(_mutex);
                _cv.wait(lock, [&] { return !_queue.empty() || _closing; });
                if (_queue.empty() && _closing)
                    break;
                chunk = std::move(_queue.front());
                _queue.pop_front();
            }
            _encoder->push(chunk.data(), chunk.size() / m_format.GetNumChannels());
            while (_encoder->pop(p))
                _writer->write(p.data, p.frame_index, p.keyframe);
        }
        _encoder->flush();
        while (_encoder->pop(p))
            _writer->write(p.data, p.frame_index, p.keyframe);
    }

    AmUInt64 AncleCodec::AncleEncoder::Write(AudioBuffer* in, AmUInt64 offset, AmUInt64 length)
    {
        if (!_initialized || in == nullptr)
            return 0;
        const AmUInt64 channels = m_format.GetNumChannels();
        std::vector<AmReal32> chunk(length * channels);
        for (AmUInt64 c = 0; c < channels && c < in->GetChannelCount(); ++c)
        {
            const auto& ch = (*in)[c];
            for (AmUInt64 i = 0; i < length; ++i)
                chunk[i * channels + c] = ch[offset + i];
        }
        {
            std::lock_guard lock(_mutex);
            _queue.push_back(std::move(chunk));
            _written += length;
        }
        _cv.notify_one();
        return length;
    }

    bool AncleCodec::AncleEncoder::Close()
    {
        if (!_initialized)
            return true;
        {
            std::lock_guard lock(_mutex);
            _closing = true;
        }
        _cv.notify_one();
        if (_worker.joinable())
            _worker.join();
        std::string err;
        const bool ok = _writer->close(_written, &err);
        _writer.reset();
        _sink.reset();
        _encoder.reset();
        _file.reset();
        _initialized = false;
        _formatSet = false;
        m_format = SoundFormat();
        return ok;
    }

    // ------------------------------------------------------------------ codec

    AncleCodec::AncleCodec()
        : Codec("ancle")
    {}

    std::shared_ptr<Codec::Decoder> AncleCodec::CreateDecoder()
    {
        return ampoolshared(eMemoryPoolKind_Codec, AncleDecoder, this);
    }

    std::shared_ptr<Codec::Encoder> AncleCodec::CreateEncoder()
    {
        return ampoolshared(eMemoryPoolKind_Codec, AncleEncoder, this);
    }

    bool AncleCodec::CanHandleFile(std::shared_ptr<File> file) const
    {
        if (!file || !file->IsValid())
            return false;
        const AmSize pos = file->Position();
        file->Seek(0, eFileSeekOrigin_Start);
        AmUInt8 magic[4] = {};
        const bool ok = file->Read(magic, 4) == 4 && std::memcmp(magic, kMagic, 4) == 0;
        file->Seek(static_cast<AmInt64>(pos), eFileSeekOrigin_Start);
        return ok;
    }

    bool AncleCodec::RegisterCodec()
    {
        if (Codec::Find("ancle") != nullptr)
            return true;
        Codec::Register(std::make_shared<AncleCodec>());
        return Codec::Find("ancle") != nullptr;
    }

    // ------------------------------------------------------------------ plugin

    namespace
    {
        bool PluginRegister(const PluginHost*)
        {
            return AncleCodec::RegisterCodec();
        }
        bool PluginUnregister(const PluginHost*)
        {
            if (auto c = Codec::Find("ancle"))
                Codec::Unregister(c);
            return true;
        }
        const void* PluginGetInterface(const char*, AmUInt32, AmSize)
        {
            return nullptr;
        }
        const PluginDescriptor kDescriptor = {
            AM_PLUGIN_ABI_VERSION,
            sizeof(PluginDescriptor),
            "AmplitudeAncleCodec",
            "0.1.0",
            "ANCLE (Advanced Neural Compression Lossy Encoder) audio codec",
            "Blaze Industries",
            "",
            "see LICENSE",
            &PluginRegister,
            &PluginUnregister,
            &PluginGetInterface,
        };
    } // namespace
} // namespace SparkyStudios::Audio::Amplitude

#if defined(ANCLE_AMPLITUDE_STATIC_PLUGIN)
AM_DEFINE_STATIC_PLUGIN(AmplitudeAncleCodec, SparkyStudios::Audio::Amplitude::kDescriptor)
#else
AM_DEFINE_DYNAMIC_PLUGIN(AmplitudeAncleCodec, SparkyStudios::Audio::Amplitude::kDescriptor)
#endif
