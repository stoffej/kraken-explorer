#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ui/icons.h"

// Every embedded SVG must parse and put ink in its own cell, at both DPI scales.
TEST_CASE("every icon rasterises into its own cell")
{
    for (int scale : {1, 2})
    {
        CAPTURE(scale);
        const IconAtlasPixels icon_atlas_pixels = IconsRasterize(scale);
        REQUIRE(icon_atlas_pixels.cell == 16 * scale);
        REQUIRE(icon_atlas_pixels.rgba.size() == static_cast<size_t>(icon_atlas_pixels.width) * icon_atlas_pixels.height * 4);
        const int cols = icon_atlas_pixels.width / icon_atlas_pixels.cell;
        for (int i = 0; i < static_cast<int>(Icon::kCount); ++i)
        {
            CAPTURE(i);
            int ink = 0;
            for (int y = 0; y < icon_atlas_pixels.cell; ++y)
            {
                for (int x = 0; x < icon_atlas_pixels.cell; ++x)
                {
                    const size_t byte_index = (static_cast<size_t>((i / cols) * icon_atlas_pixels.cell + y) * icon_atlas_pixels.width + (i % cols) * icon_atlas_pixels.cell + x) * 4;
                    ink += icon_atlas_pixels.rgba[byte_index + 3] > 128 ? 1 : 0;
                }
            }
            CHECK(ink > icon_atlas_pixels.cell); // more than a stray line of pixels
            CHECK(ink < icon_atlas_pixels.cell * icon_atlas_pixels.cell);
        }
    }
}
