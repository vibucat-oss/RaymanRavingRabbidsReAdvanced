#pragma once

#include <cstdint>

namespace gbarecomp {
struct ExtendedViewFrameInfo;
struct RunOptions;
struct ViewGeometry;
}  // namespace gbarecomp

namespace rrr {

// Expanded view capacity. Width can grow up to 1280 (the engine's 240 + 2*520
// margin limit); height is capped at 360. Fixed presets stay within a 640px
// width budget (480x270 16:9, 560x240 21:9, 640x180 32:9) while live resizable
// views can use the full engine capacity for very wide drawables.
constexpr std::uint16_t kMaxWidescreenWidth = 1280;
constexpr std::uint16_t kMaxWidescreenHeight = 360;
// Launcher presets (expanded all around, with all vertical growth above the
// native 240x160 frame).
constexpr std::uint16_t kDefaultWidescreenWidth = 480;   // 16:9 -> 480x270
constexpr std::uint16_t kDefaultWidescreenHeight = 270;

// RunOptions::view_geometry hook. Fixed --view-width values (and legacy
// 284/373/569 requests) map to their expanded all-around presets; when a live
// drawable size is available the logical view follows that aspect, expanding
// the native 240x160 frame both sideways and upward (extra_top = height - 160,
// extra_bottom = 0) within the capacity above.
void adapt_view_geometry(gbarecomp::ViewGeometry* geometry,
                         int drawable_width, int drawable_height);

void configure_widescreen(gbarecomp::RunOptions& opts);
void install_extended_view(std::uint32_t extra_left, std::uint32_t extra_right);
void update_extended_view(const gbarecomp::ExtendedViewFrameInfo* frame);

}  // namespace rrr
