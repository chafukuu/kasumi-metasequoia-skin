#pragma once

#include "window/candidate_item_geometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

struct CandidateItemSeparatorLineDip
{
    float x = 0.0f;
    float top = 0.0f;
    float bottom = 0.0f;
    float width = 0.0f;
};

// Use the same arranged item rectangles as the text. Only internal boundaries
// of the first horizontal row are decorated; nothing is inferred from a count.
inline std::vector<CandidateItemSeparatorLineDip> CandidateItemSeparatorLinesFromBounds(
    const CandidateItemRectDip &card, const std::vector<CandidateItemRectDip> &items, float topDip, float bottomDip,
    float lineWidthDip, float lineGapDip)
{
    if (!std::isfinite(card.x) || !std::isfinite(card.y) || !std::isfinite(card.width) || !std::isfinite(card.height) ||
        card.width <= 0.0f || card.height <= 0.0f || !std::isfinite(topDip) || !std::isfinite(bottomDip) ||
        !std::isfinite(lineWidthDip) || !std::isfinite(lineGapDip) || topDip < 0.0f || bottomDip <= topDip ||
        bottomDip > 4096.0f || lineWidthDip <= 0.0f || lineWidthDip > 4096.0f || lineGapDip < lineWidthDip ||
        lineGapDip > 4096.0f)
        return {};
    const float top = (std::min)(topDip, card.height);
    const float bottom = (std::min)(bottomDip, card.height);
    if (bottom <= top)
        return {};

    const CandidateMainRowGeometry row = CandidateMainRowGeometryFromBounds(card, items);
    std::vector<CandidateItemSeparatorLineDip> lines;
    const float halfGap = lineGapDip * 0.5f;
    const float outerHalfWidth = halfGap + lineWidthDip * 0.5f;
    for (const float edge : row.edgesDip)
    {
        // Reject the whole pair at an edge rather than drawing a clipped half.
        if (edge < outerHalfWidth || edge + outerHalfWidth > card.width)
            continue;
        lines.push_back({edge - halfGap, top, bottom, lineWidthDip});
        lines.push_back({edge + halfGap, top, bottom, lineWidthDip});
    }
    return lines;
}

struct CandidateSeparatorPointDip
{
    float x;
    float y;
};

using CandidateSeparatorPolygonDip = std::array<CandidateSeparatorPointDip, 6>;

struct CandidateSlantedSeparatorsDip
{
    std::vector<CandidateSeparatorPolygonDip> primary;
    std::vector<CandidateSeparatorPolygonDip> secondary;
};

inline CandidateSlantedSeparatorsDip CandidateSlantedSeparatorsFromBounds(
    const CandidateItemRectDip &card, const std::vector<CandidateItemRectDip> &items, float topDip, float bottomDip,
    float lineWidthDip, float lineGapDip)
{
    // Reuse the vertical pair's validation, clamped height and current row boundaries.
    const auto lines = CandidateItemSeparatorLinesFromBounds(card, items, topDip, bottomDip, lineWidthDip, lineGapDip);
    CandidateSlantedSeparatorsDip result;
    const auto polygon = [](float x, float top, float bottom, float width) -> CandidateSeparatorPolygonDip {
        constexpr float slope = 2.65f / 17.0f;
        const float length = bottom - top;
        const float lowerX = x + slope * length;
        const float taper = (std::min)(1.5f, length * 0.25f);
        const float half = width * 0.5f;
        return {{{x, top},
                 {x + half, top + taper},
                 {lowerX + half, bottom - taper},
                 {lowerX, bottom},
                 {lowerX - half, bottom - taper},
                 {x - half, top + taper}}};
    };

    for (size_t i = 0; i < lines.size(); i += 2)
    {
        const auto &line = lines[i];
        const float edge = (line.x + lines[i + 1].x) * 0.5f;
        const float primaryX = edge + 0.05f;
        const float secondaryX = primaryX - lineGapDip;
        const float inset = (line.bottom - line.top) * 0.15f;
        const auto primary = polygon(primaryX, line.top, line.bottom, lineWidthDip);
        const auto secondary = polygon(secondaryX, line.top + inset, line.bottom - inset, lineWidthDip * 0.75f);
        const auto inside = [&card](const CandidateSeparatorPointDip &point) {
            return point.x >= 0.0f && point.x <= card.width;
        };
        if (std::all_of(primary.begin(), primary.end(), inside) &&
            std::all_of(secondary.begin(), secondary.end(), inside))
        {
            result.primary.push_back(primary);
            result.secondary.push_back(secondary);
        }
    }
    return result;
}
