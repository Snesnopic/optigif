// self-contained tests: they build their own gifs in memory, so nothing here depends
// on a corpus, on gifsicle or on any file lying around.

#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "optigif/optigif.hpp"
#include "optigif/gif_encoder.hpp"
#include "optigif/gif_lzw.hpp"
#include "optigif/gif_lzw_beam.hpp"
#include "optigif/gif_lzw_search.hpp"
#include "optigif/gif_optimizer.hpp"
#include "optigif/gif_reader.hpp"
#include "optigif/gif_writer.hpp"

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("  FAIL %s\n", what.c_str());
    }
}

using namespace optigif;

Colormap gray_map(std::size_t n) {
    Colormap map;
    for (std::size_t i = 0; i < n; ++i) {
        const auto v = static_cast<uint8_t>(i * 255 / (n ? n : 1));
        map.colors.push_back({v, static_cast<uint8_t>(255 - v), static_cast<uint8_t>(i)});
    }
    return map;
}

Frame make_frame(uint16_t w, uint16_t h, std::function<uint8_t(uint16_t, uint16_t)> shade) {
    Frame f;
    f.width = w;
    f.height = h;
    f.pixels.resize(static_cast<std::size_t>(w) * h);
    for (uint16_t y = 0; y < h; ++y)
        for (uint16_t x = 0; x < w; ++x) f.pixels[static_cast<std::size_t>(y) * w + x] = shade(x, y);
    f.pixels_complete = true;
    return f;
}

Stream make_stream(std::vector<Frame> frames, std::size_t colors = 16) {
    Stream s;
    s.screen_width = frames.empty() ? 0 : frames.front().width;
    s.screen_height = frames.empty() ? 0 : frames.front().height;
    s.global = gray_map(colors);
    s.frames = std::move(frames);
    return s;
}

// ----- lzw -----

void test_lzw_round_trip() {
    std::mt19937 rng(1234);
    const std::vector<std::string> kinds{"flat", "stripes", "noise", "runs", "gradient"};
    for (std::size_t kind = 0; kind < kinds.size(); ++kind) {
        for (unsigned bits : {2u, 4u, 8u}) {
            const unsigned colors = 1u << bits;
            const uint16_t w = 61, h = 47;
            auto frame = make_frame(w, h, [&](uint16_t x, uint16_t y) -> uint8_t {
                switch (kind) {
                    case 0: return 0;
                    case 1: return static_cast<uint8_t>((x / 3) % colors);
                    case 2: return static_cast<uint8_t>(rng() % colors);
                    case 3: return static_cast<uint8_t>((static_cast<unsigned>(x + y) / 17u) % colors);
                    default: return static_cast<uint8_t>((x * y) % colors);
                }
            });
            for (bool interlaced : {false, true}) {
                const auto encoded =
                    encode_lzw(frame.pixels, w, h, interlaced, colors);
                std::vector<Diagnostic> diags;
                const auto decoded = decode_lzw(encoded.lzw, encoded.min_code_size, w, h,
                                                interlaced, diags);
                const std::string label = kinds[kind] + "/" + std::to_string(bits) + "bit" +
                                          (interlaced ? "/interlaced" : "");
                check(decoded.complete, "decode completes: " + label);
                check(decoded.pixels == frame.pixels, "round trip pixels: " + label);
                check(diags.empty(), "no diagnostics: " + label);
            }
        }
    }
}

void test_search_matches_and_never_loses() {
    std::mt19937 rng(99);
    for (int trial = 0; trial < 6; ++trial) {
        const uint16_t w = 200, h = 120;
        auto frame = make_frame(w, h, [&](uint16_t x, uint16_t y) -> uint8_t {
            if (trial % 2 == 0) return static_cast<uint8_t>(((x / (trial + 1)) ^ y) % 16);
            return static_cast<uint8_t>(rng() % 16);
        });
        const auto greedy = encode_lzw(frame.pixels, w, h, false, 16);
        SearchOptions so;
        so.alignment = 32;
        const auto found = encode_lzw_search(frame.pixels, w, h, false, 16, {}, so);
        check(found.searched, "search ran");
        std::vector<Diagnostic> diags;
        const auto decoded =
            decode_lzw(found.encoded.lzw, found.encoded.min_code_size, w, h, false, diags);
        check(decoded.pixels == frame.pixels, "search output decodes to the same pixels");
        check(decoded.complete && diags.empty(), "search output is a clean stream");
        check(found.encoded.lzw.size() <= greedy.lzw.size() + 8,
              "search is not meaningfully worse than greedy");

        // the same answer regardless of how the work was split
        SearchOptions parallel = so;
        parallel.threads = 4;
        const auto threaded = encode_lzw_search(frame.pixels, w, h, false, 16, {}, parallel);
        check(threaded.encoded.lzw == found.encoded.lzw, "threads do not change the output");
    }
}

// the lookahead is a heuristic, so the only things it must guarantee are that its
// output decodes to the same pixels and that it is never kept when it is bigger
void test_lookahead_never_loses() {
    std::mt19937 rng(4242);
    for (int trial = 0; trial < 8; ++trial) {
        const uint16_t w = 97, h = 61;
        auto frame = make_frame(w, h, [&](uint16_t x, uint16_t y) -> uint8_t {
            switch (trial % 4) {
                case 0: return static_cast<uint8_t>((x / 5 + y / 3) % 8);
                case 1: return static_cast<uint8_t>(rng() % 8);
                case 2: return static_cast<uint8_t>(((x ^ y) & 1) ? 0 : (x % 8));
                default: return 3;
            }
        });
        const auto greedy = encode_lzw(frame.pixels, w, h, false, 8);
        EncodeOptions options;
        options.lookahead = 4;
        options.lookahead_probe = 4;
        const auto smart = encode_lzw(frame.pixels, w, h, false, 8, options);

        check(smart.lzw.size() <= greedy.lzw.size(), "lookahead is never kept when bigger");
        std::vector<Diagnostic> diagnostics;
        const auto back = decode_lzw(smart.lzw, smart.min_code_size, w, h, false, diagnostics);
        check(back.pixels == frame.pixels, "lookahead output decodes to the same pixels");
        check(back.complete && diagnostics.empty(), "lookahead output is a clean stream");
    }
}

// the beam is allowed to be slow and to find nothing, but never to lose and never to
// write something that does not decode back
void test_beam_is_monotone_and_lossless() {
    std::mt19937 rng(31337);
    for (int trial = 0; trial < 4; ++trial) {
        const uint16_t w = 48, h = 32;
        auto frame = make_frame(w, h, [&](uint16_t x, uint16_t y) -> uint8_t {
            if (trial == 0) return static_cast<uint8_t>((x / 4 + y / 4) % 4);
            if (trial == 1) return static_cast<uint8_t>(rng() % 4);
            if (trial == 2) return static_cast<uint8_t>(((x + y) % 9) ? 1 : 2);
            return 0;
        });
        const auto greedy = encode_lzw(frame.pixels, w, h, false, 4);
        std::size_t previous = greedy.lzw.size();
        for (const std::size_t width : {std::size_t{1}, std::size_t{4}, std::size_t{16}}) {
            BeamOptions beam;
            beam.width = width;
            const auto found = encode_lzw_beam(frame.pixels, w, h, false, 4, {}, beam);
            check(found.searched, "the beam ran");
            check(found.encoded.lzw.size() <= greedy.lzw.size(), "the beam never loses to greedy");
            check(found.encoded.lzw.size() <= previous, "more effort never gives a larger result");
            previous = found.encoded.lzw.size();
            std::vector<Diagnostic> diagnostics;
            const auto back = decode_lzw(found.encoded.lzw, found.encoded.min_code_size, w, h,
                                         false, diagnostics);
            check(back.pixels == frame.pixels && back.complete, "the beam output decodes back");
        }
    }
    // a frame past the budget is refused rather than attempted
    auto big = make_frame(400, 400, [](uint16_t x, uint16_t) { return static_cast<uint8_t>(x % 4); });
    BeamOptions small_budget;
    small_budget.max_pixels = 1000;
    const auto refused = encode_lzw_beam(big.pixels, 400, 400, false, 4, {}, small_budget);
    check(!refused.searched, "an oversized frame is refused, not attempted");
}

// ----- container -----

// replays the decoder's code width rule over a stream: true when the end code sits at
// exactly that width and nothing trails it. `widened` reports a width bump right before it
bool end_code_fits(uint8_t min_code_size, const std::vector<uint8_t>& lzw, bool& widened) {
    const unsigned clear = 1u << min_code_size;
    const unsigned eoi = clear + 1;
    unsigned width = min_code_size + 1u;
    unsigned next_code = clear + 2;
    bool previous = false;
    std::size_t pos = 0;
    const std::size_t total = lzw.size() * 8;
    widened = false;
    while (true) {
        if (pos + width > total) return false;
        unsigned code = 0;
        for (unsigned k = 0; k < width; ++k)
            code |= static_cast<unsigned>((lzw[(pos + k) >> 3] >> ((pos + k) & 7)) & 1) << k;
        pos += width;
        if (code == eoi) break;
        widened = false;
        if (code == clear) {
            width = min_code_size + 1u;
            next_code = clear + 2;
            previous = false;
            continue;
        }
        if (previous && next_code < 4096) {
            ++next_code;
            if (next_code == (1u << width) && width < 12) {
                ++width;
                widened = true;
            }
        }
        previous = true;
    }
    return (pos + 7) / 8 == lzw.size();
}

void test_end_code_width_matches_the_decoder() {
    // gifsicle 1.97 fixed an encoder that wrote the end code one bit too narrow when the
    // decoder's last entry crossed a width boundary; none of the emitters here may do that
    std::mt19937 rng(97);
    int streams = 0, wrong = 0, at_boundary = 0;
    auto verify = [&](const EncodeResult& e) {
        if (e.lzw.empty()) return;
        ++streams;
        bool widened = false;
        if (!end_code_fits(e.min_code_size, e.lzw, widened)) ++wrong;
        if (widened) ++at_boundary;
    };
    EncodeOptions look;
    look.lookahead = 4;
    SearchOptions fine;
    fine.alignment = 2;
    BeamOptions beam;
    beam.width = 16;
    static constexpr uint16_t heights[] = {1, 2, 3, 5, 8};
    for (const unsigned colors : {3u, 5u, 12u})
        for (const uint16_t h : heights)
            for (uint16_t w = 1; w <= 64; ++w) {
                std::vector<uint8_t> px(static_cast<std::size_t>(w) * h);
                for (auto& p : px) p = static_cast<uint8_t>(rng() % colors);
                verify(encode_lzw(px, w, h, false, colors));
                verify(encode_lzw(px, w, h, false, colors, look));
                verify(encode_lzw_search(px, w, h, false, colors, {}, fine).encoded);
                verify(encode_lzw_beam(px, w, h, false, colors, {}, beam).encoded);
            }
    check(wrong == 0, "end code at the decoder's width in " + std::to_string(streams - wrong) +
                          " of " + std::to_string(streams) + " streams");
    check(at_boundary > 0, "the width boundary right before the end code was exercised");
}

void test_reader_keeps_its_footing_on_an_empty_application_block() {
    // "21 ff 00" stops an application extension before its identifier. the extension
    // grammar reads the zero as the terminator; gifsicle 1.97 does not and loses frames
    std::vector<Frame> frames;
    for (int i = 0; i < 3; ++i) {
        auto f = make_frame(20, 10, [i](uint16_t x, uint16_t y) {
            return static_cast<uint8_t>((x + y + i) % 8);
        });
        f.delay = 5;
        f.has_gce = true;
        frames.push_back(std::move(f));
    }
    Stream s = make_stream(frames, 8);
    Extension loop;
    loop.label = 0xFF;
    loop.blocks.push_back({'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0'});
    loop.blocks.push_back({0x01, 0x00, 0x00});
    s.frames[0].extensions.push_back(loop);
    for (auto& f : s.frames) encode_frame(f, effective_palette_size(f, s));
    auto bytes = write_gif(s);
    const std::size_t table = (bytes[10] & 0x80) ? 3u * (2u << (bytes[10] & 7)) : 0u;
    const std::vector<uint8_t> empty_app = {0x21, 0xFF, 0x00};
    bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(13 + table), empty_app.begin(),
                 empty_app.end());

    auto read = read_gif(bytes);
    check(read.ok, "a stream with an empty application block reads");
    check(read.stream.frames.size() == 3, "no frame is lost after the empty block");
    check(read.stream.loopcount == 0, "the loop block after it is still found");
    if (read.stream.frames.size() == 3)
        for (std::size_t i = 0; i < 3; ++i)
            check(read.stream.frames[i].pixels == s.frames[i].pixels, "pixels survive");
    check(write_gif(read.stream) == bytes, "the empty block round trips byte for byte");
}

void test_beam_bytes_do_not_depend_on_the_standard_library() {
    // the beam breaks ties between equally cheap states itself; left to partial_sort,
    // libc++ and libstdc++ chose differently and -x gave different bytes on 10 of these
    // 12 frames. the hash is fixed on purpose: a deliberate change to the beam updates it
    unsigned long long hash = 1469598103934665603ull;
    for (unsigned seed = 1; seed <= 12; ++seed) {
        std::mt19937 rng(seed);
        const uint16_t w = 48, h = 24;
        std::vector<uint8_t> px(static_cast<std::size_t>(w) * h);
        for (std::size_t i = 0; i < px.size(); ++i)
            px[i] = (i > 0 && rng() % 3) ? px[i - 1] : static_cast<uint8_t>(rng() % 4);
        BeamOptions beam;
        beam.width = 64;
        for (const uint8_t b : encode_lzw_beam(px, w, h, false, 4, {}, beam).encoded.lzw)
            hash = (hash ^ b) * 1099511628211ull;
    }
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", hash);
    check(hash == 0x834be8c69b0ca563ull, std::string("beam output hash is the reference one, got ") + hex);
}

void test_beam_runs_on_a_worker_thread() {
    // the beam keeps its parse as a chain of steps, one per token. released the default
    // way that unwound one stack frame per token and overflowed the 512 KB stack macOS
    // gives a secondary thread, where a caller's own pool runs the frames
    std::mt19937 rng(3);
    std::vector<uint8_t> px(256u * 256u);
    for (auto& p : px) p = static_cast<uint8_t>(rng());
    BeamOptions beam;
    beam.width = 1;
    std::size_t bytes = 0;
    std::thread worker([&] { bytes = encode_lzw_beam(px, 256, 256, false, 256, {}, beam).encoded.lzw.size(); });
    worker.join();
    check(bytes > 0, "the beam finishes on a worker thread");
}

void test_container_round_trip() {
    auto a = make_frame(40, 30, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((x + y) % 16); });
    a.delay = 7;
    a.has_gce = true;
    a.disposal = Disposal::Background;
    auto b = make_frame(40, 30, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((x * y) % 16); });
    b.transparent = 3;
    b.has_gce = true;
    b.local = gray_map(4);

    Stream s = make_stream({a, b});
    s.loopcount = 5;
    Extension comment;
    comment.label = 0xFE;
    comment.blocks.push_back({'h', 'e', 'l', 'l', 'o'});
    s.frames[0].extensions.push_back(comment);

    for (auto& f : s.frames)
        encode_frame(f, effective_palette_size(f, s));

    const auto bytes = write_gif(s);
    auto read = read_gif(bytes);
    check(read.ok, "written stream reads back");
    check(read.diagnostics.empty(), "no diagnostics on our own output");
    check(read.stream.frames.size() == 2, "frame count survives");
    check(read.stream.screen_width == 40 && read.stream.screen_height == 30, "screen survives");
    if (read.stream.frames.size() == 2) {
        check(read.stream.frames[0].delay == 7, "delay survives");
        check(read.stream.frames[0].disposal == Disposal::Background, "disposal survives");
        check(read.stream.frames[1].transparent == 3, "transparent index survives");
        check(read.stream.frames[1].local && read.stream.frames[1].local->size() == 4,
              "local colormap survives");
        check(read.stream.frames[0].pixels == s.frames[0].pixels, "frame 0 pixels survive");
        check(read.stream.frames[1].pixels == s.frames[1].pixels, "frame 1 pixels survive");
        check(!read.stream.frames[0].extensions.empty() &&
                  read.stream.frames[0].extensions.front().label == 0xFE,
              "comment extension survives");
    }

    // writing what we just read must reproduce the bytes exactly
    const auto again = write_gif(read.stream);
    check(again == bytes, "read then write is a no-op");
}

void test_reader_survives_damage() {
    auto f = make_frame(32, 32, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((x ^ y) % 16); });
    Stream s = make_stream({f});
    encode_frame(s.frames[0], 16);
    const auto bytes = write_gif(s);

    for (std::size_t cut = 1; cut < bytes.size(); ++cut) {
        std::vector<uint8_t> truncated(bytes.begin(), bytes.begin() + static_cast<long>(cut));
        auto read = read_gif(truncated);  // must not throw, crash or hang
        check(read.stream.frames.size() <= 1, "truncated input yields at most one frame");
    }

    std::mt19937 rng(7);
    for (int i = 0; i < 300; ++i) {
        std::vector<uint8_t> damaged = bytes;
        for (int k = 0; k < 6; ++k) damaged[rng() % damaged.size()] = static_cast<uint8_t>(rng());
        auto read = read_gif(damaged);
        for (const auto& frame : read.stream.frames)
            check(frame.pixels.size() == frame.pixel_count() || frame.pixels.empty(),
                  "damaged frame keeps a consistent pixel buffer");
    }
}

// a frame's size is four bytes of header, so an unbounded decode lets a tiny file
// ask for gigabytes. the reader must keep it compressed instead.
void test_declared_size_cannot_exhaust_memory() {
    std::vector<uint8_t> gif{'G', 'I', 'F', '8', '9', 'a'};
    auto put_word = [&gif](unsigned v) {
        gif.push_back(static_cast<uint8_t>(v & 0xFF));
        gif.push_back(static_cast<uint8_t>(v >> 8));
    };
    put_word(65535);
    put_word(65535);
    gif.insert(gif.end(), {0x80, 0, 0});
    gif.insert(gif.end(), {0, 0, 0, 255, 255, 255});
    gif.push_back(0x2C);
    put_word(0);
    put_word(0);
    put_word(65535);
    put_word(65535);
    gif.push_back(0);
    gif.insert(gif.end(), {2, 2, 0x44, 0x01, 0x00, 0x3B});

    auto read = read_gif(gif);
    check(read.ok, "the oversized file still parses");
    check(read.stream.frames.size() == 1, "its frame is there");
    if (!read.stream.frames.empty()) {
        const auto& f = read.stream.frames[0];
        check(f.pixels.empty(), "but its pixels were not allocated");
        check(!f.pixels_complete, "and it is marked as not decoded");
        check(!f.lzw.empty(), "while the compressed bytes are kept");
    }
    bool warned = false;
    for (const auto& d : read.diagnostics)
        if (d.message.find("over the budget") != std::string::npos) warned = true;
    check(warned, "and the caller is told why");

    // asking for it explicitly still works for a caller who knows what it is doing
    ReadOptions generous;
    generous.max_frame_pixels = 64;
    auto small = read_gif(gif, generous);
    check(small.ok, "the budget is a caller's choice");

    Stream stream = read.stream;
    stream.screen_width = 65535;
    stream.screen_height = 65535;
    const auto stats = optimize(stream);
    check(!stats.skipped.empty(), "and the optimizer refuses such a screen");
}

// ----- optimizer -----

std::vector<std::vector<Color>> render(const Stream& s) {
    const std::size_t area = static_cast<std::size_t>(s.screen_width) * s.screen_height;
    std::vector<Color> canvas(area, Color{});
    std::vector<uint8_t> painted(area, 0);
    std::vector<std::vector<Color>> out;
    for (const auto& f : s.frames) {
        std::vector<Color> before = canvas;
        std::vector<uint8_t> before_painted = painted;
        const Colormap* map = f.local ? &*f.local : (s.global ? &*s.global : nullptr);
        for (uint16_t y = 0; y < f.height; ++y) {
            for (uint16_t x = 0; x < f.width; ++x) {
                const uint8_t index = f.pixels[static_cast<std::size_t>(y) * f.width + x];
                if (f.transparent >= 0 && index == f.transparent) continue;
                const std::size_t at = static_cast<std::size_t>(f.top + y) * s.screen_width + f.left + x;
                canvas[at] = map && index < map->colors.size() ? map->colors[index] : Color{};
                painted[at] = 1;
            }
        }
        std::vector<Color> shown = canvas;
        for (std::size_t i = 0; i < area; ++i)
            if (!painted[i]) shown[i] = Color{0, 0, 0};
        out.push_back(shown);
        if (f.disposal == Disposal::Background) {
            for (uint16_t y = 0; y < f.height; ++y)
                for (uint16_t x = 0; x < f.width; ++x) {
                    const std::size_t at =
                        static_cast<std::size_t>(f.top + y) * s.screen_width + f.left + x;
                    canvas[at] = Color{};
                    painted[at] = 0;
                }
        } else if (f.disposal == Disposal::Previous) {
            canvas = before;
            painted = before_painted;
        }
    }
    return out;
}

void test_a_repeated_frame_merges_only_when_the_sum_plays_the_same() {
    // browsers show a delay of 0 or 1 hundredths for 10, so merging is only exact from 2 up
    auto shown = [](unsigned delay) { return delay < 2 ? 10u : delay; };
    const unsigned delays[] = {0, 1, 2, 3, 10};
    for (const unsigned first : delays)
        for (const unsigned second : delays) {
            std::vector<Frame> frames;
            for (int i = 0; i < 3; ++i) {
                auto f = make_frame(8, 8, [&](uint16_t x, uint16_t y) -> uint8_t {
                    return static_cast<uint8_t>(i < 2 ? (x + y) % 3 : (x * y) % 3);
                });
                f.delay = static_cast<uint16_t>(i == 0 ? first : i == 1 ? second : 10);
                f.has_gce = true;
                frames.push_back(std::move(f));
            }
            Stream stream = make_stream(frames);
            const auto stats = optimize(stream);
            const std::string what = std::to_string(first) + " and " + std::to_string(second);
            const bool merges = first >= 2 && second >= 2;
            check(stats.frames_dropped == (merges ? 1u : 0u), "frames merged for delays " + what);
            unsigned raw = 0;
            unsigned played = 0;
            for (std::size_t i = 0; i + 1 < stream.frames.size(); ++i) {
                raw += stream.frames[i].delay;
                played += shown(stream.frames[i].delay);
            }
            check(raw == first + second && played == shown(first) + shown(second),
                  "the picture stays up as long for delays " + what);
        }
}

void test_optimizer_preserves_the_animation() {
    // a square sliding across a still background: cropping, transparency and frame
    // dropping all have something to do
    std::vector<Frame> frames;
    for (int i = 0; i < 6; ++i) {
        auto f = make_frame(64, 64, [&](uint16_t x, uint16_t y) -> uint8_t {
            const int step = i < 4 ? i : 3;  // frames 4 and 5 repeat frame 3
            const bool inside = x >= step * 8 && x < step * 8 + 12 && y >= 20 && y < 32;
            return inside ? 9 : static_cast<uint8_t>((x / 16 + y / 16) % 4);
        });
        f.delay = 10;
        f.has_gce = true;
        frames.push_back(std::move(f));
    }
    Stream original = make_stream(frames);
    Stream optimized = original;
    const auto stats = optimize(optimized);
    check(stats.skipped.empty(), "optimizer ran: " + stats.skipped);
    check(stats.frames_dropped == 2, "the two repeated frames are dropped");
    check(optimized.frames.size() == 4, "four frames remain");

    unsigned total_before = 0, total_after = 0;
    for (const auto& f : original.frames) total_before += f.delay;
    for (const auto& f : optimized.frames) total_after += f.delay;
    check(total_before == total_after, "total duration is preserved");

    const auto before = render(original);
    const auto after = render(optimized);
    check(before.size() == 6 && after.size() == 4, "rendered frame counts");
    // every frame of the original must appear, in order, in the optimized rendering
    std::size_t at = 0;
    bool matched = true;
    for (const auto& want : before) {
        if (at < after.size() && after[at] == want) continue;
        if (at + 1 < after.size() && after[at + 1] == want) {
            ++at;
            continue;
        }
        matched = false;
        break;
    }
    check(matched, "the optimized animation shows the same pictures in the same order");

    for (auto& f : optimized.frames)
        check(f.pixels.size() == f.pixel_count(), "optimized frame has its pixels");
}

void test_optimizer_threads_do_not_change_the_answer() {
    // enough frames and enough colours that every candidate is really built and every
    // worker gets something to do
    std::vector<Frame> frames;
    for (int i = 0; i < 12; ++i) {
        auto f = make_frame(80, 60, [&](uint16_t x, uint16_t y) -> uint8_t {
            const bool inside = x >= i * 5 && x < i * 5 + 20 && y >= 10 && y < 40;
            return inside ? static_cast<uint8_t>(5 + (x + y) % 3)
                          : static_cast<uint8_t>((x / 8 + y / 8) % 4);
        });
        f.delay = 7;
        f.has_gce = true;
        frames.push_back(std::move(f));
    }
    const Stream original = make_stream(frames);

    OptimizeOptions serial;
    Stream one = original;
    const auto stats_one = optimize(one, serial);

    OptimizeOptions parallel;
    parallel.threads = 8;
    Stream many = original;
    const auto stats_many = optimize(many, parallel);

    check(stats_one.skipped.empty() && stats_many.skipped.empty(), "both runs optimized");
    check(stats_one.frames_dropped == stats_many.frames_dropped, "same frames dropped");
    check(stats_one.transparency_used == stats_many.transparency_used, "same transparency verdict");
    check(one.frames.size() == many.frames.size(), "same frame count");

    const auto bytes_one = write_gif(one);
    const auto bytes_many = write_gif(many);
    check(bytes_one == bytes_many, "threads produce the same bytes");
}

void test_local_palette_when_it_pays() {
    // eight frames, each painting with its own four colours out of a shared 32: the shared
    // table makes the later frames pay five bits a code where their own would cost two
    std::mt19937 rng(7);
    std::vector<Frame> frames;
    for (int k = 0; k < 8; ++k)
        frames.push_back(make_frame(128, 64, [&](uint16_t, uint16_t) {
            return static_cast<uint8_t>(4 * k + static_cast<int>(rng() % 4));
        }));
    const Stream original = make_stream(frames, 32);

    Stream shared = original;
    OptimizeOptions without;
    without.local_palettes = false;
    optimize(shared, without);

    Stream local = original;
    const auto stats = optimize(local);
    check(stats.skipped.empty(), "optimizer ran: " + stats.skipped);
    check(stats.local_palettes_chosen > 0, "some frame takes a table of its own");
    check(write_gif(local).size() < write_gif(shared).size(), "and the file comes out smaller");

    bool in_range = true;
    for (const auto& f : local.frames)
        if (f.local)
            for (const uint8_t p : f.pixels) in_range = in_range && p < f.local->size();
    check(in_range, "every index points into the frame's own table");
    check(render(local) == render(original), "the animation renders the same");
}

void test_unoptimize_expands_frames() {
    std::vector<Frame> frames;
    auto base = make_frame(48, 48, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((x / 8 + y / 8) % 4); });
    base.delay = 5;
    base.has_gce = true;
    frames.push_back(base);
    auto patch = make_frame(8, 8, [](uint16_t, uint16_t) { return static_cast<uint8_t>(11); });
    patch.left = 16;
    patch.top = 16;
    patch.delay = 5;
    patch.has_gce = true;
    frames.push_back(patch);

    Stream s = make_stream(frames);
    const auto before = render(s);
    const auto stats = unoptimize(s);
    check(stats.skipped.empty(), "unoptimize ran");
    for (const auto& f : s.frames)
        check(f.width == 48 && f.height == 48 && f.left == 0 && f.top == 0,
              "every frame covers the screen after unoptimize");
    check(render(s) == before, "unoptimize does not change what is shown");
}

// the facade is what a consumer sees, so it gets its own coverage
void test_public_api() {
    std::vector<Frame> frames;
    for (unsigned i = 0; i < 3; ++i) {
        auto f = make_frame(48, 48, [&](uint16_t x, uint16_t y) -> uint8_t {
            const bool box = x >= i * 8u && x < i * 8u + 10 && y >= 10 && y < 20;
            return box ? 7 : static_cast<uint8_t>((x / 12 + y / 12) % 3);
        });
        f.delay = 8;
        f.has_gce = true;
        frames.push_back(std::move(f));
    }
    Stream s = make_stream(frames);
    for (auto& f : s.frames) encode_frame(f, effective_palette_size(f, s));
    Extension comment;
    comment.label = 0xFE;
    comment.blocks.push_back({'m', 'e', 't', 'a'});
    s.frames[0].extensions.push_back(comment);
    const auto original = write_gif(s);

    std::vector<uint8_t> out;
    Options options;
    const auto plain = recompress(original, out, options);
    check(plain.ok && !out.empty(), "recompress works with default options");
    check(plain.input_bytes == original.size(), "input size reported");
    check(plain.output_bytes == out.size(), "output size reported");
    check(plain.frames_in == 3 && plain.frames_out == 3, "frame counts reported");
    check(!plain.restructured, "nothing restructured unless asked");

    options.restructure = true;
    options.search_restarts = true;
    const auto full = recompress(original, out, options);
    check(full.ok, "restructure and search run");
    check(full.output_bytes <= plain.output_bytes, "the fuller pipeline is not larger");
    auto reread = read_gif(out);
    check(reread.ok && reread.diagnostics.empty(), "the result reads back cleanly");

    options.strip_metadata = true;
    const auto stripped = recompress(original, out, options);
    check(stripped.metadata_removed > 0, "metadata removal is reported");
    for (const auto& f : read_gif(out).stream.frames)
        for (const auto& e : f.extensions) check(e.label != 0xFE, "comments really go away");

    Options refuse;
    refuse.level = Lossless::Structure;
    refuse.restructure = true;
    const auto refused = recompress(original, out, refuse);
    check(!refused.ok && !refused.restructure_note.empty(), "l1 plus restructure is refused");

    const std::vector<uint8_t> garbage(64, 0x42);
    const auto bad = recompress(garbage, out, {});
    check(!bad.ok, "garbage is rejected, not crashed on");
    check(!version().empty(), "version is reported");
}

void test_searches_together_keep_the_smallest() {
    // eight colours on top and eight others below, so the dictionary goes stale halfway: the
    // restart search cuts it there and the beam cannot restart at all. asked for both, the
    // pipeline used to keep the beam's answer whenever it ran, and lost to -s alone
    std::mt19937 rng(1);
    const auto frame = make_frame(128, 128, [&](uint16_t, uint16_t y) {
        return static_cast<uint8_t>((y < 64 ? 0 : 16) + static_cast<int>(rng() % 8));
    });
    Stream s = make_stream({frame}, 32);
    encode_frame(s.frames[0], effective_palette_size(s.frames[0], s));
    const auto original = write_gif(s);

    Options restarts;
    restarts.search_restarts = true;
    Options parse;
    parse.search_parse = true;
    parse.beam.width = 4;
    Options both = restarts;
    both.search_parse = true;
    both.beam.width = 4;
    std::vector<uint8_t> a, b, c;
    recompress(original, a, restarts);
    recompress(original, b, parse);
    recompress(original, c, both);
    const std::string sizes = std::to_string(a.size()) + " / " + std::to_string(b.size()) + " / " +
                              std::to_string(c.size());
    check(a.size() < b.size(), "the restart search beats the beam on this frame: " + sizes);
    check(c.size() <= a.size() && c.size() <= b.size(), "both searches keep the smaller: " + sizes);
    const auto back = read_gif(c);
    check(back.ok && back.stream.frames.size() == 1 && back.stream.frames[0].pixels == frame.pixels,
          "and the pixels survive");
}

void test_strip_keeps_what_changes_the_look() {
    auto f = make_frame(16, 16, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((x + y) % 4); });
    f.has_gce = true;
    Stream s = make_stream({f}, 4);
    const auto app = [](std::string_view id, std::vector<uint8_t> data) {
        Extension e;
        e.label = 0xFF;
        e.blocks.emplace_back(id.begin(), id.end());
        e.blocks.push_back(std::move(data));
        return e;
    };
    s.frames[0].extensions.push_back(app("ANIMEXTS1.0", {0x01, 0x03, 0x00}));
    s.frames[0].extensions.push_back(app("ICCRGBG1012", {0x00, 0x00, 0x02, 0x0C}));
    s.frames[0].extensions.push_back(app("XMP DataXMP", {'<', 'x', '/', '>'}));
    Extension comment;
    comment.label = 0xFE;
    comment.blocks.push_back({'h', 'i'});
    s.frames[0].extensions.push_back(comment);
    encode_frame(s.frames[0], effective_palette_size(s.frames[0], s));
    auto read = read_gif(write_gif(s));
    check(read.ok, "the stream with application blocks reads");

    const auto removed = strip_metadata(read.stream);
    const auto& kept = read.stream.frames[0].extensions;
    check(kept.size() == 2, "two blocks are left");
    check(kept.size() == 2 && kept[0].is_application("ANIMEXTS1.0"), "the animexts loop block is kept");
    check(kept.size() == 2 && kept[1].is_application("ICCRGBG1012"), "the icc profile is kept");
    check(removed == 3 + 12 + 5 + 3 + 3, "only xmp and the comment are counted as removed");
}

// frame 0 paints each of 256 colours twice from its own table and frame 1, with another
// table, four new pixels at opposite corners: no shared table fits, and frame 1 still shows
// all 256 old colours next to its 4 new ones, cropped or full screen
std::vector<uint8_t> two_tables_that_overflow() {
    Stream s;
    s.screen_width = 32;
    s.screen_height = 16;
    Frame a = make_frame(32, 16, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>(y * 32 + x); });
    Frame b = make_frame(32, 16, [](uint16_t x, uint16_t y) -> uint8_t {
        if (y == 0 && x < 2) return static_cast<uint8_t>(x);
        if (y == 15 && x >= 30) return static_cast<uint8_t>(x - 28);
        return 255;
    });
    a.local.emplace();
    b.local.emplace();
    for (unsigned i = 0; i < 256; ++i) {
        a.local->colors.push_back({static_cast<uint8_t>(i), 0, 0});
        b.local->colors.push_back({0, static_cast<uint8_t>(i), 1});
    }
    b.transparent = 255;
    b.has_gce = true;
    s.frames = {a, b};
    for (auto& f : s.frames) encode_frame(f, effective_palette_size(f, s));
    return write_gif(s);
}

void test_a_skipped_restructure_leaves_the_stream_alone() {
    // without transparency the overflowing frame has no way out. the optimizer gave up there
    // after rebuilding the frames, and the half rebuilt stream was written out
    const auto original = two_tables_that_overflow();
    auto read = read_gif(original);
    check(read.ok, "the two table stream reads");

    for (const bool expand : {false, true}) {
        Stream stream = read.stream;
        OptimizeOptions opaque;
        opaque.use_transparency = false;
        const auto stats = expand ? unoptimize(stream) : optimize(stream, opaque);
        const std::string what = expand ? "unoptimize" : "optimize without transparency";
        check(!stats.skipped.empty(), what + " gives up on the overflowing frame");
        check(write_gif(stream) == write_gif(read.stream), what + " leaves the stream as it was");
    }

    Options plain;
    Options expand;
    expand.unoptimize = true;
    std::vector<uint8_t> want, expanded;
    recompress(original, want, plain);
    recompress(original, expanded, expand);
    check(expanded == want, "a skipped -u writes what plain recompression writes");
}

void test_unchanged_colours_go_transparent_when_a_table_runs_out() {
    // the same two frames: the four changed pixels need four colours, and the 256 old ones
    // under the box only need to show through
    const auto original = two_tables_that_overflow();
    const auto read = read_gif(original);
    Stream stream = read.stream;
    const auto stats = optimize(stream);
    check(stats.skipped.empty(), "the optimizer fits the frame: " + stats.skipped);
    check(stream.frames.size() == 2 && effective_palette_size(stream.frames[1], stream) <= 8,
          "frame 1 gets a table of a handful of entries");
    check(render(stream) == render(read.stream), "and the animation renders the same");
    Options restructure;
    restructure.restructure = true;
    std::vector<uint8_t> out;
    const auto result = recompress(original, out, restructure);
    const auto back = read_gif(out);
    check(result.ok && result.restructured && back.ok && render(back.stream) == render(read.stream),
          "the pipeline restructures it and the rendering holds");
}

void test_frames_with_the_same_colours_share_the_global_table() {
    // 200 red shades, then 200 green ones over every pixel, then the reds again: 400
    // colours need tables per frame, but the first and the last frame need the same one
    Stream s;
    s.screen_width = 16;
    s.screen_height = 16;
    auto shades = [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((y * 16 + x) % 200); };
    Frame a = make_frame(16, 16, shades);
    Frame b = make_frame(16, 16, shades);
    Frame c = make_frame(16, 16, shades);
    a.local.emplace();
    b.local.emplace();
    for (unsigned i = 0; i < 200; ++i) {
        a.local->colors.push_back({static_cast<uint8_t>(i), 0, 0});
        b.local->colors.push_back({0, static_cast<uint8_t>(i), 1});
    }
    c.local = a.local;
    s.frames = {a, b, c};
    for (auto& f : s.frames) encode_frame(f, effective_palette_size(f, s));
    const auto read = read_gif(write_gif(s));
    Stream stream = read.stream;
    const auto stats = optimize(stream);
    check(stats.skipped.empty() && stats.local_colormaps, "the colours need tables per frame");
    check(stats.global_table_frames == 2 && !stream.frames[0].local && stream.frames[1].local &&
              !stream.frames[2].local,
          "the first and the last frame use the global table");
    check(render(stream) == render(read.stream), "and the animation renders the same");
}

void test_a_frame_without_room_for_transparency_goes_without() {
    // frame 1 paints 256 colours of its own on every other pixel and frame 0's colour on the
    // rest, where it was already: every colour is needed, transparency would be the 257th
    // entry, and only made the frame smaller, so the frame does without it
    Stream s;
    s.screen_width = 32;
    s.screen_height = 16;
    Frame a = make_frame(32, 16, [](uint16_t x, uint16_t y) -> uint8_t {
        return (x + y) % 2 ? static_cast<uint8_t>(1 + (y * 16 + x / 2) % 255) : 0;
    });
    Frame b = make_frame(32, 16, [](uint16_t x, uint16_t y) -> uint8_t {
        return (x + y) % 2 ? static_cast<uint8_t>((y * 16 + x / 2) % 256) : 255;
    });
    a.local.emplace();
    b.local.emplace();
    for (unsigned i = 0; i < 256; ++i) {
        a.local->colors.push_back({static_cast<uint8_t>(i), 0, 0});
        b.local->colors.push_back({0, static_cast<uint8_t>(i), 1});
    }
    b.local->colors[255] = a.local->colors[0];
    s.frames = {a, b};
    for (auto& f : s.frames) encode_frame(f, effective_palette_size(f, s));
    const auto read = read_gif(write_gif(s));
    Stream stream = read.stream;
    const auto stats = optimize(stream);
    check(stats.skipped.empty(), "the optimizer does not give up: " + stats.skipped);
    check(render(stream) == render(read.stream), "and the animation renders the same");
}

void test_level_l1_refuses_to_restructure() {
    auto f = make_frame(16, 16, [](uint16_t x, uint16_t) { return static_cast<uint8_t>(x % 4); });
    Stream s = make_stream({f});
    OptimizeOptions options;
    options.level = Lossless::Structure;
    const auto stats = optimize(s, options);
    check(!stats.skipped.empty(), "l1 refuses to restructure");
    check(s.frames.size() == 1 && s.frames[0].width == 16, "l1 leaves the stream alone");
}

}  // namespace

// the fuzzers want a few real gifs to start from, and the test fixtures already
// cover the structural corners, so they double as the seed corpus
int write_seeds(const std::string& directory) {
    using namespace optigif;
    std::vector<std::pair<std::string, Stream>> seeds;

    auto plain = make_frame(24, 18, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((x + y) % 8); });
    seeds.emplace_back("plain", make_stream({plain}, 8));

    auto a = make_frame(20, 20, [](uint16_t x, uint16_t) { return static_cast<uint8_t>(x % 4); });
    a.delay = 5;
    a.has_gce = true;
    auto b = make_frame(20, 20, [](uint16_t, uint16_t y) { return static_cast<uint8_t>(y % 4); });
    b.delay = 5;
    b.has_gce = true;
    b.transparent = 1;
    b.disposal = Disposal::Background;
    Stream animated = make_stream({a, b}, 4);
    animated.loopcount = 0;
    seeds.emplace_back("animated", animated);

    auto local = make_frame(16, 16, [](uint16_t x, uint16_t y) { return static_cast<uint8_t>((x * y) % 4); });
    local.local = gray_map(4);
    local.interlaced = true;
    Stream with_local = make_stream({local}, 4);
    Extension comment;
    comment.label = 0xFE;
    comment.blocks.push_back({'s', 'e', 'e', 'd'});
    with_local.frames[0].extensions.push_back(comment);
    seeds.emplace_back("local_interlaced_comment", with_local);

    for (auto& [name, stream] : seeds) {
        for (auto& f : stream.frames) encode_frame(f, effective_palette_size(f, stream));
        if (!write_gif_file(stream, directory + "/" + name + ".gif")) {
            std::printf("cannot write seed %s\n", name.c_str());
            return 1;
        }
    }
    std::printf("wrote %zu seeds to %s\n", seeds.size(), directory.c_str());
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--write-seeds") return write_seeds(argv[2]);
    const std::vector<std::pair<const char*, void (*)()>> tests{
        {"lzw round trip", test_lzw_round_trip},
        {"search", test_search_matches_and_never_loses},
        {"lookahead", test_lookahead_never_loses},
        {"beam", test_beam_is_monotone_and_lossless},
        {"end code width", test_end_code_width_matches_the_decoder},
        {"beam bytes are portable", test_beam_bytes_do_not_depend_on_the_standard_library},
        {"beam on a worker thread", test_beam_runs_on_a_worker_thread},
        {"container round trip", test_container_round_trip},
        {"empty application block", test_reader_keeps_its_footing_on_an_empty_application_block},
        {"reader survives damage", test_reader_survives_damage},
        {"optimizer preserves the animation", test_optimizer_preserves_the_animation},
        {"repeated frame delays", test_a_repeated_frame_merges_only_when_the_sum_plays_the_same},
        {"optimizer threads do not change the answer",
         test_optimizer_threads_do_not_change_the_answer},
        {"local palette when it pays", test_local_palette_when_it_pays},
        {"unoptimize", test_unoptimize_expands_frames},
        {"strip keeps what changes the look", test_strip_keeps_what_changes_the_look},
        {"skipped restructure leaves the stream alone", test_a_skipped_restructure_leaves_the_stream_alone},
        {"unchanged colours go transparent", test_unchanged_colours_go_transparent_when_a_table_runs_out},
        {"a frame goes without transparency", test_a_frame_without_room_for_transparency_goes_without},
        {"frames share the global table", test_frames_with_the_same_colours_share_the_global_table},
        {"level l1", test_level_l1_refuses_to_restructure},
        {"public api", test_public_api},
        {"searches together keep the smallest", test_searches_together_keep_the_smallest},
        {"declared size cannot exhaust memory", test_declared_size_cannot_exhaust_memory},
    };
    for (const auto& [name, fn] : tests) {
        const int before = failures;
        fn();
        std::printf("%-38s %s\n", name, failures == before ? "ok" : "FAILED");
    }
    std::printf("\n%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
