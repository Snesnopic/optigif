#include "optigif/optigif.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "gif_parallel.hpp"

namespace optigif {
namespace {

// the greedy encoder, or with the restart search on the smaller of the two
EncodeResult encode_restarts(std::span<const uint8_t> pixels, uint16_t width, uint16_t height,
                             bool interlaced, unsigned palette, const Options& options) {
    auto best = encode_lzw(pixels, width, height, interlaced, palette, options.encode);
    if (!options.search_restarts) return best;
    auto found = encode_lzw_search(pixels, width, height, interlaced, palette, options.encode,
                                   options.search);
    // the search should win, but a heuristic occasionally lands better
    if (found.searched && found.encoded.lzw.size() < best.lzw.size())
        best.lzw = std::move(found.encoded.lzw);
    return best;
}

// the restart search and the beam fix different things, since the beam cannot restart the
// dictionary, so neither may stand in for the other: the beam replaces only a larger stream
EncodeResult add_beam(EncodeResult best, std::span<const uint8_t> pixels, uint16_t width,
                      uint16_t height, bool interlaced, unsigned palette, const Options& options) {
    if (!options.search_parse) return best;
    auto beam = encode_lzw_beam(pixels, width, height, interlaced, palette, options.encode,
                                options.beam);
    if (beam.searched && !beam.encoded.lzw.empty() && beam.encoded.lzw.size() < best.lzw.size())
        return std::move(beam.encoded);
    return best;
}

// the smallest stream any of the asked searches finds, with the greedy encoder as the floor
EncodeResult encode_best(std::span<const uint8_t> pixels, uint16_t width, uint16_t height,
                         bool interlaced, unsigned palette, const Options& options) {
    if (options.search_restarts)
        return add_beam(encode_restarts(pixels, width, height, interlaced, palette, options),
                        pixels, width, height, interlaced, palette, options);
    if (options.search_parse) {
        auto beam = encode_lzw_beam(pixels, width, height, interlaced, palette, options.encode,
                                    options.beam);
        if (beam.searched && !beam.encoded.lzw.empty()) return std::move(beam.encoded);
    }
    return encode_lzw(pixels, width, height, interlaced, palette, options.encode);
}

// what the restart search made of the frames the optimizer measured with it, so that writing
// the stream does not search them a second time. keyed on everything the encoding depends
// on, pixels included, and each entry is handed back once
class EncodeMemo {
public:
    void put(std::span<const uint8_t> pixels, uint16_t width, uint16_t height, bool interlaced,
             unsigned palette, const EncodeResult& encoded) {
        Entry entry{{pixels.begin(), pixels.end()}, width, height, interlaced, palette, encoded};
        const uint64_t key = hash(pixels, width, height, interlaced, palette);
        const std::lock_guard lock(mutex_);
        entries_.emplace(key, std::move(entry));
    }

    std::optional<EncodeResult> take(std::span<const uint8_t> pixels, uint16_t width,
                                     uint16_t height, bool interlaced, unsigned palette) {
        {
            const std::lock_guard lock(mutex_);
            if (entries_.empty()) return std::nullopt;
        }
        const uint64_t key = hash(pixels, width, height, interlaced, palette);
        const std::lock_guard lock(mutex_);
        auto [first, last] = entries_.equal_range(key);
        for (auto it = first; it != last; ++it) {
            const Entry& e = it->second;
            if (e.width != width || e.height != height || e.interlaced != interlaced ||
                e.palette != palette || !std::equal(pixels.begin(), pixels.end(), e.pixels.begin(),
                                                    e.pixels.end()))
                continue;
            EncodeResult found = std::move(it->second.encoded);
            entries_.erase(it);
            return found;
        }
        return std::nullopt;
    }

private:
    struct Entry {
        std::vector<uint8_t> pixels;
        uint16_t width, height;
        bool interlaced;
        unsigned palette;
        EncodeResult encoded;
    };

    static uint64_t hash(std::span<const uint8_t> pixels, uint16_t width, uint16_t height,
                         bool interlaced, unsigned palette) {
        uint64_t h = (uint64_t{width} << 48) ^ (uint64_t{height} << 32) ^
                     (uint64_t{palette} << 1) ^ (interlaced ? 1u : 0u);
        std::size_t i = 0;
        for (; i + 8 <= pixels.size(); i += 8) {
            uint64_t word;
            std::memcpy(&word, pixels.data() + i, 8);
            h = (h ^ word) * 0x9e3779b97f4a7c15ull;
            h ^= h >> 29;
        }
        for (; i < pixels.size(); ++i) h = (h ^ pixels[i]) * 0x100000001b3ull;
        return h;
    }

    std::mutex mutex_;
    std::unordered_multimap<uint64_t, Entry> entries_;
};

void encode_frames(Stream& stream, const Options& options, EncodeMemo* memo = nullptr) {
    // the searches start threads of their own inside a frame, so with ours only the plain
    // path is spread over frames; a caller's loop nests, so with it every path is. either
    // way each frame writes only its own bytes
    const bool searching = options.search_restarts || options.search_parse;
    const unsigned threads =
        searching && !options.search.parallel_for ? 1u : resolve_threads(options.search.threads);
    parallel_for(options.search.parallel_for, stream.frames.size(), threads,
                 [&](std::size_t index, unsigned) {
        Frame& frame = stream.frames[index];
        // a frame the decoder had to repair no longer matches its own lzw data, so
        // re-encoding it would change the image rather than just its encoding
        if (!frame.pixels_complete) return;
        const unsigned palette = effective_palette_size(frame, stream);
        std::optional<EncodeResult> known;
        if (memo)
            known = memo->take(frame.pixels, frame.width, frame.height, frame.interlaced, palette);
        auto encoded = known ? add_beam(std::move(*known), frame.pixels, frame.width,
                                        frame.height, frame.interlaced, palette, options)
                             : encode_best(frame.pixels, frame.width, frame.height,
                                           frame.interlaced, palette, options);
        frame.lzw = std::move(encoded.lzw);
        frame.lzw_min_code_size = encoded.min_code_size;
        frame.block_sizes.clear();
    });
}

}  // namespace

Result recompress_stream(Stream& stream, std::vector<uint8_t>& output, const Options& options) {
    Result result;
    result.frames_in = stream.frames.size();

    const bool restructure = options.restructure;
    if (options.level == Lossless::Structure && (restructure || options.unoptimize)) {
        result.restructure_note = "level l1 cannot restructure";
        result.frames_out = stream.frames.size();
        output.clear();
        return result;
    }

    if (options.strip_metadata) result.metadata_removed = strip_metadata(stream);
    // a frame we are going to re-encode anyway costs nothing to store in natural order
    if (!options.copy_lzw && !options.keep_interlace && options.level == Lossless::Rendering)
        for (auto& frame : stream.frames)
            if (frame.pixels_complete) frame.interlaced = false;
    if (options.unoptimize) {
        const auto stats = unoptimize(stream);
        if (!stats.skipped.empty()) result.restructure_note = stats.skipped;
    }

    // restructuring can lose on some inputs, so the plain stream is kept as a floor
    std::vector<uint8_t> fallback;
    bool reuse_optimizer_bytes = false;
    EncodeMemo memo;
    std::optional<Stream> plain;
    if (restructure) {
        plain = stream;

        OptimizeOptions optimize_options;
        optimize_options.level = options.level;
        optimize_options.deinterlace = !options.keep_interlace;
        optimize_options.threads = options.search.threads;
        optimize_options.parallel_for = options.search.parallel_for;
        optimize_options.encode = options.encode;
        // with the restart search on, the greedy encoder is not what writes the frames, so it
        // must not be what chooses their palettes either. the beam stays out of the choice: it
        // would search every frame tried a second time, and on the corpus it chose the same
        if (options.search_restarts)
            optimize_options.trial_encoder = [&options, &memo](std::span<const uint8_t> pixels,
                                                               uint16_t width, uint16_t height,
                                                               bool interlaced, unsigned palette) {
                auto encoded = encode_restarts(pixels, width, height, interlaced, palette, options);
                memo.put(pixels, width, height, interlaced, palette, encoded);
                return encoded;
            };
        const auto stats = optimize(stream, optimize_options);
        if (!stats.skipped.empty()) {
            result.restructure_note = stats.skipped;
            // a skipped stream comes back untouched, so it is the floor itself
            plain.reset();
        } else {
            result.restructured = true;
        }
        // choosing between the transparency variants meant encoding them, so the winner
        // already carries the bytes this stream writes; only a search can still beat them
        reuse_optimizer_bytes =
            stats.frames_encoded && !options.search_restarts && !options.search_parse;
    }

    if ((!options.copy_lzw || result.restructured) && !reuse_optimizer_bytes)
        encode_frames(stream, options, &memo);

    WriteOptions write_options;
    write_options.reblock_lzw = options.reblock_lzw;
    auto bytes = write_gif(stream, write_options);
    if (plain) {
        Options greedy = options;
        greedy.search_restarts = false;
        greedy.search_parse = false;
        if (!options.copy_lzw) encode_frames(*plain, greedy);
        fallback = write_gif(*plain, write_options);
        // the floor rarely wins and searching it costs as much as searching the result, so it
        // is searched only when even its greedy encoding is not larger. on the corpus and a
        // 60 file sample that lost no byte and halved the time of -s
        const bool searching = options.search_restarts || options.search_parse;
        if (searching && !options.copy_lzw && fallback.size() <= bytes.size()) {
            encode_frames(*plain, options);
            fallback = write_gif(*plain, write_options);
        }
    }
    if (!fallback.empty() && fallback.size() < bytes.size()) {
        bytes = std::move(fallback);
        result.restructured = false;
        result.restructure_note = "restructuring produced a larger file";
    }

    output = std::move(bytes);
    result.frames_out = stream.frames.size();
    result.output_bytes = output.size();
    result.ok = true;
    return result;
}

namespace {

// the settings that are a win on some files and a loss on others: measured over the
// corpus, careful helps 48 files of 51 and hurts 3, dropping interlacing wins on 7 and
// never loses, and restructuring itself loses on a few. so try them and weigh the bytes
std::vector<std::pair<std::string, Options>> candidates(const Options& base) {
    std::vector<std::pair<std::string, Options>> list{{"asked", base}};
    if (!base.try_everything) return list;

    Options careful = base;
    careful.encode.careful_min_code_size = true;
    list.emplace_back("careful", careful);

    Options clears = base;
    clears.encode.try_both_clear_policies = true;
    list.emplace_back("both-clears", clears);

    if (!base.keep_interlace) {
        Options keep = base;
        keep.keep_interlace = true;
        list.emplace_back("keep-interlace", keep);
    }
    if (base.restructure) {
        Options plain = base;
        plain.restructure = false;
        list.emplace_back("no-restructure", plain);
    }
    return list;
}

}  // namespace

Result recompress(std::span<const uint8_t> input, std::vector<uint8_t>& output,
                  const Options& options) {
    ReadOptions read_options;
    read_options.decode_pixels =
        !options.copy_lzw || options.restructure || options.unoptimize || !options.keep_interlace;
    auto read = read_gif(input, read_options);
    Result result;
    result.diagnostics = std::move(read.diagnostics);
    result.input_bytes = input.size();
    if (!read.ok) return result;

    Result best;
    std::vector<uint8_t> bytes;
    for (const auto& [name, candidate] : candidates(options)) {
        Stream copy = read.stream;
        std::vector<uint8_t> attempt;
        auto pipeline = recompress_stream(copy, attempt, candidate);
        if (!pipeline.ok) {
            // keep the reason: a refusal is the answer, not a missing answer
            if (result.restructure_note.empty()) result.restructure_note = pipeline.restructure_note;
            continue;
        }
        if (best.ok && attempt.size() >= bytes.size()) continue;
        pipeline.variant = name;
        best = std::move(pipeline);
        bytes = std::move(attempt);
    }
    if (!best.ok) return result;

    output = std::move(bytes);
    best.diagnostics = std::move(result.diagnostics);
    best.input_bytes = input.size();
    best.output_bytes = output.size();
    return best;
}

Result recompress_file(const std::filesystem::path& input, const std::filesystem::path& output,
                       const Options& options) {
    Result result;
    std::FILE* in = std::fopen(input.string().c_str(), "rb");
    if (!in) {
        result.diagnostics.push_back({Severity::Error, 0, "cannot open " + input.string()});
        return result;
    }
    std::fseek(in, 0, SEEK_END);
    const long size = std::ftell(in);
    std::fseek(in, 0, SEEK_SET);
    std::vector<uint8_t> data(size > 0 ? static_cast<std::size_t>(size) : 0);
    const std::size_t got = data.empty() ? 0 : std::fread(data.data(), 1, data.size(), in);
    std::fclose(in);
    data.resize(got);

    std::vector<uint8_t> bytes;
    result = recompress(data, bytes, options);
    if (!result.ok) return result;

    std::FILE* out = std::fopen(output.string().c_str(), "wb");
    if (!out) {
        result.ok = false;
        result.diagnostics.push_back({Severity::Error, 0, "cannot write " + output.string()});
        return result;
    }
    const std::size_t written = std::fwrite(bytes.data(), 1, bytes.size(), out);
    if (std::fclose(out) != 0 || written != bytes.size()) {
        result.ok = false;
        result.diagnostics.push_back({Severity::Error, 0, "short write to " + output.string()});
    }
    return result;
}

std::string_view version() { return OPTIGIF_VERSION; }

}  // namespace optigif
