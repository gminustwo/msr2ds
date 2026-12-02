// Music mods (music.h): a player's track decoded (externals/audio-decoders), made stereo, looped, encoded as DSP-ADPCM
// and written as a BCWAV laid out as the game's own are (sounds/streams/music: version 2.1, an INFO block with each
// channel's coefficients and its start and loop contexts, then the DATA block, each channel's frames 0x20-aligned).
#include "music.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>
#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

namespace fs = std::filesystem;

namespace MsrMusic {
namespace {

using u8 = std::uint8_t;
using s16 = std::int16_t;
using u32 = std::uint32_t;

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

fs::path P(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

bool ReadFile(const std::string& path, std::vector<u8>& out) {
    std::ifstream f(P(path), std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    if (size <= 0 || size > (1ll << 30)) return false;
    out.resize(static_cast<std::size_t>(size));
    f.seekg(0);
    return static_cast<bool>(f.read(reinterpret_cast<char*>(out.data()), size));
}

// The track as decoded: both channels, its rate, a loop of its own (-1: none)
struct Pcm {
    std::vector<s16> l, r;
    unsigned rate = 0;
    long long loop_start = -1, loop_end = -1, loop_length = -1;
    std::string loop_from;
};

void Append(Pcm& p, const s16* s, std::size_t frames, unsigned channels) {
    for (std::size_t i = 0; i < frames; ++i) {
        p.l.push_back(s[i * channels]);
        p.r.push_back(channels > 1 ? s[i * channels + 1] : s[i * channels]);   // (mono: both; more than two: the first two)
    }
}

// A Vorbis comment ("LOOPSTART=123"): the loop tags music mods use, in samples
void Tag(const char* comment, std::size_t length, Pcm& p) {
    const std::string c(comment, length);
    const auto eq = c.find('=');
    if (eq == std::string::npos) return;
    const std::string key = Lower(c.substr(0, eq));
    const long long value = std::atoll(c.c_str() + eq + 1);
    if (key == "loopstart") p.loop_start = value;
    else if (key == "looplength") p.loop_length = value;
    else if (key == "loopend") p.loop_end = value;
    else return;
    p.loop_from = "its loop tags";
}

bool DecodeWav(const std::vector<u8>& d, Pcm& p) {
    drwav w;
    if (!drwav_init_memory_with_metadata(&w, d.data(), d.size(), 0, nullptr)) return false;
    const unsigned ch = w.channels;
    std::vector<s16> buf(static_cast<std::size_t>(w.totalPCMFrameCount) * ch);
    const std::size_t got = static_cast<std::size_t>(drwav_read_pcm_frames_s16(&w, w.totalPCMFrameCount, buf.data()));
    for (drwav_uint32 i = 0; i < w.metadataCount; ++i) {
        if (w.pMetadata[i].type != drwav_metadata_type_smpl || !w.pMetadata[i].data.smpl.sampleLoopCount) continue;
        p.loop_start = w.pMetadata[i].data.smpl.pLoops[0].firstSampleOffset;
        p.loop_end = static_cast<long long>(w.pMetadata[i].data.smpl.pLoops[0].lastSampleOffset) + 1;   // (inclusive there)
        p.loop_from = "its smpl loop";
        break;
    }
    p.rate = w.sampleRate;
    drwav_uninit(&w);
    if (!ch) return false;
    Append(p, buf.data(), got, ch);
    return true;
}

bool DecodeOgg(const std::vector<u8>& d, Pcm& p) {
    int error = 0;
    stb_vorbis* v = stb_vorbis_open_memory(d.data(), static_cast<int>(d.size()), &error, nullptr);
    if (!v) return false;
    const stb_vorbis_info info = stb_vorbis_get_info(v);
    const stb_vorbis_comment comments = stb_vorbis_get_comment(v);
    for (int i = 0; i < comments.comment_list_length; ++i) Tag(comments.comment_list[i], std::strlen(comments.comment_list[i]), p);
    const unsigned ch = static_cast<unsigned>(info.channels);
    std::vector<s16> buf(4096 * std::max(1u, ch));
    for (int n; ch && (n = stb_vorbis_get_samples_short_interleaved(v, static_cast<int>(ch), buf.data(), static_cast<int>(buf.size()))) > 0;)
        Append(p, buf.data(), static_cast<std::size_t>(n), ch);
    p.rate = info.sample_rate;
    stb_vorbis_close(v);
    return ch != 0;
}

bool DecodeMp3(const std::vector<u8>& d, Pcm& p) {
    drmp3 m;
    if (!drmp3_init_memory(&m, d.data(), d.size(), nullptr)) return false;
    const unsigned ch = m.channels;
    std::vector<s16> buf(4096 * std::max(1u, ch));
    for (drmp3_uint64 n; ch && (n = drmp3_read_pcm_frames_s16(&m, 4096, buf.data())) > 0;) Append(p, buf.data(), static_cast<std::size_t>(n), ch);
    p.rate = m.sampleRate;
    drmp3_uninit(&m);
    return ch != 0;
}

void FlacMeta(void* user, drflac_metadata* m) {
    if (m->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;
    drflac_vorbis_comment_iterator it;
    drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount, m->data.vorbis_comment.pComments);
    drflac_uint32 length;
    for (const char* c; (c = drflac_next_vorbis_comment(&it, &length)) != nullptr;) Tag(c, length, *static_cast<Pcm*>(user));
}

bool DecodeFlac(const std::vector<u8>& d, Pcm& p) {
    drflac* f = drflac_open_memory_with_metadata(d.data(), d.size(), FlacMeta, &p, nullptr);
    if (!f) return false;
    const unsigned ch = f->channels;
    std::vector<s16> buf(4096 * std::max(1u, ch));
    for (drflac_uint64 n; ch && (n = drflac_read_pcm_frames_s16(f, 4096, buf.data())) > 0;) Append(p, buf.data(), static_cast<std::size_t>(n), ch);
    p.rate = f->sampleRate;
    drflac_close(f);
    return ch != 0;
}

// Above 48 kHz: down to 48 kHz (linear), loop points with it
void Resample(Pcm& p, unsigned rate) {
    const double step = static_cast<double>(p.rate) / rate;
    const std::size_t n = static_cast<std::size_t>(p.l.size() / step);
    std::vector<s16> l(n), r(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double x = i * step;
        const std::size_t a = static_cast<std::size_t>(x), b = std::min(a + 1, p.l.size() - 1);
        const double t = x - static_cast<double>(a);
        l[i] = static_cast<s16>(std::lround(p.l[a] + (p.l[b] - p.l[a]) * t));
        r[i] = static_cast<s16>(std::lround(p.r[a] + (p.r[b] - p.r[a]) * t));
    }
    for (long long* v : {&p.loop_start, &p.loop_end, &p.loop_length})
        if (*v >= 0) *v = static_cast<long long>(std::llround(*v / step));
    p.l.swap(l);
    p.r.swap(r);
    p.rate = rate;
}

// ---- DSP-ADPCM (the decoder's arithmetic: native/runtime/dsp.c fetch) ----
int Clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

// 8 predictors (pairs of coefficients, x2048) fitted to the channel: each 14-sample frame's best 2nd-order predictor
// (least squares), clustered into 8 (k-means, louder frames weighing more); the encoder then picks the best for each
// frame. A quiet or short channel keeps a spread of predictors of its own.
void Coefficients(const std::vector<s16>& s, s16 coef[16]) {
    static const double Spread[8][2] = {{0, 0}, {0.5, 0}, {1, 0}, {1.5, -0.6}, {1.75, -0.8}, {1.9, -0.93}, {1.2, -0.3}, {-0.5, 0}};
    std::vector<std::array<double, 2>> v;
    std::vector<double> w;
    for (std::size_t f = 0; f + 14 <= s.size(); f += 14) {
        double r11 = 0, r22 = 0, r12 = 0, r1 = 0, r2 = 0, e = 0;
        for (std::size_t n = f; n < f + 14; ++n) {
            const double x = s[n], x1 = n >= 1 ? s[n - 1] : 0, x2 = n >= 2 ? s[n - 2] : 0;
            r11 += x1 * x1; r22 += x2 * x2; r12 += x1 * x2; r1 += x * x1; r2 += x * x2; e += x * x;
        }
        const double det = r11 * r22 - r12 * r12;
        if (e < 14 * 64.0 || det <= 1e-9 * (r11 * r22 + 1)) continue;
        const double a1 = std::clamp((r1 * r22 - r2 * r12) / det, -1.99, 1.99), a2 = std::clamp((r2 * r11 - r1 * r12) / det, -0.99, 0.99);
        v.push_back({a1, a2});
        w.push_back(std::log1p(e / 14));
    }
    std::array<std::array<double, 2>, 8> c;
    for (int k = 0; k < 8; ++k) c[k] = {Spread[k][0], Spread[k][1]};
    if (v.size() >= 64) {
        std::vector<int> of(v.size());
        for (int iteration = 0; iteration < 24; ++iteration) {
            std::array<std::array<double, 3>, 8> sum{};
            for (std::size_t i = 0; i < v.size(); ++i) {
                int best = 0;
                double bd = std::numeric_limits<double>::max();
                for (int k = 0; k < 8; ++k) {
                    const double d0 = v[i][0] - c[k][0], d1 = v[i][1] - c[k][1], d = d0 * d0 + d1 * d1;
                    if (d < bd) { bd = d; best = k; }
                }
                of[i] = best;
                sum[best][0] += v[i][0] * w[i]; sum[best][1] += v[i][1] * w[i]; sum[best][2] += w[i];
            }
            for (int k = 0; k < 8; ++k)
                if (sum[k][2] > 0) c[k] = {sum[k][0] / sum[k][2], sum[k][1] / sum[k][2]};
        }
    }
    for (int k = 0; k < 8; ++k)
        for (int j = 0; j < 2; ++j) coef[2 * k + j] = static_cast<s16>(std::clamp<long>(std::lround(c[k][j] * 2048), -32768, 32767));
}

// One frame (14 samples, zeros past the end) from the decoder's history: the predictor and scale that come closest, as
// the decoder will play them; the history moves on
void EncodeFrame(const s16 in[14], const s16 coef[16], int& yn1, int& yn2, u8 out[8]) {
    double best = std::numeric_limits<double>::max();
    int bp = 0, bs = 0, by1 = 0, by2 = 0;
    int bn[14] = {};
    for (int p = 0; p < 8; ++p) {
        const int c1 = coef[2 * p], c2 = coef[2 * p + 1];
        int widest = 0;   // the residual with the input as history: where the scale starts
        for (int k = 0, h1 = yn1, h2 = yn2; k < 14; ++k) {
            widest = std::max(widest, std::abs(in[k] - ((c1 * h1 + c2 * h2 + 1024) >> 11)));
            h2 = h1; h1 = in[k];
        }
        int start = 0;
        while (start < 12 && widest > (7 << start)) ++start;
        for (int sc = std::max(0, start - 1); sc <= std::min(12, start + 1); ++sc) {
            int h1 = yn1, h2 = yn2, n[14];
            double err = 0;
            for (int k = 0; k < 14 && err < best; ++k) {
                const int pred = c1 * h1 + c2 * h2;
                const long q = std::lround((static_cast<double>(in[k]) * 2048 - pred) / (2048.0 * (1 << sc)));
                n[k] = static_cast<int>(std::clamp<long>(q, -8, 7));
                const int v = Clamp16(((((1 << sc) * n[k]) << 11) + 0x400 + pred) >> 11);
                err += static_cast<double>(in[k] - v) * (in[k] - v);
                h2 = h1; h1 = v;
            }
            if (err < best) { best = err; bp = p; bs = sc; by1 = h1; by2 = h2; std::memcpy(bn, n, sizeof bn); }
        }
    }
    out[0] = static_cast<u8>(bp << 4 | bs);
    for (int k = 0; k < 7; ++k) out[1 + k] = static_cast<u8>((bn[2 * k] & 15) << 4 | (bn[2 * k + 1] & 15));
    yn1 = by1; yn2 = by2;
}

struct Channel {
    std::vector<u8> frames;
    s16 coef[16] = {};
    u8 ps = 0, loop_ps = 0;
    s16 loop_yn1 = 0, loop_yn2 = 0;
};

void Encode(const std::vector<s16>& s, std::size_t loop_start, Channel& c) {
    Coefficients(s, c.coef);
    const std::size_t frames = (s.size() + 13) / 14;
    c.frames.assign(frames * 8, 0);
    int yn1 = 0, yn2 = 0;
    for (std::size_t f = 0; f < frames; ++f) {
        if (f * 14 == loop_start) { c.loop_yn1 = static_cast<s16>(yn1); c.loop_yn2 = static_cast<s16>(yn2); }
        s16 in[14] = {};
        for (std::size_t k = 0; k < 14 && f * 14 + k < s.size(); ++k) in[k] = s[f * 14 + k];
        EncodeFrame(in, c.coef, yn1, yn2, &c.frames[f * 8]);
        if (f == 0) c.ps = c.frames[0];
        if (f * 14 == loop_start) c.loop_ps = c.frames[f * 8];
    }
}

void Put16(std::vector<u8>& b, std::size_t at, unsigned v) { b[at] = static_cast<u8>(v); b[at + 1] = static_cast<u8>(v >> 8); }
void Put32(std::vector<u8>& b, std::size_t at, u32 v) { for (int i = 0; i < 4; ++i) b[at + i] = static_cast<u8>(v >> (8 * i)); }
std::size_t Align(std::size_t v, std::size_t a) { return (v + a - 1) / a * a; }

bool WriteCwav(const std::string& path, const Channel ch[2], unsigned rate, bool loop, u32 loop_start, u32 samples) {
    // INFO: its header, the encoding, the loop and rate, the channels' reference table at +0x1C, their channel infos
    // (+0x30, +0x44: the samples and the ADPCM info), their ADPCM infos (+0x58, +0x86), to 0x20 bytes
    std::vector<u8> info(0xC0, 0);
    std::memcpy(info.data(), "INFO", 4);
    Put32(info, 4, 0xC0);
    info[8] = 2;   // DSP-ADPCM
    info[9] = loop ? 1 : 0;
    Put32(info, 0x0C, rate);
    Put32(info, 0x10, loop ? loop_start : 0);
    Put32(info, 0x14, samples);
    Put32(info, 0x1C, 2);
    const std::size_t bytes = Align(ch[0].frames.size(), 0x20);
    const u32 sample_offset[2] = {0x18, static_cast<u32>(0x18 + bytes)};   // from the DATA block's data (+8), 0x20-aligned in the file
    for (int c = 0; c < 2; ++c) {
        Put16(info, 0x20 + 8 * c, 0x7100);
        Put32(info, 0x24 + 8 * c, static_cast<u32>(0x14 + 0x14 * c));
        const std::size_t ci = 0x30 + 0x14 * static_cast<std::size_t>(c), ai = 0x58 + 0x2E * static_cast<std::size_t>(c);
        Put16(info, ci, 0x1F00);
        Put32(info, ci + 4, sample_offset[c]);
        Put16(info, ci + 8, 0x0300);
        Put32(info, ci + 12, static_cast<u32>(ai - ci));
        for (int k = 0; k < 16; ++k) Put16(info, ai + 2 * k, static_cast<unsigned>(static_cast<std::uint16_t>(ch[c].coef[k])));
        Put16(info, ai + 32, ch[c].ps);
        Put16(info, ai + 38, ch[c].loop_ps);
        Put16(info, ai + 40, static_cast<std::uint16_t>(ch[c].loop_yn1));
        Put16(info, ai + 42, static_cast<std::uint16_t>(ch[c].loop_yn2));
    }
    std::vector<u8> data(Align(8 + 0x18 + 2 * bytes, 0x20), 0);
    std::memcpy(data.data(), "DATA", 4);
    Put32(data, 4, static_cast<u32>(data.size()));
    for (int c = 0; c < 2; ++c) std::memcpy(&data[8 + sample_offset[c]], ch[c].frames.data(), ch[c].frames.size());
    std::vector<u8> header(0x40, 0);
    std::memcpy(header.data(), "CWAV", 4);
    Put16(header, 4, 0xFEFF);
    Put16(header, 6, 0x40);
    Put32(header, 8, 0x02010000);
    Put32(header, 0x0C, static_cast<u32>(header.size() + info.size() + data.size()));
    Put16(header, 0x10, 2);
    Put16(header, 0x14, 0x7000);
    Put32(header, 0x18, 0x40);
    Put32(header, 0x1C, static_cast<u32>(info.size()));
    Put16(header, 0x20, 0x7001);
    Put32(header, 0x24, static_cast<u32>(0x40 + info.size()));
    Put32(header, 0x28, static_cast<u32>(data.size()));
    const fs::path temporary = P(path + ".part");
    {
        std::ofstream f(temporary, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
        f.write(reinterpret_cast<const char*>(info.data()), static_cast<std::streamsize>(info.size()));
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!f) return false;
    }
    std::error_code e;
    fs::rename(temporary, P(path), e);   // (whole or not at all: a start ended midway leaves no half track)
    return !e;
}

} // namespace

bool IsTrack(const std::string& name) {
    const auto dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string ext = Lower(name.substr(dot));
    return ext == ".ogg" || ext == ".wav" || ext == ".mp3" || ext == ".flac";
}

Result Convert(const std::string& source, bool loops, const std::string& out) {
    Result r;
    std::vector<u8> file;
    if (!ReadFile(source, file)) { r.note = "could not be read"; return r; }
    const std::string ext = Lower(source.substr(source.rfind('.')));
    Pcm p;
    const bool decoded = ext == ".ogg" ? DecodeOgg(file, p) : ext == ".wav" ? DecodeWav(file, p) : ext == ".mp3" ? DecodeMp3(file, p)
                                                                                                 : DecodeFlac(file, p);
    file.clear();
    if (!decoded || p.l.empty()) { r.note = "is not a " + ext.substr(1) + " file this can read"; return r; }
    if (p.rate < 8000) { r.note = "has a sample rate below 8000 Hz"; return r; }
    if (p.rate > 48000) Resample(p, 48000);
    if (p.l.size() > static_cast<std::size_t>(p.rate) * 60 * 30) { r.note = "is longer than 30 minutes"; return r; }
    const long long total = static_cast<long long>(p.l.size());
    // the loop: its own, else the whole track where the game's track loops. Its start goes back to a frame's start (up
    // to 13 samples, its end with it: the loop keeps its length), as the game starts a loop at a frame
    long long start = -1, end = total;
    std::string from = p.loop_from;
    if (p.loop_start >= 0) {
        start = std::min(p.loop_start, total);
        end = p.loop_end > 0 ? p.loop_end : p.loop_length > 0 ? start + p.loop_length : total;
        end = std::min(end, total);
        if (end - start < 14 * 8) { start = -1; end = total; from.clear(); }
    }
    if (start < 0 && loops) { start = 0; from = "the whole track"; }
    if (start >= 0) {
        const long long back = start % 14;
        start -= back;
        end -= back;
        p.l.resize(static_cast<std::size_t>(end));
        p.r.resize(static_cast<std::size_t>(end));
    }
    Channel ch[2];
    Encode(p.l, start >= 0 ? static_cast<std::size_t>(start) : std::numeric_limits<std::size_t>::max(), ch[0]);
    Encode(p.r, start >= 0 ? static_cast<std::size_t>(start) : std::numeric_limits<std::size_t>::max(), ch[1]);
    const u32 samples = static_cast<u32>(p.l.size());
    if (!WriteCwav(out, ch, p.rate, start >= 0, start >= 0 ? static_cast<u32>(start) : 0, samples)) { r.note = "could not be written"; return r; }
    char note[160];
    if (start >= 0)
        std::snprintf(note, sizeof note, "%u Hz, %.1f s, looping %.1f-%.1f s (%s)", p.rate, static_cast<double>(samples) / p.rate,
                      static_cast<double>(start) / p.rate, static_cast<double>(samples) / p.rate, from.c_str());
    else
        std::snprintf(note, sizeof note, "%u Hz, %.1f s, not looping (as the game's track)", p.rate, static_cast<double>(samples) / p.rate);
    r.ok = true;
    r.note = note;
    return r;
}

} // namespace MsrMusic
