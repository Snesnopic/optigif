/**
 * @file gif_optimizer.hpp
 * @brief Rebuilding the structure of an animation: frames, disposal, palettes.
 *
 * This is where the largest gain lives. The optimizer simulates the canvas the original
 * animation paints, then rebuilds each frame around the smallest rectangle that
 * changes, choosing a disposal, a transparency scheme and a palette. Every candidate is
 * measured with the encoder rather than picked by a rule of thumb.
 */
#ifndef OPTIGIF_GIF_OPTIMIZER_HPP
#define OPTIGIF_GIF_OPTIMIZER_HPP

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "optigif/gif_encoder.hpp"
#include "optigif/gif_types.hpp"

namespace optigif {

/**
 * @brief What a transformation is allowed to change.
 *
 * The two levels are nested: Rendering contains Structure. A consumer that verifies by
 * comparing frame structure needs Structure; one that only cares what the viewer sees
 * can allow Rendering and get considerably more.
 */
enum class Lossless : uint8_t {
    Structure,  ///< L1: frame count, geometry, indices and palette all survive.
    Rendering,  ///< L2: only the animation as played survives.
};

/// Encodes one frame's indices: pixels, width, height, interlaced, palette size.
using FrameEncoder =
    std::function<EncodeResult(std::span<const uint8_t>, uint16_t, uint16_t, bool, unsigned)>;

/** @brief Which structural transformations to apply. */
struct OptimizeOptions {
    Lossless level = Lossless::Rendering;  ///< Restructuring needs Rendering; Structure refuses.
    bool crop_frames = true;               ///< Shrink each frame to the area that changes.
    bool use_transparency = true;          ///< Let unchanged pixels show the canvas through.
    bool drop_redundant_frames = true;     ///< Drop frames that paint nothing, merging their delay
                                           ///< when both delays are at least 2 hundredths.
    bool prune_palettes = true;            ///< Rebuild palettes around the colours really used.
    bool local_palettes = true;            ///< Give a frame its own smaller table when that comes out smaller.
    bool deinterlace = false;              ///< Store rows in natural order rather than interlaced.

    /// Threads for the per frame work, which is choosing between the transparency
    /// variants by encoding them. Frames are independent by then and the choice is a
    /// size comparison, so the result does not depend on how the work was split.
    unsigned threads = 1u;

    /// Runs the per frame work on the caller's own loop instead of on threads started here;
    /// @ref threads is then how many it has.
    ParallelFor parallel_for;

    /// Code size and restart policy used to measure the candidates. Choosing between
    /// them means encoding them, so the winner's bytes are the final bytes whenever
    /// these match what the caller would encode with; see OptimizeStats::frames_encoded.
    EncodeOptions encode;
    /// An encoder closer than the greedy one with @ref encode to what the caller will write the
    /// frames with, such as a search. The local palette choice then measures both tables with
    /// it, so that the search cannot undo what the greedy encoder chose. It may start threads
    /// of its own: without @ref parallel_for those frames are measured one at a time.
    FrameEncoder trial_encoder;
};

/** @brief What the optimizer did, or why it did nothing. */
struct OptimizeStats {
    std::size_t frames_before = 0;   ///< Frames on the way in.
    std::size_t frames_dropped = 0;  ///< Frames merged away because they painted nothing.
    std::size_t pixels_before = 0;   ///< Total frame area before cropping.
    std::size_t pixels_after = 0;    ///< Total frame area after cropping.
    std::size_t colors_before = 0;   ///< Distinct colours across the whole animation.
    std::size_t colors_after = 0;    ///< Distinct colours actually kept.
    bool transparency_used = false;  ///< At least one frame shows the canvas through.
    bool local_colormaps = false;    ///< The colours did not fit one shared table.
    std::size_t local_palettes_chosen = 0;  ///< Frames given a smaller table of their own.
    std::size_t global_table_frames = 0;    ///< Frames that use a global table instead of their own.

    /// Every frame already carries the LZW bytes of the variant that won, encoded with
    /// OptimizeOptions::encode. A caller using those same options can write the stream
    /// as it stands instead of encoding it again.
    bool frames_encoded = false;
    std::string skipped;             ///< Non-empty when the stream was left untouched, with the reason.
};

/**
 * @brief Rebuilds the structure of a stream in place.
 *
 * Frames keep their pixels but their LZW data is dropped, so the caller has to
 * re-encode afterwards. The stream is left untouched when the transformation cannot be
 * applied, with the reason in OptimizeStats::skipped.
 *
 * @param stream  The model to rewrite.
 * @param options Which transformations to apply, and at which lossless level.
 * @return What was done, or why nothing was.
 */
OptimizeStats optimize(Stream& stream, const OptimizeOptions& options = {});

/**
 * @brief Expands every frame back to the full screen with disposal applied.
 *
 * The inverse of the cropping optimize() does, and the way to re-optimize a stream
 * somebody else optimized badly.
 *
 * @param stream The model to rewrite.
 * @return What was done, or why nothing was.
 */
OptimizeStats unoptimize(Stream& stream);

/**
 * @brief Drops comments, plain text blocks and application extensions.
 *
 * The loop block (NETSCAPE2.0, or ANIMEXTS1.0, which browsers read the same way) is kept,
 * because it is animation rather than metadata, and so is the ICC profile (ICCRGBG1), which
 * changes how the colours look. This is a policy and not an optimization: the pixels do not
 * change either way, which is why the tool never decides it on its own.
 *
 * @param stream The model to strip.
 * @return How many bytes the removed blocks occupied.
 */
std::size_t strip_metadata(Stream& stream);

}  // namespace optigif

#endif  // OPTIGIF_GIF_OPTIMIZER_HPP
