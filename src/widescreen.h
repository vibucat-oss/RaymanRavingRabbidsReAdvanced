#pragma once

#include <cstdint>

namespace gbarecomp {
struct ExtendedViewFrameInfo;
struct RunOptions;
}  // namespace gbarecomp

namespace rrr {

// Maximum expanded logical width supported (32:9 at 160 lines = 569 px).
constexpr std::uint16_t kMaxWidescreenWidth = 569;
constexpr std::uint16_t kDefaultWidescreenWidth = 284;  // 16:9 at 160 lines

void configure_widescreen(gbarecomp::RunOptions& opts);
void install_extended_view(std::uint32_t extra_left, std::uint32_t extra_right);
void update_extended_view(const gbarecomp::ExtendedViewFrameInfo* frame);

}  // namespace rrr
