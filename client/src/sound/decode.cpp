#include "sound/decode.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#define MINIMP3_IMPLEMENTATION
#include <minimp3.h>
#include <vorbis/vorbisfile.h>

namespace sampde::sound {
namespace {

constexpr size_t kAhead = 16 * 1024;     // MP3's first frame is looked for in so much
constexpr size_t kGarbage = 1024 * 1024;  // of no sound at all, then it is none

// The bytes with a look ahead.
class Input {
public:
    explicit Input(const Read& read) : read_(read) {}
    // At least so many of them are here, or all there are.
    bool have(size_t bytes) {
        if (begin_ > 64 * 1024) {
            data_.erase(data_.begin(), data_.begin() + static_cast<std::ptrdiff_t>(begin_));
            begin_ = 0;
        }
        while (!ended_ && size() < bytes) {
            const size_t old = data_.size(), room = std::max<size_t>(bytes - size(), 4096);
            data_.resize(old + room);
            const size_t n = read_(&data_[old], room);
            data_.resize(old + std::min(n, room));
            ended_ = n == 0;
        }
        return size() >= bytes;
    }
    const uint8_t* data() const { return data_.data() + begin_; }
    size_t size() const { return data_.size() - begin_; }
    bool ended() const { return ended_; }
    void skip(size_t bytes) { begin_ += std::min(bytes, size()); }
    bool pass(size_t bytes) {  // more than what is here
        while (bytes) {
            if (!size() && !have(1)) return false;
            const size_t n = std::min(bytes, size());
            skip(n);
            bytes -= n;
        }
        return true;
    }
    size_t take(uint8_t* to, size_t most) {
        if (!size()) have(1);
        const size_t n = std::min(most, size());
        memcpy(to, data(), n);
        skip(n);
        return n;
    }

private:
    const Read& read_;
    std::vector<uint8_t> data_;
    size_t begin_ = 0;
    bool ended_ = false;
};

uint32_t little(const uint8_t* p, int bytes) {
    uint32_t v = 0;
    for (int i = 0; i < bytes; ++i) v |= static_cast<uint32_t>(p[i]) << (8 * i);
    return v;
}

// Tells the sink of a new kind of sound, once.
struct Format {
    Sink& sink;
    int rate = 0, channels = 0;
    bool is(int new_rate, int new_channels) {
        if (rate == new_rate && channels == new_channels) return true;
        rate = new_rate;
        channels = new_channels;
        return sink.format(rate, channels);
    }
};

Result mp3(Input& in, Sink& sink) {
    if (in.have(10) && memcmp(in.data(), "ID3", 3) == 0) {  // the words and the picture before the sound
        const uint8_t* d = in.data();
        const size_t size = static_cast<size_t>(d[6] & 127) << 21 | static_cast<size_t>(d[7] & 127) << 14 | static_cast<size_t>(d[8] & 127) << 7 | (d[9] & 127);
        if (!in.pass(10 + size + (d[5] & 0x10 ? 10 : 0))) return Result::Unknown;
    }
    const auto decoder = std::make_unique<mp3dec_t>();
    mp3dec_init(decoder.get());
    Format format{sink};
    mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    size_t garbage = 0;
    bool heard = false;
    for (;;) {
        in.have(heard ? 4096 : kAhead);
        if (!in.size()) break;
        mp3dec_frame_info_t info;
        const int samples = mp3dec_decode_frame(decoder.get(), in.data(), static_cast<int>(std::min<size_t>(in.size(), 1 << 20)), pcm, &info);
        if (info.frame_bytes <= 0) {  // no frame in all that is here
            const size_t n = in.ended() ? in.size() : std::max<size_t>(1, in.size() / 2);
            garbage += n;
            if (in.ended() || garbage > kGarbage) break;
            in.skip(n);
            continue;
        }
        in.skip(static_cast<size_t>(info.frame_bytes));
        if (samples <= 0) {
            garbage += static_cast<size_t>(info.frame_bytes);
            if (garbage > kGarbage) break;
            continue;
        }
        garbage = 0;
        heard = true;
        if (!format.is(info.hz, info.channels) || !sink.write(pcm, static_cast<size_t>(samples))) return Result::Stopped;
    }
    return heard ? Result::Ended : Result::Unknown;
}

std::string comment(const vorbis_comment* c, const char* name) {
    const size_t length = strlen(name);
    for (int i = 0; c && i < c->comments; ++i) {
        const std::string_view line(c->user_comments[i], static_cast<size_t>(c->comment_lengths[i]));
        if (line.size() > length && line[length] == '=' &&
            std::equal(name, name + length, line.begin(), [](char a, char b) { return a == std::tolower(static_cast<unsigned char>(b)); }))
            return std::string(line.substr(length + 1));
    }
    return {};
}

Result vorbis(Input& in, Sink& sink, const Titled& titled) {
    static constexpr auto kTake = [](void* to, size_t size, size_t count, void* from) -> size_t {
        return size ? static_cast<Input*>(from)->take(static_cast<uint8_t*>(to), size * count) / size : 0;
    };
    const ov_callbacks calls = {kTake, nullptr, nullptr, nullptr};  // cannot be wound back: links of a chain come one by one
    const auto file = std::make_unique<OggVorbis_File>();
    if (ov_open_callbacks(&in, file.get(), nullptr, 0, calls) < 0) return Result::Unknown;
    struct Closed {
        OggVorbis_File* f;
        ~Closed() { ov_clear(f); }
    } closed{file.get()};
    Format format{sink};
    int link = -1, before = -1;
    int16_t pcm[4096], both[4096];
    for (;;) {
        const long n = ov_read(file.get(), reinterpret_cast<char*>(pcm), sizeof(pcm), 0, 2, 1, &link);
        if (n == OV_HOLE || n == OV_EBADLINK) continue;
        if (n <= 0) return Result::Ended;
        const vorbis_info* info = ov_info(file.get(), -1);
        if (!info || info->channels < 1 || info->rate <= 0) return Result::Unknown;
        if (link != before) {
            before = link;
            const vorbis_comment* c = ov_comment(file.get(), -1);
            const std::string artist = comment(c, "artist"), title = comment(c, "title");
            if (!title.empty()) titled(artist.empty() ? title : artist + " - " + title);
        }
        const size_t channels = static_cast<size_t>(info->channels), frames = static_cast<size_t>(n) / 2 / channels;
        const int out = channels > 2 ? 2 : static_cast<int>(channels);
        const int16_t* from = pcm;
        if (channels > 2) {  // the two in front: Vorbis has the middle one between them, but for four
            const size_t right = channels == 4 ? 1 : 2;
            for (size_t i = 0; i < frames; ++i) both[2 * i] = pcm[channels * i], both[2 * i + 1] = pcm[channels * i + right];
            from = both;
        }
        if (!format.is(static_cast<int>(info->rate), out) || !sink.write(from, frames)) return Result::Stopped;
    }
}

Result wav(Input& in, Sink& sink) {
    in.skip(12);  // RIFF size WAVE
    int kind = 0, bits = 0;
    size_t channels = 0, block = 0;
    uint32_t rate = 0;
    for (;;) {
        if (!in.have(8)) return Result::Unknown;
        const uint32_t name = little(in.data(), 4), size = little(in.data() + 4, 4);
        in.skip(8);
        if (name == 0x20746D66) {  // "fmt "
            if (size < 16 || size > 4096 || !in.have(size)) return Result::Unknown;
            const uint8_t* d = in.data();
            kind = static_cast<int>(little(d, 2));
            channels = little(d + 2, 2);
            rate = little(d + 4, 4);
            block = little(d + 12, 2);
            bits = static_cast<int>(little(d + 14, 2));
            if (kind == 0xFFFE && size >= 26) kind = static_cast<int>(little(d + 24, 2));
        } else if (name == 0x61746164) {  // "data"
            break;
        }
        if (!in.pass(size + (size & 1))) return Result::Unknown;
    }
    const size_t bytes = static_cast<size_t>(bits) / 8;
    const bool floats = kind == 3 && bits == 32;
    if (channels < 1 || channels > 8 || rate < 1000 || rate > 192000 || block != channels * bytes ||
        (!floats && (kind != 1 || (bits != 8 && bits != 16 && bits != 24 && bits != 32))))
        return Result::Unknown;
    const size_t out = std::min<size_t>(channels, 2);
    if (!sink.format(static_cast<int>(rate), static_cast<int>(out))) return Result::Stopped;
    std::vector<int16_t> pcm;
    for (;;) {
        in.have(block * 1024);
        const size_t frames = std::min<size_t>(in.size() / block, 4096);
        if (!frames) return Result::Ended;
        pcm.resize(frames * out);
        const uint8_t* d = in.data();
        for (size_t i = 0; i < frames; ++i)
            for (size_t c = 0; c < out; ++c) {
                const uint8_t* p = d + i * block + c * bytes;
                int v = 0;
                if (floats) {
                    float f;
                    memcpy(&f, p, 4);
                    v = f > 1 ? 32767 : f < -1 ? -32767 : f == f ? static_cast<int>(f * 32767) : 0;
                } else if (bits == 8) {
                    v = (static_cast<int>(*p) - 128) * 256;
                } else {
                    v = static_cast<int16_t>(little(p + bytes - 2, 2));
                }
                pcm[i * out + c] = static_cast<int16_t>(v);
            }
        in.skip(frames * block);
        if (!sink.write(pcm.data(), frames)) return Result::Stopped;
    }
}

}  // namespace

Result decode(const Read& read, Sink& sink, const Titled& titled) {
    Input in(read);
    if (!in.have(12)) return Result::Unknown;
    if (memcmp(in.data(), "OggS", 4) == 0) return vorbis(in, sink, titled);
    if (memcmp(in.data(), "RIFF", 4) == 0 && memcmp(in.data() + 8, "WAVE", 4) == 0) return wav(in, sink);
    return mp3(in, sink);
}

bool IcyFilter::whole(uint8_t* to, size_t bytes) {
    while (bytes) {
        const size_t n = from_(to, bytes);
        if (!n || n > bytes) return false;
        to += n;
        bytes -= n;
    }
    return true;
}

size_t IcyFilter::operator()(uint8_t* to, size_t most) {
    if (!left_) {
        uint8_t length = 0;
        if (!whole(&length, 1)) return 0;
        char text[255 * 16 + 1] = {};
        if (length && !whole(reinterpret_cast<uint8_t*>(text), size_t{16} * length)) return 0;
        std::string title;
        if (length && icy_title(text, title)) titled_(title);
        left_ = every_;
    }
    const size_t n = from_(to, std::min(most, left_));
    left_ -= std::min(n, left_);
    return n;
}

bool icy_title(std::string_view text, std::string& out) {
    static constexpr std::string_view kBefore = "StreamTitle='";
    const size_t at = text.find(kBefore);
    if (at == std::string_view::npos) return false;
    text.remove_prefix(at + kBefore.size());
    // Up to the end of the whole pair, not to the first quote: a title may hold one. samp.dll ends it at the first ";".
    size_t end = text.find("';");
    if (end == std::string_view::npos) end = text.rfind('\'');
    out = std::string(text.substr(0, end));
    return true;
}

bool is_playlist(std::string_view url, std::string_view content_type) {
    const auto lower = [](std::string_view text) {
        std::string s(text);
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const std::string type = lower(content_type.substr(0, content_type.find(';')));
    for (const char* known : {"audio/x-scpls", "audio/scpls", "application/pls+xml", "audio/x-mpegurl", "audio/mpegurl", "application/x-mpegurl"})
        if (type == known) return true;
    const std::string path = lower(url.substr(0, url.find_first_of("?#")));
    const auto ends = [&](std::string_view with) { return path.size() > with.size() && path.compare(path.size() - with.size(), with.size(), with) == 0; };
    return (ends(".pls") || ends(".m3u")) && type.compare(0, 6, "audio/") != 0;
}

std::string first_of_playlist(std::string_view text) {
    while (!text.empty()) {
        const size_t end = text.find_first_of("\r\n");
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\xEF' || line.front() == '\xBB' || line.front() == '\xBF')) line.remove_prefix(1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        if (line.empty() || line.front() == '#' || line.front() == '[') continue;
        const size_t equals = line.find('=');
        if (equals != std::string_view::npos && line.find("://") == std::string_view::npos &&
            line.substr(0, equals).find_first_of("/?") == std::string_view::npos) {
            if (line.size() <= 4 || (line[0] != 'F' && line[0] != 'f') || equals >= 8) continue;
            line.remove_prefix(equals + 1);
        }
        if (!line.empty()) return std::string(line);
    }
    return {};
}

}  // namespace sampde::sound
