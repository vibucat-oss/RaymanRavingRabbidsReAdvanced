#include "widescreen.h"

#include "gba_blend.h"
#include "gba_bus.h"
#include "gba_color.h"
#include "gba_draw_memory.h"
#include "gba_native_draw_frame.h"
#include "gba_native_raster.h"
#include "gba_ppu.h"
#include "runtime.h"
#include "runtime_bus_bridge.h"
#include "view_config.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace rrr {
namespace {

// Verified IWRAM addresses for Rayman: Raving Rabbids (Europe, BQ3P,
// SHA-1 78e51cb33f52ebd17383faf0f153d91e677dcac9).
constexpr std::uint32_t kAddrSceneId       = 0x030024D8u;  // 29 = 2D level engine
constexpr std::uint32_t kAddrLevelId       = 0x030050DCu;  // level index (0..30)
constexpr std::uint32_t kAddrPauseFlag     = 0x03002320u;  // u8 nonzero when pause menu is open
constexpr std::uint32_t kAddrWorldId       = 0x03000067u;  // u8 world index (0..5)
constexpr std::uint32_t kAddrMapWidth      = 0x030051ECu;  // level width in 8x8 tiles
constexpr std::uint32_t kAddrMapHeight     = 0x0300425Cu;  // level height in 8x8 tiles
constexpr std::uint32_t kAddrSuperWidth    = 0x030050D0u;  // map_w / 4 (32x32 superblock stride)

constexpr std::uint32_t kAddrCamXFp8       = 0x03002478u;  // s32 24.8 camera X
constexpr std::uint32_t kAddrShakeXFp8     = 0x03002518u;  // s32 24.8 camera shake X
constexpr std::uint32_t kAddrCamYFp8       = 0x03003084u;  // s32 24.8 camera Y
constexpr std::uint32_t kAddrShakeYFp8     = 0x030030A0u;  // s32 24.8 camera shake Y
constexpr std::uint32_t kAddrBg3OffXFp8    = 0x03005168u;  // s32 24.8 BG3 scroll offset X (lvl 0xB)
constexpr std::uint32_t kAddrBg3OffYFp8    = 0x030030A8u;  // s32 24.8 BG3 scroll offset Y (lvl 0xB)

// BG2 (main 8bpp level layer, 3-level metatile map + VRAM LRU + ROM 8bpp tileset).
constexpr std::uint32_t kAddrBg2SuperPtr   = 0x030024F4u;  // u16* superblock grid
constexpr std::uint32_t kAddrBg2TilePtr    = 0x03003F90u;  // u16* 2x2->8x8 tile table
constexpr std::uint32_t kAddrBg2MetaPtr    = 0x03003F98u;  // u16* 4x4->2x2 metatile table
constexpr std::uint32_t kAddrBg2GfxPtr     = 0x03002350u;  // u8* uncompressed 8bpp tileset in ROM
constexpr std::uint32_t kAddrBg2VramLut    = 0x03002524u;  // u16* raw_tile_id -> vram slot
constexpr std::uint32_t kAddrBg2LruBase    = 0x03005240u;  // LruNode* (16 bytes/slot; +8 = raw_tile_id)

// BG3 (foreground 4bpp level layer, 3-level metatile map, static tileset at VRAM 0x0600C000).
constexpr std::uint32_t kAddrBg3SuperPtr   = 0x030028B8u;  // u16* superblock grid
constexpr std::uint32_t kAddrBg3TilePtr    = 0x03005000u;  // u16* 2x2->8x8 tile table
constexpr std::uint32_t kAddrBg3MetaPtr    = 0x03005008u;  // u16* 4x4->2x2 metatile table

// Asset table + OBJ sprite frame tables + actor pool manager.
constexpr std::uint32_t kAddrAssetTable    = 0x03001270u;  // AssetEntry* (16 bytes each)
constexpr std::uint32_t kAddrObjNumTiles   = 0x03005230u;  // u16* tile count per sprite frame
constexpr std::uint32_t kAddrObjCompSize   = 0x03003FF8u;  // u16* compressed byte size per frame
constexpr std::uint32_t kAddrObjRomPtrs    = 0x0300400Cu;  // u32* ROM source ptr per frame
constexpr std::uint32_t kAddrObjMgrPtr     = 0x03002898u;  // LevelObjMgr* (+0x06=count, +0x20=actors)
constexpr std::uint32_t kAddrBossListHead  = 0x03005218u;  // 3x3 boss actor list (type 0x46)

// Per-world actor sprite vertical-part count & OAM priority tables (ROM 0x08014234).
struct WorldActorTables {
    std::uint32_t v_parts_table;
    std::uint32_t prio_table;
};
constexpr WorldActorTables kWorldActorTables[6] = {
    {0x080569B4u, 0x08056AD0u},  // World 0
    {0x08056FECu, 0x080570ECu},  // World 1
    {0x0805763Cu, 0x08057750u},  // World 2
    {0x08057CA8u, 0x08057DB8u},  // World 3
    {0x080583CCu, 0x0805850Cu},  // World 4
    {0x08058A6Cu, 0x08058B74u},  // World 5
};

constexpr const char* kAspectLabels[] = {
    "3:2 (Native)",
    "16:9 (480x270)",
    "21:9 (560x240)",
    "32:9 (640x180)",
};
constexpr std::uint16_t kAspectWidths[] = {240, 480, 560, 640};

struct MemoryView {
    const std::uint8_t* ewram = nullptr;
    const std::uint8_t* iwram = nullptr;
    const std::uint8_t* rom = nullptr;
    std::size_t rom_size = 0;
    const std::uint8_t* vram = nullptr;
    const std::uint8_t* pal = nullptr;
    const std::uint8_t* oam = nullptr;

    const std::uint8_t* ptr(std::uint32_t addr, std::size_t len) const {
        if (addr >= 0x02000000u && addr + len <= 0x02040000u && ewram)
            return ewram + (addr - 0x02000000u);
        if (addr >= 0x03000000u && addr + len <= 0x03008000u && iwram)
            return iwram + (addr - 0x03000000u);
        if (addr >= 0x08000000u && addr < 0x0A000000u && rom) {
            const std::size_t off = addr - 0x08000000u;
            if (off + len <= rom_size) return rom + off;
        }
        return nullptr;
    }

    std::uint8_t u8(std::uint32_t addr) const {
        const auto* p = ptr(addr, 1);
        return p ? p[0] : 0;
    }
    std::uint16_t u16(std::uint32_t addr) const {
        const auto* p = ptr(addr, 2);
        return p ? static_cast<std::uint16_t>(p[0] | (unsigned(p[1]) << 8)) : 0;
    }
    std::int16_t s16(std::uint32_t addr) const {
        return static_cast<std::int16_t>(u16(addr));
    }
    std::uint32_t u32(std::uint32_t addr) const {
        const auto* p = ptr(addr, 4);
        if (!p) return 0;
        return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
               (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
    }
    std::int32_t s32(std::uint32_t addr) const {
        return static_cast<std::int32_t>(u32(addr));
    }
};

struct MarginSprite {
    int sx = 0;         // native-relative X (may be < 0 or >= 240)
    int sy = 0;         // screen Y
    int size = 0;       // 8, 16, 32, or 64
    std::uint8_t priority = 1;
    std::uint8_t order = 64;
    bool hflip = false;
    const std::uint8_t* tiles_4bpp = nullptr;
    std::size_t tiles_bytes = 0;
    std::array<std::uint16_t, 16> palette{};
};

struct FrameState {
    bool active = false;
    bool paused = false;
    bool bg2_verified = false;
    bool bg3_verified = false;

    std::uint32_t view_width = 240;
    std::uint32_t view_height = 160;
    int native_left = 0;
    int extra_top = 0;
    int extra_bottom = 0;

    std::uint32_t level_id = 0;
    int map_w = 0;
    int map_h = 0;
    int super_w = 0;

    int bg2_cam_x = 0;
    int bg2_cam_y = 0;
    int bg3_cam_x = 0;
    int bg3_cam_y = 0;
    std::uint8_t bg2_prio = 1;

    std::uint32_t bg2_super = 0;
    std::uint32_t bg2_metas = 0;
    std::uint32_t bg2_tiles = 0;
    std::uint32_t bg2_gfx = 0;
    std::uint32_t bg2_lut = 0;
    std::uint32_t bg2_lru = 0;

    std::uint32_t bg3_super = 0;
    std::uint32_t bg3_metas = 0;
    std::uint32_t bg3_tiles = 0;

    MemoryView mem;

    // Pre-collected off-screen world sprites visible in the left/right margins.
    std::vector<MarginSprite> margin_sprites;

    // Hardware OAM slots matched to live world actors. Only these may author
    // their native-relative Y and draw into the expanded top margin.
    std::array<bool, 128> oam_world{};

    // Reusable per-scanline margin pixel buffer.
    std::array<gba::WsMarginObjPixel, gba::GbaPpu::kMaxRenderWidth> row_buf{};
};

FrameState g_state;
bool g_last_active = false;

// Non-world scenes (boot logos, menus, cutscenes: bitmap modes or tiled UI
// screens that cannot extend past 240x160) are rendered once at native size
// through a private PPU and stretched to fill the expanded viewport. That
// keeps the viewport full-bleed instead of leaving pillarbox bars around the
// original frame.
// Rasterize a captured native 240x160 draw frame on the CPU using the
// engine's portable hardware primitives. Used only for full-frame fallback
// scenes, where the private fallback PPU has no GPU pixel reader.
bool rasterize_native_frame(const std::shared_ptr<const gba::GbaNativeDrawFrame>& frame,
                            std::vector<std::uint8_t>& out) {
    using Frame = gba::GbaNativeDrawFrame;
    if (!frame) return false;
    const auto& g = frame->geometry();
    if (g.width != 240 || g.height != 160 || g.left != 0 || g.top != 0 || g.scale != 1) return false;
    out.assign(240u * 160u * 3u, 0);
    std::array<std::uint8_t, gba::GbaDrawMemory::kVramBytes> vram{};
    std::uint64_t sequence = 0;
    for (const auto& line : frame->lines()) {
        if (!gba::GbaDrawMemory::apply(line.memory, vram, sequence)) return false;
        const int y = line.native_y;
        if (y < 0 || y >= 160) continue;
        auto io = line.io;
        io[0] = static_cast<std::uint8_t>(line.dispcnt);
        io[1] = static_cast<std::uint8_t>(line.dispcnt >> 8);
        const unsigned display = line.dispcnt;
        const unsigned blend = static_cast<unsigned>(io[0x50] | (io[0x51] << 8));
        gba::NativeRasterMemory memory{io, vram, line.oam, line.palette};

        if (display & 0x80u) {
            std::memset(out.data() + static_cast<std::size_t>(y) * 240u * 3u, 0xFF, 240u * 3u);
            continue;
        }

        std::array<bool, 240> stencil{};
        if (display & 0x8000u) {
            for (unsigned object = 0; object < 128; ++object) {
                const unsigned a0 = line.oam[object * 8] | (unsigned(line.oam[object * 8 + 1]) << 8);
                if (((a0 >> 10) & 3u) != 2u) continue;
                const unsigned a1 = line.oam[object * 8 + 2] | (unsigned(line.oam[object * 8 + 3]) << 8);
                int sx = static_cast<int>(a1 & 511u), sy = static_cast<int>(a0 & 255u);
                if (sx & 256) sx -= 512;
                if (sy >= 160) sy -= 256;
                for (int x = 0; x < 240; ++x) {
                    if (gba::native_object_pixel(memory, object, x, y, sx, sy).valid) stencil[x] = true;
                }
            }
        }

        for (int x = 0; x < 240; ++x) {
            const unsigned control = gba::native_window_control(memory, x, y, stencil[x]);
            const unsigned backdrop = line.palette[0] | (unsigned(line.palette[1]) << 8);
            gba::NativeRasterPixel top{static_cast<std::uint16_t>(backdrop), 0x70000000, 5,
                bool((control & 32u) && (blend & 32u)), bool(blend & 0x2000u), true};
            gba::NativeRasterPixel second;

            for (unsigned layer = 0; layer < 4; ++layer) {
                if (!(control & (1u << layer))) continue;
                auto candidate = gba::native_background_pixel(memory, layer,
                    static_cast<std::int64_t>(x) * 256, static_cast<std::int64_t>(y) * 256,
                    -1, false, nullptr);
                if (!candidate.valid) continue;
                candidate.target1 = candidate.target1 && (control & 32u);
                gba::native_insert_pixel(top, second, candidate);
            }
            if ((display & 0x1000u) && (control & 16u)) {
                for (unsigned object = 0; object < 128; ++object) {
                    const unsigned a0 = line.oam[object * 8] | (unsigned(line.oam[object * 8 + 1]) << 8);
                    const unsigned a1 = line.oam[object * 8 + 2] | (unsigned(line.oam[object * 8 + 3]) << 8);
                    int ox = static_cast<int>(a1 & 511u), oy = static_cast<int>(a0 & 255u);
                    if (ox & 256) ox -= 512;
                    if (oy >= 160) oy -= 256;
                    unsigned mode = 0;
                    auto candidate = gba::native_object_pixel(memory, object, x, y, ox, oy, 256, &mode);
                    if (mode == 2u || !candidate.valid) continue;
                    candidate.target1 = candidate.target1 && (control & 32u);
                    gba::native_insert_pixel(top, second, candidate);
                }
            }
            const std::uint16_t color = gba::native_resolve_pixel(memory, top, second);
            gba::native_write_rgb(color, out.data() + (static_cast<std::size_t>(y) * 240u + x) * 3u);
        }
    }
    return true;
}

gba::GbaPpu& fallback_ppu() {
    static std::unique_ptr<gba::GbaPpu> ppu = [] {
        auto created = std::make_unique<gba::GbaPpu>();
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        created->set_native_draw_enabled(true, rasterize_native_frame);
#endif
        return created;
    }();
    return *ppu;
}
std::array<std::uint8_t, gba::GbaPpu::kFramebufferBytes>& fallback_rgb() {
    static std::array<std::uint8_t, gba::GbaPpu::kFramebufferBytes> rgb{};
    return rgb;
}
std::array<std::uint16_t, gba::GbaPpu::kScreenWidth * gba::GbaPpu::kScreenHeight> g_fallback_555{};
int g_fallback_view_w = 0;
int g_fallback_view_h = 0;
int g_fallback_left = 0;
int g_fallback_top = 0;
bool g_fallback_mode = false;

// Immutable ROM sprite frame decompression cache (keyed by ROM byte offset).
std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> g_sprite_cache;

std::uint16_t read_u16_le(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (unsigned(p[1]) << 8));
}

// Exact port of the game's ARM LZSS decompressor at 0x08000824 (IWRAM 0x03001280).
void decompress_lzss(const std::uint8_t* src, std::size_t comp_size,
                     std::size_t expected_len, std::vector<std::uint8_t>& out) {
    out.clear();
    out.reserve(expected_len);
    std::size_t i = 0;
    std::uint32_t flags = 0;
    std::uint32_t ring_pos = 0xFEEu;
    while (i < comp_size && out.size() < expected_len) {
        if (flags <= 0xFFu) {
            flags = std::uint32_t(src[i++]) | 0xFF00u;
        }
        if (flags & 1u) {
            if (i >= comp_size) break;
            out.push_back(src[i++]);
            ring_pos = (ring_pos + 1u) & 0xFFFu;
        } else {
            if (i + 1u >= comp_size) break;
            const std::uint32_t b0 = src[i++];
            const std::uint32_t b1 = src[i++];
            const std::uint32_t off = b0 | ((b1 & 0xF0u) << 4);
            std::uint32_t dist = (ring_pos - off) & 0xFFFu;
            if (dist == 0) dist = 0x1000u;
            const std::uint32_t len = (b1 & 0x0Fu) + 3u;
            for (std::uint32_t k = 0; k < len && out.size() < expected_len; ++k) {
                const std::uint8_t byte = out.size() < dist ? 0u : out[out.size() - dist];
                out.push_back(byte);
                ring_pos = (ring_pos + 1u) & 0xFFFu;
            }
        }
        flags >>= 1;
    }
}

const std::uint8_t* resolve_sprite_frame(const MemoryView& mem,
                                         std::uint32_t nt_base,
                                         std::uint32_t cs_base,
                                         std::uint32_t rp_base,
                                         std::uint32_t frame_id,
                                         std::size_t* out_bytes) {
    if (frame_id >= 4096u) return nullptr;
    const std::uint16_t num_tiles = mem.u16(nt_base + frame_id * 2u);
    const std::uint16_t comp_size = mem.u16(cs_base + frame_id * 2u);
    const std::uint32_t rom_ptr = mem.u32(rp_base + frame_id * 4u);
    if (num_tiles == 0 || num_tiles > 64 || comp_size == 0) return nullptr;
    const std::size_t expected = std::size_t(num_tiles) * 32u;
    const auto* src = mem.ptr(rom_ptr, comp_size);
    if (!src) return nullptr;
    if (comp_size == expected) {
        *out_bytes = expected;
        return src;
    }
    auto it = g_sprite_cache.find(rom_ptr);
    if (it == g_sprite_cache.end()) {
        if (g_sprite_cache.size() > 1024) g_sprite_cache.clear();
        std::vector<std::uint8_t> decoded;
        decompress_lzss(src, comp_size, expected, decoded);
        it = g_sprite_cache.emplace(rom_ptr, std::move(decoded)).first;
    }
    if (it->second.size() < expected) return nullptr;
    *out_bytes = it->second.size();
    return it->second.data();
}

bool resolve_actor_palette(const MemoryView& mem, std::int16_t pal_id,
                           std::array<std::uint16_t, 16>& out_pal) {
    if (pal_id < 0) return false;
    if (pal_id <= 4) {
        if (!mem.pal) return false;
        const std::uint8_t* p = mem.pal + 0x200u + std::size_t(pal_id) * 32u;
        for (int i = 0; i < 16; ++i) out_pal[i] = read_u16_le(p + i * 2) & 0x7FFFu;
        return true;
    }
    const std::uint32_t table = mem.u32(kAddrAssetTable);
    if (!table) return false;
    const std::uint32_t entry = table + static_cast<std::uint32_t>(pal_id) * 16u;
    if (!mem.ptr(entry, 16)) return false;
    const std::uint32_t rel = mem.u32(entry + 8u);
    const std::uint32_t data_addr = table + rel - 4u;
    const auto* p = mem.ptr(data_addr, 32);
    if (!p) return false;
    for (int i = 0; i < 16; ++i) out_pal[i] = read_u16_le(p + i * 2) & 0x7FFFu;
    return true;
}

void collect_margin_sprites(FrameState& st) {
    st.margin_sprites.clear();
    if (st.level_id == 30) return;  // Title screen uses static OAM

    const auto& mem = st.mem;
    const std::uint32_t nt_base = mem.u32(kAddrObjNumTiles);
    const std::uint32_t cs_base = mem.u32(kAddrObjCompSize);
    const std::uint32_t rp_base = mem.u32(kAddrObjRomPtrs);
    const std::uint32_t mgr = mem.u32(kAddrObjMgrPtr);
    if (!nt_base || !cs_base || !rp_base || !mgr) return;

    const std::uint8_t world_id = mem.u8(kAddrWorldId);
    if (world_id >= 6) return;
    const auto& tables = kWorldActorTables[world_id];

    const int count = mem.s16(mgr + 0x06u);
    const std::uint32_t array_base = mem.u32(mgr + 0x20u);
    if (count <= 0 || count > 512 || !array_base ||
        !mem.ptr(array_base, static_cast<std::size_t>(count) * 64u)) {
        return;
    }

    const int vis_left = -st.native_left;
    const int vis_right = static_cast<int>(st.view_width) - st.native_left;
    const int vis_top = -st.extra_top;
    const int vis_bottom = 160 + st.extra_bottom;

    // World sprite parts visible in the expanded viewport. Hardware OAM slots
    // matching these are authorized to keep drawing above the native top edge.
    struct WorldPart { int sx, sy, size; };
    std::vector<WorldPart> world_parts;
    auto note_part = [&](int sx, int sy, int size) {
        if (sx < vis_right && sx + size > vis_left &&
            sy < vis_bottom && sy + size > vis_top) {
            world_parts.push_back({sx, sy, size});
        }
    };

    // 1) Main contiguous actor array (0x080141AC..0x0801463A).
    for (int i = 0; i < count; ++i) {
        const std::uint32_t actor = array_base + static_cast<std::uint32_t>(i) * 64u;
        const std::uint32_t flags = mem.u32(actor + 0x34u);
        if (flags & 0x0200u) continue;  // hidden / collected / dead

        const int type = mem.s16(actor + 0x0Cu);
        if (type <= 4 || type == 0x46 || type >= 256) continue;
        const std::uint8_t subtype = mem.u8(actor + 0x2Au);
        if (subtype == 0x1Du) continue;  // invisible trigger box

        const int sz = mem.s16(actor + 0x30u);
        if (sz != 8 && sz != 16 && sz != 32 && sz != 64) continue;

        const int num_parts = static_cast<int>(mem.u32(tables.v_parts_table + static_cast<std::uint32_t>(type) * 4u));
        if (num_parts <= 0 || num_parts > 4) continue;

        const int wx = mem.s16(actor + 0x22u);
        const int wy = mem.s16(actor + 0x24u);
        const int sx = wx - st.bg2_cam_x;
        const int sy = wy - st.bg2_cam_y;

        // Must be visible in the expanded viewport. Sprites that overlap the
        // native [0,240)x[0,160) box are already emitted to hardware OAM by the
        // guest, and since g_ws_obj_native_clip == 0 the OAM pass draws their
        // protruding pixels into the margins (with authored Y for the top/bottom
        // edges). Only actors the guest culled completely along an axis are
        // recreated here.
        const bool single_part_flag = (flags & 0x40000u) != 0;
        const int span_parts = single_part_flag ? 1 : num_parts;
        const int total_h = span_parts * sz;
        if (sx >= vis_right || sx + sz <= vis_left) continue;
        if (sy >= vis_bottom || sy + total_h <= vis_top) continue;
        for (int p = 0; p < span_parts; ++p) note_part(sx, sy + p * sz, sz);
        const bool guest_culled_x = (sx >= 240) || (sx + sz <= 0);
        const bool guest_culled_y = (sy >= 160) || (sy + total_h <= 0);
        if (!guest_culled_x && !guest_culled_y) continue;

        const std::int16_t pal_id = mem.s16(actor + 0x0Au);
        std::array<std::uint16_t, 16> palette{};
        if (!resolve_actor_palette(mem, pal_id, palette)) continue;

        int prio = static_cast<int>(mem.u32(tables.prio_table + static_cast<std::uint32_t>(type) * 4u));
        if (prio < 0) prio = 0;
        if (prio > 3) prio = 3;

        const std::uint32_t sheet = mem.u32(actor + 0x3Cu);
        const std::uint32_t anim = mem.u32(actor + 0x38u) >> 4;
        const bool hflip = (flags & 1u) != 0;

        for (int p = 0; p < num_parts; ++p) {
            if (single_part_flag && p > 0) break;
            const int part_sy = sy + p * sz;
            if (part_sy >= vis_bottom || part_sy + sz <= vis_top) continue;
            const std::uint32_t fid = single_part_flag
                ? (sheet + anim)
                : (sheet + anim * static_cast<std::uint32_t>(num_parts) + static_cast<std::uint32_t>(p));
            std::size_t bytes = 0;
            const auto* tiles = resolve_sprite_frame(mem, nt_base, cs_base, rp_base, fid, &bytes);
            if (!tiles) continue;
            const std::size_t needed = static_cast<std::size_t>((sz / 8) * (sz / 8)) * 32u;
            if (bytes < needed) continue;

            MarginSprite ms;
            ms.sx = sx;
            ms.sy = part_sy;
            ms.size = sz;
            ms.priority = static_cast<std::uint8_t>(prio);
            ms.order = static_cast<std::uint8_t>(64 + (i & 63));
            ms.hflip = hflip;
            ms.tiles_4bpp = tiles;
            ms.tiles_bytes = bytes;
            ms.palette = palette;
            st.margin_sprites.push_back(ms);
        }
    }

    // 2) 3x3 Boss actors (list head 0x03005218, type == 0x46, 0x08013EF6..0x08014186).
    std::uint32_t boss = mem.u32(kAddrBossListHead);
    for (int guard = 0; boss && guard < 16; ++guard) {
        if (!mem.ptr(boss, 64)) break;
        const std::uint32_t next = mem.u32(boss + 0x04u);
        const std::uint32_t flags = mem.u32(boss + 0x34u);
        const int type = mem.s16(boss + 0x0Cu);
        if (type == 0x46 && !(flags & 0x0200u)) {
            const int sz = mem.s16(boss + 0x30u);
            const int wx = mem.s16(boss + 0x22u);
            const int wy = mem.s16(boss + 0x24u);
            const int sx = wx - st.bg2_cam_x;
            const int sy = wy - st.bg2_cam_y;
            if ((sz == 16 || sz == 32 || sz == 64) &&
                sx < vis_right && sx + 3 * sz > vis_left &&
                sy < vis_bottom && sy + 3 * sz > vis_top &&
                (sx >= 240 || sx + 3 * sz <= 0 || sy >= 160 || sy + 3 * sz <= 0)) {
                std::array<std::uint16_t, 16> palette{};
                if (resolve_actor_palette(mem, mem.s16(boss + 0x0Au), palette)) {
                    const std::uint32_t sheet = mem.u32(boss + 0x3Cu);
                    const std::uint32_t anim = mem.u32(boss + 0x38u) >> 4;
                    const bool hflip = (flags & 1u) != 0;
                    for (int row = 0; row < 3; ++row) {
                        for (int col = 0; col < 3; ++col) {
                            const int part_sx = sx + col * sz;
                            const int part_sy = sy + row * sz;
                            if (part_sx >= vis_right || part_sx + sz <= vis_left ||
                                part_sy >= vis_bottom || part_sy + sz <= vis_top) continue;
                            note_part(part_sx, part_sy, sz);
                            const int tile_col = hflip ? (2 - col) : col;
                            const std::uint32_t fid = sheet + anim * 9u +
                                static_cast<std::uint32_t>(row * 3 + tile_col);
                            std::size_t bytes = 0;
                            const auto* tiles = resolve_sprite_frame(mem, nt_base, cs_base, rp_base, fid, &bytes);
                            if (!tiles) continue;
                            MarginSprite ms;
                            ms.sx = part_sx;
                            ms.sy = part_sy;
                            ms.size = sz;
                            ms.priority = 1;
                            ms.order = static_cast<std::uint8_t>(32 + row * 3 + col);
                            ms.hflip = hflip;
                            ms.tiles_4bpp = tiles;
                            ms.tiles_bytes = bytes;
                            ms.palette = palette;
                            st.margin_sprites.push_back(ms);
                        }
                    }
                }
            }
        }
        boss = next;
    }

    // 3) Match hardware OAM entries with visible world actor parts. Raw OAM
    // cannot authorize extra top rows by itself (guest-parked sprites hide
    // there), so only entries whose square size and signed X/Y match a live
    // actor part that actually pokes above the native top edge are enabled.
    st.oam_world.fill(false);
    if (st.extra_top > 0 && st.mem.oam && !world_parts.empty()) {
        for (int idx = 0; idx < 128; ++idx) {
            const std::uint8_t* e = st.mem.oam + static_cast<std::size_t>(idx) * 8u;
            const std::uint16_t a0 = read_u16_le(e);
            const std::uint16_t a1 = read_u16_le(e + 2);
            if ((a0 & 0x0300u) != 0) continue;  // affine/disabled or double-size flag
            if (((a0 >> 10) & 3u) >= 2u) continue;
            if ((a0 >> 14) != 0u) continue;  // world actor parts are square
            int sy = static_cast<int>(a0 & 0xFFu);
            if (sy >= 160) sy -= 256;
            if (sy >= 0 || sy + 64 <= vis_top) continue;
            const int raw_x = static_cast<int>(a1 & 0x1FFu);
            const int sx = (raw_x & 0x100) ? (raw_x - 512) : raw_x;
            const int size = 8 << ((a1 >> 14) & 3u);
            for (const auto& part : world_parts) {
                if (part.sx == sx && part.sy == sy && part.size == size) {
                    st.oam_world[idx] = true;
                    break;
                }
            }
        }
    }
}

bool lookup_bg2_raw_tile(const FrameState& st, int tx, int ty, std::uint16_t* raw_out) {
    if (tx < 0 || tx >= st.map_w || ty < 0 || ty >= st.map_h) return false;
    const int s_idx = (ty >> 2) * st.super_w + (tx >> 2);
    const std::uint16_t sid = st.mem.u16(st.bg2_super + static_cast<std::uint32_t>(s_idx) * 2u);
    const std::uint32_t m_idx = (std::uint32_t(sid) << 2) + ((tx & 3) >> 1) + (ty & 2);
    const std::uint16_t mid = st.mem.u16(st.bg2_metas + m_idx * 2u);
    const std::uint32_t t_idx = (std::uint32_t(mid) << 2) + (tx & 1) + ((ty & 1) << 1);
    *raw_out = st.mem.u16(st.bg2_tiles + t_idx * 2u);
    return true;
}

bool lookup_bg2_vram_slot(const FrameState& st, std::uint16_t raw_tile, std::uint16_t* slot_out) {
    if (raw_tile == 0) {
        *slot_out = 0;
        return true;
    }
    const std::uint16_t slot = st.mem.u16(st.bg2_lut + std::uint32_t(raw_tile) * 2u);
    if (slot == 0 || slot >= 512) return false;
    const std::uint32_t owner = st.mem.u32(st.bg2_lru + std::uint32_t(slot) * 16u + 8u);
    if (owner != raw_tile) return false;
    *slot_out = slot;
    return true;
}

// Flat single-palette-index tiles are the level's fill/void backdrop (often
// an opaque frame-wide fill rectangle around rooms). Empty map cells and
// these solid fill tiles carry no room structure, so room bounds are derived
// from columns containing authored tile artwork.
bool bg2_tile_is_flat_fill(const FrameState& st, std::uint16_t raw_tile) {
    if (raw_tile == 0) return true;
    struct Cache {
        std::uint32_t gfx = 0;
        std::uint32_t rom_size = 0;
        std::unordered_map<std::uint16_t, bool> flat;
    };
    static Cache cache;
    if (cache.gfx != st.bg2_gfx || cache.rom_size != st.mem.rom_size) {
        cache.gfx = st.bg2_gfx;
        cache.rom_size = st.mem.rom_size;
        cache.flat.clear();
    }
    const auto it = cache.flat.find(raw_tile);
    if (it != cache.flat.end()) return it->second;
    const std::uint8_t* tile = st.mem.ptr(
        st.bg2_gfx + static_cast<std::uint32_t>(raw_tile) * 64u, 64);
    bool flat = false;
    if (tile) {
        flat = true;
        for (int i = 1; i < 64; ++i) {
            if (tile[i] != tile[0]) { flat = false; break; }
        }
    }
    cache.flat.emplace(raw_tile, flat);
    return flat;
}

bool lookup_bg3_entry(const FrameState& st, int tx, int ty, std::uint16_t* entry_out) {
    if (tx < 0 || tx >= st.map_w || ty < 0 || ty >= st.map_h) return false;
    const int s_idx = (ty >> 2) * st.super_w + (tx >> 2);
    const std::uint16_t sid = st.mem.u16(st.bg3_super + static_cast<std::uint32_t>(s_idx) * 2u);
    const std::uint32_t m_idx = (std::uint32_t(sid) << 2) + ((tx & 3) >> 1) + (ty & 2);
    const std::uint16_t mid = st.mem.u16(st.bg3_metas + m_idx * 2u);
    const std::uint32_t t_idx = (std::uint32_t(mid) << 2) + (tx & 1) + ((ty & 1) << 1);
    const std::uint16_t raw = st.mem.u16(st.bg3_tiles + t_idx * 2u);
    *entry_out = raw == 0 ? 0u : static_cast<std::uint16_t>(raw - 0x2002u);
    return true;
}

int tilemap_provider(int bg, int hw_x, int screen_y, std::uint16_t* out_entry) {
    const auto& st = g_state;
    if (!st.active) return gba::kWsTilemapUnavailable;

    // BG0/BG1 are screen-space UI layers; ui_bg_xy_provider keeps their
    // native 240x160 canvas centered and suppresses them outside it.
    if (bg < 2) return gba::kWsTilemapUnavailable;

    if (bg == 2 && st.bg2_verified) {
        const int wx = st.bg2_cam_x + hw_x;
        const int wy = st.bg2_cam_y + screen_y;
        const int tx = wx >> 3;
        const int ty = wy >> 3;
        std::uint16_t raw = 0;
        if (!lookup_bg2_raw_tile(st, tx, ty, &raw)) return gba::kWsTilemapUnavailable;
        if (raw == 0) {
            *out_entry = 0;
            return gba::kWsTilemapReplace;
        }
        std::uint16_t slot = 0;
        if (lookup_bg2_vram_slot(st, raw, &slot)) {
            *out_entry = slot;
            return gba::kWsTilemapReplace;
        }
        return gba::kWsTilemapUnavailable;
    }

    if (bg == 3 && st.bg3_verified) {
        const int wx = st.bg3_cam_x + hw_x;
        const int wy = st.bg3_cam_y + screen_y;
        const int tx = wx >> 3;
        const int ty = wy >> 3;
        std::uint16_t entry = 0;
        if (!lookup_bg3_entry(st, tx, ty, &entry)) return gba::kWsTilemapUnavailable;
        *out_entry = entry;
        return gba::kWsTilemapReplace;
    }

    return gba::kWsTilemapUnavailable;
}

// BG0/BG1 are screen-space 240x160 UI layers (dialog box, text, pause menu).
// Keep their native canvas centered in the expanded viewport and suppress
// every sample outside it, so the 256px hardware tile maps never wrap into
// the side margins and the UI stays centered even when native_left is clamped
// near a level edge.
int ui_bg_xy_provider(int bg, int hx, int screen_y, int* out_x, int* out_y) {
    const auto& st = g_state;
    if (!st.active || bg > 1 || !out_x || !out_y) return 0;
    const int centered_left = static_cast<int>((st.view_width - 240u) / 2u);
    const int source_x = hx + st.native_left - centered_left;
    if (screen_y < 0 || screen_y >= 160 || source_x < 0 || source_x >= 240) return -1;
    if (source_x == hx) return 0;
    *out_x = source_x;
    *out_y = screen_y;
    return 1;
}

const gba::WsMarginObjPixel* margin_pixel_provider(int screen_y, int* hardware_left, int* width) {
    auto& st = g_state;
    if (!st.active || !st.bg2_verified) return nullptr;
    if (screen_y < -st.extra_top || screen_y >= 160 + st.extra_bottom) return nullptr;
    if (!st.mem.pal || !st.mem.rom) return nullptr;

    const int left = -st.native_left;
    const int count = static_cast<int>(st.view_width);
    if (count < 240 || count > static_cast<int>(gba::GbaPpu::kMaxRenderWidth)) return nullptr;
    const bool native_row = screen_y >= 0 && screen_y < 160;
    if (native_row && count == 240) return nullptr;

    for (int i = 0; i < count; ++i) {
        st.row_buf[i] = gba::WsMarginObjPixel{};
    }

    const int wy = st.bg2_cam_y + screen_y;
    const int ty = wy >> 3;
    const int py = wy & 7;
    const std::uint8_t off_vram_prio = st.bg2_prio < 3 ? static_cast<std::uint8_t>(st.bg2_prio + 1) : 3;
    const std::uint8_t off_vram_order = st.bg2_prio < 3 ? 0 : 127;

    // 1) Fill off-VRAM BG2 tiles from the uncompressed 8bpp ROM tileset.
    int last_tx = -999999;
    bool tile_needs_rom = false;
    const std::uint8_t* tile_row_ptr = nullptr;

    for (int i = 0; i < count; ++i) {
        const int hx = left + i;
        if (native_row && hx >= 0 && hx < 240) continue;
        const int wx = st.bg2_cam_x + hx;
        if (wx < 0) continue;
        const int tx = wx >> 3;
        if (tx != last_tx) {
            last_tx = tx;
            tile_needs_rom = false;
            tile_row_ptr = nullptr;
            std::uint16_t raw = 0;
            if (lookup_bg2_raw_tile(st, tx, ty, &raw) && raw != 0) {
                std::uint16_t slot = 0;
                if (!lookup_bg2_vram_slot(st, raw, &slot)) {
                    const std::uint32_t addr = st.bg2_gfx + std::uint32_t(raw) * 64u + std::uint32_t(py) * 8u;
                    tile_row_ptr = st.mem.ptr(addr, 8);
                    tile_needs_rom = (tile_row_ptr != nullptr);
                }
            }
        }
        if (!tile_needs_rom) continue;
        const std::uint8_t pal_idx = tile_row_ptr[wx & 7];
        if (pal_idx == 0) continue;
        const std::uint16_t color = read_u16_le(st.mem.pal + std::size_t(pal_idx) * 2u) & 0x7FFFu;
        st.row_buf[i] = {color, off_vram_prio, off_vram_order, false};
    }

    // 2) Composite off-screen world actors into the margins on top of off-VRAM BG2.
    for (const auto& sp : st.margin_sprites) {
        if (screen_y < sp.sy || screen_y >= sp.sy + sp.size) continue;
        const int row_y = screen_y - sp.sy;
        const int tiles_w = sp.size >> 3;
        const int tile_y = row_y >> 3;
        const int py_tile = row_y & 7;

        const int x0 = std::max(0, sp.sx - left);
        const int x1 = std::min(count, sp.sx + sp.size - left);
        for (int i = x0; i < x1; ++i) {
            const int hx = left + i;
            if (native_row && hx >= 0 && hx < 240) continue;
            const int local_x = hx - sp.sx;
            const int tex_x = sp.hflip ? (sp.size - 1 - local_x) : local_x;
            const int tile_x = tex_x >> 3;
            const int px_tile = tex_x & 7;
            const std::size_t tile_idx = static_cast<std::size_t>(tile_y * tiles_w + tile_x);
            const std::size_t byte_off = tile_idx * 32u + static_cast<std::size_t>(py_tile) * 4u + static_cast<std::size_t>(px_tile >> 1);
            if (byte_off >= sp.tiles_bytes) continue;
            const std::uint8_t packed = sp.tiles_4bpp[byte_off];
            const std::uint8_t idx = (px_tile & 1) ? (packed >> 4) : (packed & 0x0Fu);
            if (idx == 0) continue;

            const auto& cur = st.row_buf[i];
            const int new_key = int(sp.priority) * 256 + int(sp.order);
            const int cur_key = (cur.color & 0x8000u) ? 0x7FFFFFFF : (int(cur.priority) * 256 + int(cur.order));
            if (new_key < cur_key) {
                st.row_buf[i] = {sp.palette[idx], sp.priority, sp.order, false};
            }
        }
    }

    *hardware_left = left;
    *width = count;
    return st.row_buf.data();
}

int obj_attr_x_provider(int /*oam_index*/, std::uint16_t attr0,
                        std::uint16_t attr1, std::uint16_t attr2, int* out_x) {
    const auto& st = g_state;
    if (!st.active) return 0;

    const int prio = (attr2 >> 10) & 3;
    const int raw_x = attr1 & 0x1FF;
    const int signed_x = (raw_x & 0x100) ? (raw_x - 512) : raw_x;
    int sy = attr0 & 0xFF;
    if (sy >= 160) sy -= 256;

    if (prio == 0) {
        if (raw_x >= 240 && raw_x < 448) {
            *out_x = -2048;
            return 1;
        }
        // Top-left HUD (Rayman portrait, lives, health bar): anchor to left edge.
        if (sy >= 0 && sy < 48 && signed_x >= 0 && signed_x < 104 && st.level_id != 30) {
            *out_x = signed_x - st.native_left;
            return 1;
        }
        // Top-right HUD (Lums/Cages counters): anchor to right edge.
        if (sy >= 0 && sy < 48 && signed_x >= 136 && signed_x < 240 && st.level_id != 30) {
            const int right_shift = static_cast<int>(st.view_width) - 240 - st.native_left;
            *out_x = signed_x + right_shift;
            return 1;
        }
        // Pause menu overlay: center the pause box/items in the expanded view
        // without moving the pinned HUD corners.
        if (st.paused && st.level_id != 30) {
            const int centered_left = static_cast<int>((st.view_width - 240) / 2);
            *out_x = signed_x + (centered_left - st.native_left);
            return 1;
        }
        // Bottom dialog box (y >= 112): keep centered within the widescreen canvas.
        if (sy >= 112 && st.level_id != 30) {
            const int centered_left = static_cast<int>((st.view_width - 240) / 2);
            *out_x = signed_x + (centered_left - st.native_left);
            return 1;
        }
    }
    return 0;
}

int obj_attr_y_provider(int oam_index, std::uint16_t attr0, std::uint16_t attr1,
                        std::uint16_t attr2, int* out_y) {
    const auto& st = g_state;
    if (!st.active || !out_y) return 0;

    int sy = attr0 & 0xFF;
    if (sy >= 160) sy -= 256;

    // Top HUD sprites (Rayman portrait/lives/health and counters) stay pinned
    // to the top edge of the expanded viewport instead of floating down where
    // the native top used to be. Pause/menu overlays keep native coordinates.
    if (st.extra_top > 0 && st.level_id != 30) {
        const int prio = (attr2 >> 10) & 3;
        const int raw_x = attr1 & 0x1FF;
        const int signed_x = (raw_x & 0x100) ? (raw_x - 512) : raw_x;
        if (prio == 0 && sy >= 0 && sy < 48 &&
            ((signed_x >= 0 && signed_x < 104) ||
             (signed_x >= 136 && signed_x < 240))) {
            *out_y = sy - st.extra_top;
            return 1;
        }
    }

    // Genuine world actor sprites keep their native-relative Y so the part of
    // them above the native top continues seamlessly into the top margin.
    if (oam_index >= 0 && oam_index < static_cast<int>(st.oam_world.size()) &&
        st.oam_world[static_cast<std::size_t>(oam_index)]) {
        *out_y = sy;
        return 1;
    }
    return 0;
}

int ui_pixel_provider(int hx, int y, std::uint16_t* color) {
    if (!g_fallback_mode || !color || g_fallback_view_w <= 0 || g_fallback_view_h <= 0) return 0;
    const int lx = hx + g_fallback_left;
    const int ly = y + g_fallback_top;
    if (lx < 0 || lx >= g_fallback_view_w || ly < 0 || ly >= g_fallback_view_h) return 0;
    const int sx = std::clamp(static_cast<int>((static_cast<long long>(lx) * 240) / g_fallback_view_w), 0, 239);
    const int sy = std::clamp(static_cast<int>((static_cast<long long>(ly) * 160) / g_fallback_view_h), 0, 159);
    *color = g_fallback_555[static_cast<std::size_t>(sy * 240 + sx)];
    return 1;
}

inline int fallback_s16(const std::uint8_t* p) {
    return static_cast<std::int16_t>(static_cast<std::uint16_t>(p[0] | (p[1] << 8)));
}
inline int fallback_ref(const std::uint8_t* p) {
    const int value = (p[0] | (p[1] << 8)) |
        (((p[2] | (p[3] << 8)) & 4095) << 16);
    return value >= 134217728 ? value - 268435456 : value;
}
inline int fallback_floor256(std::int64_t v) {
    return v >= 0 ? static_cast<int>(v >> 8)
                  : -static_cast<int>(((-v) + 255) >> 8);
}

// Fast direct rasterizer for fixed-screen scenes that are stretched to fill
// the modern viewport (bitmap boot logos/cutscenes/title and tiled
// language/title menus). Produces a 240x160 RGB555 native image. Returns
// false for hardware configurations it does not cover so the caller can use
// the generic engine compositor instead.
bool render_fallback_fast(const std::uint8_t* io, const std::uint8_t* vram,
                          const std::uint8_t* oam, const std::uint8_t* pal,
                          std::uint16_t* out) {
    const unsigned disp = read_u16_le(io);
    if (disp & 0x80u) {
        std::fill(out, out + 240 * 160, static_cast<std::uint16_t>(0x7FFFu));
        return true;
    }
    if (disp & 0xE000u) return false;  // hardware windows
    const unsigned mode = disp & 7u;
    if (mode != 0u && (mode < 3u || mode > 5u)) return false;
    const bool mosaic_active = (read_u16_le(io + 0x4C) & 0xFFFFu) != 0;
    if (mode == 0u) {
        for (unsigned bg = 0; bg < 4; ++bg) {
            if (mosaic_active && (disp & (0x100u << bg)) &&
                (read_u16_le(io + 8 + bg * 2) & 64u)) return false;
        }
    } else if (mosaic_active && (disp & 0x0400u) && (read_u16_le(io + 0x0C) & 64u)) {
        return false;
    }
    if (mosaic_active && (disp & 0x1000u)) {
        for (unsigned i = 0; i < 128; ++i) {
            const unsigned a0 = read_u16_le(oam + i * 8);
            if ((a0 & 0x1000u) && ((a0 >> 8) & 3u) != 2u && (a0 >> 14) != 3u)
                return false;  // OBJ mosaic
        }
    }

    struct Cand {
        std::uint16_t color;
        int key;
        unsigned layer;
        bool t1, t2, valid, semi;
    };
    auto insert = [](Cand& top, Cand& second, const Cand& c) {
        if (!c.valid) return;
        if (c.layer == 4 && top.layer == 4) {
            if (c.key < top.key) top = c;
            return;
        }
        if (c.key < top.key) { second = top; top = c; }
        else if (c.key < second.key) second = c;
    };

    const unsigned bld = read_u16_le(io + 0x50);
    const unsigned alpha = read_u16_le(io + 0x52);
    const unsigned evy = io[0x54] & 31u;
    const unsigned effect = (bld >> 6) & 3u;
    const std::uint16_t backdrop = read_u16_le(pal);
    const gba::NativeRasterMemory memory{
        std::span<const std::uint8_t>(io, 0x60),
        std::span<const std::uint8_t>(vram, 0x18000),
        std::span<const std::uint8_t>(oam, 1024),
        std::span<const std::uint8_t>(pal, 1024)};

    struct BgLayerRow {
        bool enabled = false;
        int character = 0;
        unsigned hmask = 0x1FF, size_w = 256, size_h = 256;
        int scrollx = 0;
        int maprow = 0;
        int py = 0;
        bool color256 = false;
        unsigned key = 0;
        bool t1 = false, t2 = false;
    };
    std::array<BgLayerRow, 4> bgrows{};
    if (mode == 0u) {
        for (unsigned bg = 0; bg < 4; ++bg) {
            BgLayerRow& r = bgrows[bg];
            r.enabled = (disp & (0x100u << bg)) != 0;
            if (!r.enabled) continue;
            const unsigned cnt = read_u16_le(io + 8 + bg * 2);
            r.character = static_cast<int>(((cnt >> 2) & 3u) * 16384u);
            const unsigned screen = ((cnt >> 8) & 31u) * 2048u;
            const unsigned sz = (cnt >> 14) & 3u;
            r.size_w = (sz & 1u) ? 512u : 256u;
            r.size_h = (sz & 2u) ? 512u : 256u;
            r.hmask = r.size_w - 1u;
            r.scrollx = static_cast<int>(read_u16_le(io + 16 + bg * 4) & 511u);
            const unsigned ty = (static_cast<unsigned>(0) +
                (read_u16_le(io + 18 + bg * 4) & 511u)) & (r.size_h - 1u);
            r.py = static_cast<int>(ty & 7u);
            const unsigned cy = ty >> 3;
            r.maprow = static_cast<int>(screen +
                ((cy >> 5) * (r.size_w >> 8)) * 2048u + ((cy & 31u) * 32u) * 2u);
            r.color256 = (cnt & 128u) != 0;
            r.key = (cnt & 3u) * 256u + 128u + bg;
            r.t1 = (bld & (1u << bg)) != 0;
            r.t2 = (bld & (0x100u << bg)) != 0;
        }
    }

    struct ObjRow { std::int16_t color; std::int16_t key; std::uint8_t semi; std::uint8_t valid; };
    std::array<ObjRow, 240> objrow{};
    const bool obj_enabled = (disp & 0x1000u) != 0;

    for (int y = 0; y < 160; ++y) {
        if (mode == 0u) {
            for (unsigned bg = 0; bg < 4; ++bg) {
                BgLayerRow& r = bgrows[bg];
                if (!r.enabled) continue;
                const unsigned ty = (static_cast<unsigned>(y) +
                    (read_u16_le(io + 18 + bg * 4) & 511u)) & (r.size_h - 1u);
                r.py = static_cast<int>(ty & 7u);
                const unsigned cy = ty >> 3;
                const unsigned screen = ((read_u16_le(io + 8 + bg * 2) >> 8) & 31u) * 2048u;
                r.maprow = static_cast<int>(screen +
                    ((cy >> 5) * (r.size_w >> 8)) * 2048u + ((cy & 31u) * 32u) * 2u);
            }
        }

        if (obj_enabled) {
            for (int x = 0; x < 240; ++x) objrow[x].key = 0x7FFF;
            for (int idx = 0; idx < 128; ++idx) {
                const std::uint8_t* e = oam + idx * 8;
                const unsigned a0 = read_u16_le(e);
                const unsigned omode = (a0 >> 10) & 3u;
                if (omode >= 2u) continue;
                const bool affine = (a0 & 0x100u) != 0;
                if (!affine && (a0 & 0x200u)) continue;
                const unsigned shape = a0 >> 14;
                if (shape == 3u) continue;
                const unsigned a1 = read_u16_le(e + 2);
                const unsigned a2 = read_u16_le(e + 4);
                static constexpr int kDims[3][4][2] = {
                    {{8,8},{16,16},{32,32},{64,64}},
                    {{16,8},{32,8},{32,16},{64,32}},
                    {{8,16},{8,32},{16,32},{32,64}}};
                const unsigned size = a1 >> 14;
                const int w = kDims[shape][size][0];
                const int h = kDims[shape][size][1];
                const int doubled = (affine && (a0 & 0x200u)) ? 2 : 1;
                const int bw = w * doubled, bh = h * doubled;
                int sx = static_cast<int>(a1 & 511u);
                if (sx & 256) sx -= 512;
                int sy = static_cast<int>(a0 & 255u);
                if (sy >= 160) sy -= 256;
                if (y < sy || y >= sy + bh) continue;
                const int x0 = std::max(0, sx);
                const int x1 = std::min(240, sx + bw);
                if (x0 >= x1) continue;
                const int key = static_cast<int>((a2 >> 10) & 3u) * 256 + idx;
                for (int x = x0; x < x1; ++x) {
                    if (key >= objrow[x].key) continue;
                    const auto p = gba::native_object_pixel(memory, idx, x, y, sx, sy);
                    if (!p.valid || p.layer != 4) continue;
                    objrow[x] = {static_cast<std::int16_t>(p.color),
                                 static_cast<std::int16_t>(p.key),
                                 static_cast<std::uint8_t>(p.semi ? 1 : 0), 1};
                }
            }
        }

        // Bitmap row parameters.
        const bool bitmap_bg = (mode >= 3u && mode <= 5u) && (disp & 0x0400u);
        unsigned bitmap_cnt = 0;
        int bm_pa = 0, bm_pb = 0, bm_pc = 0, bm_pd = 0;
        std::int64_t bm_rx = 0, bm_ry = 0;
        int bm_w = 240, bm_h = 160;
        unsigned bm_base = 0;
        if (bitmap_bg) {
            bitmap_cnt = read_u16_le(io + 0x0C);
            bm_pa = fallback_s16(io + 0x20);
            bm_pb = fallback_s16(io + 0x22);
            bm_pc = fallback_s16(io + 0x24);
            bm_pd = fallback_s16(io + 0x26);
            const std::int64_t refx = fallback_ref(io + 0x28);
            const std::int64_t refy = fallback_ref(io + 0x2C);
            bm_rx = refx + static_cast<std::int64_t>(y) * bm_pb;
            bm_ry = refy + static_cast<std::int64_t>(y) * bm_pd;
            bm_w = mode == 5u ? 160 : 240;
            bm_h = mode == 5u ? 128 : 160;
            bm_base = (mode != 3u && (disp & 0x10u)) ? 0xA000u : 0u;
        }
        const unsigned bm_key = (bitmap_cnt & 3u) * 256u + 128u + 2u;
        const bool bm_t1 = (bld & 4u) != 0;
        const bool bm_t2 = (bld & 0x400u) != 0;

        std::uint16_t* row = out + static_cast<std::size_t>(y) * 240u;
        std::int64_t rx = bm_rx, ry = bm_ry;
        for (int x = 0; x < 240; ++x) {
            Cand top{backdrop, 0x70000000, 5u, (bld & 0x20u) != 0, (bld & 0x2000u) != 0, true, false};
            Cand second{0, 0x7FFFFFFF, 5u, false, false, false, false};

            if (mode == 0u) {
                for (unsigned bg = 0; bg < 4; ++bg) {
                    const BgLayerRow& r = bgrows[bg];
                    if (!r.enabled) continue;
                    const unsigned tx = (static_cast<unsigned>(x) + r.scrollx) & r.hmask;
                    const unsigned cx = tx >> 3;
                    const unsigned mapoff = static_cast<unsigned>(r.maprow) +
                        ((cx >> 5) << 11) + ((cx & 31u) << 1);
                    if (mapoff + 1u >= 0x18000u) continue;
                    const unsigned entry = read_u16_le(vram + mapoff);
                    unsigned px = tx & 7u;
                    if (entry & 1024u) px = 7u - px;
                    unsigned py = static_cast<unsigned>(r.py);
                    if (entry & 2048u) py = 7u - py;
                    unsigned off;
                    if (r.color256) {
                        off = static_cast<unsigned>(r.character) +
                            ((entry & 1023u) << 6) + (py << 3) + px;
                    } else {
                        off = static_cast<unsigned>(r.character) +
                            ((entry & 1023u) << 5) + (py << 2) + (px >> 1);
                    }
                    if (off >= 0x18000u) continue;
                    unsigned index = vram[off];
                    if (r.color256) {
                        if (!index) continue;
                    } else {
                        index = (index >> ((px & 1u) * 4u)) & 15u;
                        if (!index) continue;
                        index |= ((entry >> 12) & 15u) << 4;
                    }
                    const std::uint16_t color = read_u16_le(pal + index * 2u);
                    insert(top, second, Cand{color, static_cast<int>(r.key), bg,
                        r.t1, r.t2, true, false});
                }
            } else if (bitmap_bg) {
                const int tx = fallback_floor256(rx);
                const int ty = fallback_floor256(ry);
                rx += bm_pa;
                ry += bm_pc;
                if (tx >= 0 && ty >= 0 && tx < bm_w && ty < bm_h) {
                    const unsigned pos = static_cast<unsigned>(ty * bm_w + tx);
                    if (mode == 4u) {
                        const unsigned off = bm_base + pos;
                        if (off < 0x18000u) {
                            const unsigned index = vram[off];
                            if (index) {
                                const std::uint16_t color = read_u16_le(pal + index * 2u);
                                insert(top, second, Cand{color, static_cast<int>(bm_key), 2u,
                                    bm_t1, bm_t2, true, false});
                            }
                        }
                    } else {
                        const unsigned off = bm_base + pos * 2u;
                        if (off + 1u < 0x18000u) {
                            const std::uint16_t color = read_u16_le(vram + off);
                            insert(top, second, Cand{color, static_cast<int>(bm_key), 2u,
                                bm_t1, bm_t2, true, false});
                        }
                    }
                }
            }

            if (obj_enabled && objrow[x].valid) {
                insert(top, second, Cand{
                    static_cast<std::uint16_t>(objrow[x].color),
                    objrow[x].key, 4u, (bld & 0x10u) != 0, (bld & 0x1000u) != 0,
                    true, objrow[x].semi != 0});
            }

            std::uint16_t result = top.color;
            switch (gba::blend::select(effect, top.t1, top.semi,
                                       second.valid && second.t2)) {
                case gba::blend::Op::Alpha:
                    result = gba::color::blend_alpha_gba555(
                        top.color, second.color, alpha & 31u, (alpha >> 8) & 31u);
                    break;
                case gba::blend::Op::Brighten:
                    result = gba::color::brighten_gba555(top.color, evy);
                    break;
                case gba::blend::Op::Darken:
                    result = gba::color::darken_gba555(top.color, evy);
                    break;
                default: break;
            }
            row[x] = result;
        }
    }
    return true;
}

void render_scaled_fallback(const gbarecomp::ExtendedViewFrameInfo* frame) {
    g_fallback_mode = false;
    auto* bus = gbarecomp::active_bus();
    if (!frame || !frame->io || frame->io_size < 0x56 || !bus) return;
    const auto vram = bus->vram_read_view();
    if (vram.size() < 0x18000u || !vram.data() || !bus->oam_ptr() || !bus->pal_ptr()) return;

    const std::uint16_t dispcnt = read_u16_le(frame->io);
    if (!render_fallback_fast(frame->io, vram.data(), bus->oam_ptr(),
                              bus->pal_ptr(), g_fallback_555.data())) {
        auto& rgb = fallback_rgb();
        fallback_ppu().render(rgb.data(), dispcnt, frame->io, vram.data(),
                              bus->oam_ptr(), bus->pal_ptr());
        for (std::size_t i = 0; i < g_fallback_555.size(); ++i) {
            const std::uint32_t r = rgb[i * 3u + 0u] >> 3;
            const std::uint32_t g = rgb[i * 3u + 1u] >> 3;
            const std::uint32_t b = rgb[i * 3u + 2u] >> 3;
            g_fallback_555[i] = static_cast<std::uint16_t>(r | (g << 5) | (b << 10));
        }
    }
    g_fallback_view_w = static_cast<int>(frame->view_width);
    g_fallback_view_h = static_cast<int>(frame->view_height);
    g_fallback_left = static_cast<int>(frame->extra_left);
    g_fallback_top = static_cast<int>(frame->extra_top);
    g_fallback_mode = true;
}

void enter_scaled_fallback(const gbarecomp::ExtendedViewFrameInfo* frame) {
    g_state.active = false;
    g_state.bg2_verified = false;
    g_state.bg3_verified = false;
    g_state.margin_sprites.clear();
    gba::g_ws_native_view_left = -1;
    // Keep authored-margin mode on (instead of the pillarbox flag) so the
    // private full-frame UI layer can paint every expanded row and column.
    gba::g_ws_pillarbox = 0;
    gba::g_ws_pillarbox_left = 0;
    gba::g_ws_pillarbox_right = 0;
    render_scaled_fallback(frame);
}

bool verify_bg2_against_vram(const FrameState& st, std::uint16_t bg2cnt) {
    const std::uint32_t screen_base = ((bg2cnt >> 8) & 0x1Fu) * 0x800u;
    int compared = 0, matched = 0;
    for (int sy = 8; sy < 152; sy += 24) {
        const int ty = (st.bg2_cam_y + sy) >> 3;
        for (int sx = 8; sx < 232; sx += 32) {
            const int tx = (st.bg2_cam_x + sx) >> 3;
            std::uint16_t raw = 0;
            if (!lookup_bg2_raw_tile(st, tx, ty, &raw)) continue;
            std::uint16_t expected = 0;
            if (!lookup_bg2_vram_slot(st, raw, &expected)) continue;
            const std::uint32_t vram_off = screen_base +
                ((static_cast<std::uint32_t>(ty) & 31u) * 32u +
                 (static_cast<std::uint32_t>(tx) & 31u)) * 2u;
            if (vram_off + 2u > 96u * 1024u) continue;
            const std::uint16_t actual = read_u16_le(st.mem.vram + vram_off);
            ++compared;
            if (actual == expected) ++matched;
        }
    }
    return compared >= 16 && matched * 10 >= compared * 9;
}

bool verify_bg3_against_vram(const FrameState& st, std::uint16_t bg3cnt) {
    const std::uint32_t screen_base = ((bg3cnt >> 8) & 0x1Fu) * 0x800u;
    int compared = 0, matched = 0;
    for (int sy = 8; sy < 152; sy += 24) {
        const int ty = (st.bg3_cam_y + sy) >> 3;
        for (int sx = 8; sx < 232; sx += 32) {
            const int tx = (st.bg3_cam_x + sx) >> 3;
            std::uint16_t expected = 0;
            if (!lookup_bg3_entry(st, tx, ty, &expected)) continue;
            const std::uint32_t vram_off = screen_base +
                ((static_cast<std::uint32_t>(ty) & 31u) * 32u +
                 (static_cast<std::uint32_t>(tx) & 31u)) * 2u;
            if (vram_off + 2u > 96u * 1024u) continue;
            const std::uint16_t actual = read_u16_le(st.mem.vram + vram_off);
            ++compared;
            if (actual == expected) ++matched;
        }
    }
    return compared >= 16 && matched * 10 >= compared * 9;
}

void set_pillarboxed() {
    g_fallback_mode = false;
    g_state.active = false;
    g_state.bg2_verified = false;
    g_state.bg3_verified = false;
    g_state.margin_sprites.clear();
    gba::g_ws_native_view_left = -1;
    gba::g_ws_pillarbox = 1;
    gba::g_ws_pillarbox_left = 0;
    gba::g_ws_pillarbox_right = 0;
}

void set_geometry(gbarecomp::ViewGeometry* g, std::uint32_t width,
                  std::uint32_t height) {
    width = std::clamp<std::uint32_t>(width, 240u, kMaxWidescreenWidth);
    height = std::clamp<std::uint32_t>(height, 160u, kMaxWidescreenHeight);
    const std::uint32_t extra_w = width - 240u;
    const std::uint32_t extra_h = height - 160u;
    g->width = width;
    g->height = height;
    g->extra_left = extra_w / 2u;
    g->extra_right = extra_w - g->extra_left;
    // Vertical growth is upward only: the native 240x160 frame sits at the
    // bottom of the expanded view.
    g->extra_top = extra_h;
    g->extra_bottom = 0;
}
}  // namespace

void adapt_view_geometry(gbarecomp::ViewGeometry* geometry,
                         int drawable_width, int drawable_height) {
    if (!geometry) return;

    if (drawable_width <= 0 || drawable_height <= 0) {
        // Fixed/startup request: --view-width carries the preset width. Map
        // the launcher presets and the legacy 16:9/21:9/32:9 widths to their
        // all-around expanded logical sizes.
        const std::uint32_t requested = geometry->width;
        std::uint32_t width = requested;
        std::uint32_t height = 160;
        switch (requested) {
            case 240: width = 240; height = 160; break;
            case 284: case 480: width = 480; height = 270; break;
            case 373: case 560: width = 560; height = 240; break;
            case 569: case 640: width = 640; height = 180; break;
            default:
                if (requested > 240) {
                    // Round to the nearest 16:9 logical height within the
                    // vertical budget.
                    height = (requested * 9u + 8u) / 16u;
                }
                break;
        }
        set_geometry(geometry, width, height);
        return;
    }

    // Live drawable: fill the window aspect without bars while keeping a
    // 16:9 baseline of 480x270 (constant logical area). Wider windows grow
    // sideways up to 640 logical px and become shorter; narrower windows
    // keep 270 lines and shrink horizontally (or become taller in portrait).
    const double aspect = static_cast<double>(drawable_width) /
                          static_cast<double>(drawable_height);
    constexpr double kBaseArea = 480.0 * 270.0;
    double h = std::sqrt(kBaseArea / aspect);
    double w = h * aspect;
    if (h > 270.0) {
        h = 270.0;
        w = 270.0 * aspect;
    }
    if (w > 640.0) {
        w = 640.0;
        h = 640.0 / aspect;
    }
    if (w < 240.0) {
        w = 240.0;
        h = std::clamp(240.0 / aspect, 160.0, 360.0);
    }
    if (h < 160.0) {
        h = 160.0;
        w = std::clamp(160.0 * aspect, 240.0, 640.0);
    }
    const std::uint32_t width = static_cast<std::uint32_t>(w + 0.5);
    const std::uint32_t height = static_cast<std::uint32_t>(h + 0.5);
    set_geometry(geometry, width, height);
}

void configure_widescreen(gbarecomp::RunOptions& opts) {
    opts.max_view_width = kMaxWidescreenWidth;
    opts.max_resize_view_width = kMaxWidescreenWidth;
    opts.max_resize_view_height = kMaxWidescreenHeight;
    opts.resize_driven_view = true;
    opts.freely_resizable_window = true;
    opts.launcher_expose_widescreen = true;
    opts.launcher_expose_adaptive_view = true;
    opts.widescreen_view_width = kDefaultWidescreenWidth;
    opts.launcher_aspect_labels = kAspectLabels;
    opts.launcher_aspect_view_widths = kAspectWidths;
    opts.launcher_num_aspects = static_cast<int>(sizeof(kAspectWidths) / sizeof(kAspectWidths[0]));
    opts.launcher_default_aspect_index = 1;  // 16:9 (480x270) default
    opts.view_geometry = adapt_view_geometry;
    opts.extended_view_init = install_extended_view;
    opts.extended_view_frame = update_extended_view;
}

void install_extended_view(std::uint32_t /*extra_left*/, std::uint32_t /*extra_right*/) {
    gba::g_ws_tilemap_provider = tilemap_provider;
    gba::g_ws_bg_xy_provider = ui_bg_xy_provider;
    gba::g_ws_bg_xy_provider_layers = 0x3u;  // BG0/BG1 screen-space UI only
    gba::g_ws_obj_margin_provider = margin_pixel_provider;
    gba::g_ws_obj_attr_x_provider = obj_attr_x_provider;
    gba::g_ws_obj_attr_y_provider = obj_attr_y_provider;
    gba::g_ws_ui_pixel_provider = ui_pixel_provider;
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_obj_native_clip = 0;
    gba::g_ws_pillarbox = 1;
    gba::g_ws_native_view_left = -1;
}

void update_extended_view(const gbarecomp::ExtendedViewFrameInfo* frame) {
    if (!frame || !frame->io || frame->io_size < 0x56 ||
        (frame->view_width <= 240 && frame->view_height <= 160)) {
        set_pillarboxed();
        return;
    }

    auto* bus = gbarecomp::active_bus();
    if (!bus) {
        set_pillarboxed();
        return;
    }

    MemoryView mem;
    mem.ewram = bus->ewram_ptr();
    mem.iwram = bus->iwram_ptr();
    mem.rom = bus->rom_ptr();
    mem.rom_size = bus->rom_size();
    mem.vram = bus->vram_read_view().data();
    mem.pal = bus->pal_ptr();
    mem.oam = bus->oam_ptr();

    const std::uint16_t dispcnt = read_u16_le(frame->io + 0x00);
    const std::uint32_t bg_mode = dispcnt & 7u;
    const bool forced_blank = (dispcnt & 0x0080u) != 0;
    const std::uint32_t scene_id = mem.u32(kAddrSceneId);

    if (forced_blank || bg_mode != 0 || scene_id != 29u || !(dispcnt & 0x0400u)) {
        enter_scaled_fallback(frame);
        g_last_active = false;
        return;
    }
    g_fallback_mode = false;

    const int map_w = mem.s32(kAddrMapWidth);
    const int map_h = mem.s32(kAddrMapHeight);
    const int super_w = mem.s32(kAddrSuperWidth);
    if (map_w < 32 || map_w > 2048 || map_h < 20 || map_h > 2048 || super_w != (map_w >> 2)) {
        enter_scaled_fallback(frame);
        return;
    }

    g_fallback_mode = false;

    FrameState next{};
    next.mem = mem;
    next.paused = mem.u8(kAddrPauseFlag) != 0;
    next.view_width = frame->view_width;
    next.view_height = frame->view_height;
    next.extra_top = static_cast<int>(frame->extra_top);
    next.extra_bottom = static_cast<int>(frame->extra_bottom);
    next.level_id = mem.u32(kAddrLevelId);
    next.map_w = map_w;
    next.map_h = map_h;
    next.super_w = super_w;

    next.bg2_super = mem.u32(kAddrBg2SuperPtr);
    next.bg2_tiles = mem.u32(kAddrBg2TilePtr);
    next.bg2_metas = mem.u32(kAddrBg2MetaPtr);
    next.bg2_gfx   = mem.u32(kAddrBg2GfxPtr);
    next.bg2_lut   = mem.u32(kAddrBg2VramLut);
    next.bg2_lru   = mem.u32(kAddrBg2LruBase);

    next.bg3_super = mem.u32(kAddrBg3SuperPtr);
    next.bg3_tiles = mem.u32(kAddrBg3TilePtr);
    next.bg3_metas = mem.u32(kAddrBg3MetaPtr);

    if (!mem.ptr(next.bg2_super, static_cast<std::size_t>(super_w) * 2u) ||
        !mem.ptr(next.bg2_metas, 8) || !mem.ptr(next.bg2_tiles, 8) ||
        !mem.ptr(next.bg2_gfx, 64) || !mem.ptr(next.bg2_lut, 2) ||
        !mem.ptr(next.bg2_lru, 16)) {
        enter_scaled_fallback(frame);
        return;
    }

    const std::uint16_t bg2cnt = read_u16_le(frame->io + 0x0C);
    const std::uint16_t bg3cnt = read_u16_le(frame->io + 0x0E);
    const int bg2hofs = read_u16_le(frame->io + 0x18) & 0x1FF;
    const int bg2vofs = read_u16_le(frame->io + 0x1A) & 0x1FF;
    const int bg3hofs = read_u16_le(frame->io + 0x1C) & 0x1FF;
    const int bg3vofs = read_u16_le(frame->io + 0x1E) & 0x1FF;

    auto resolve_world_axis = [](int approx, int hw_ofs) {
        const int base = (approx & ~255) | (hw_ofs & 255);
        int best = base;
        int best_dist = std::abs(base - approx);
        for (int delta : {-256, 256}) {
            const int cand = base + delta;
            const int dist = std::abs(cand - approx);
            if (dist < best_dist) {
                best = cand;
                best_dist = dist;
            }
        }
        return best;
    };

    const int cam_x = (mem.s32(kAddrCamXFp8) + mem.s32(kAddrShakeXFp8)) >> 8;
    const int cam_y = (mem.s32(kAddrCamYFp8) + mem.s32(kAddrShakeYFp8)) >> 8;
    next.bg2_cam_x = resolve_world_axis(cam_x, bg2hofs);
    next.bg2_cam_y = resolve_world_axis(cam_y, bg2vofs);

    const int bg3_approx_x = (mem.s32(kAddrCamXFp8) + mem.s32(kAddrBg3OffXFp8)) >> 8;
    const int bg3_approx_y = (mem.s32(kAddrCamYFp8) - mem.s32(kAddrBg3OffYFp8)) >> 8;
    next.bg3_cam_x = resolve_world_axis(bg3_approx_x, bg3hofs);
    next.bg3_cam_y = resolve_world_axis(bg3_approx_y, bg3vofs);
    next.bg2_prio = static_cast<std::uint8_t>(bg2cnt & 3u);

    const bool bg2_format_ok = ((bg2cnt & 0x0080u) != 0) && ((bg2cnt >> 14) == 0) &&
                               (((bg2cnt >> 2) & 3u) == 0);
    if (!bg2_format_ok || !verify_bg2_against_vram(next, bg2cnt)) {
        enter_scaled_fallback(frame);
        return;
    }
    next.bg2_verified = true;

    if ((dispcnt & 0x0800u) != 0 && ((bg3cnt >> 14) == 0) &&
        mem.ptr(next.bg3_super, static_cast<std::size_t>(super_w) * 2u) &&
        mem.ptr(next.bg3_metas, 8) && mem.ptr(next.bg3_tiles, 8)) {
        next.bg3_verified = verify_bg3_against_vram(next, bg3cnt);
    }

    // Find the horizontal extent of the authored room around the camera.
    // A widescreen view that reaches past the room's outer wall would only
    // show the level's solid backdrop fill, so keep the expanded view within
    // the room and let the native viewport slide toward the wall instead.
    int room_left_px = 0;
    int room_right_px = map_w * 8;
    if (frame->view_width > 240) {
        const int y0 = std::clamp((next.bg2_cam_y - next.extra_top) >> 3, 0, map_h - 1);
        const int y1 = std::clamp((next.bg2_cam_y + 160 + next.extra_bottom - 1) >> 3, 0, map_h - 1);
        std::vector<std::int8_t> column_content(static_cast<std::size_t>(map_w), -1);
        auto column_has_content = [&](int tx) {
            if (tx < 0 || tx >= map_w) return false;
            if (column_content[static_cast<std::size_t>(tx)] >= 0) {
                return column_content[static_cast<std::size_t>(tx)] != 0;
            }
            bool any = false;
            for (int ty = y0; ty <= y1; ++ty) {
                std::uint16_t raw = 0;
                if (lookup_bg2_raw_tile(next, tx, ty, &raw) && raw != 0 &&
                    !bg2_tile_is_flat_fill(next, raw)) {
                    any = true;
                    break;
                }
            }
            column_content[static_cast<std::size_t>(tx)] = any ? 1 : 0;
            return any;
        };
        const int center_tx = std::clamp((next.bg2_cam_x + 120) >> 3, 0, map_w - 1);
        int seed_tx = -1;
        if (column_has_content(center_tx)) {
            seed_tx = center_tx;
        } else {
            const int view_tx0 = std::clamp(next.bg2_cam_x >> 3, 0, map_w - 1);
            const int view_tx1 = std::clamp((next.bg2_cam_x + 239) >> 3, 0, map_w - 1);
            int best_dist = 1000000;
            for (int tx = view_tx0; tx <= view_tx1; ++tx) {
                if (column_has_content(tx) && std::abs(tx - center_tx) < best_dist) {
                    best_dist = std::abs(tx - center_tx);
                    seed_tx = tx;
                }
            }
        }
        if (seed_tx >= 0) {
            constexpr int kRoomGapColumns = 24;  // 192 px of raw void separates rooms
            int left_tx = seed_tx;
            int void_run = 0;
            for (int tx = seed_tx - 1; tx >= 0; --tx) {
                if (column_has_content(tx)) {
                    left_tx = tx;
                    void_run = 0;
                } else if (++void_run >= kRoomGapColumns) {
                    break;
                }
            }
            int right_tx = seed_tx;
            void_run = 0;
            for (int tx = seed_tx + 1; tx < map_w; ++tx) {
                if (column_has_content(tx)) {
                    right_tx = tx;
                    void_run = 0;
                } else if (++void_run >= kRoomGapColumns) {
                    break;
                }
            }
            room_left_px = left_tx * 8;
            room_right_px = (right_tx + 1) * 8;
        }
    }

    const int room_w_px = room_right_px - room_left_px;
    const int extra_total = static_cast<int>(frame->view_width) - 240;
    const int nominal_left = static_cast<int>(frame->extra_left);
    int native_left = nominal_left;
    if (frame->view_width > 240 && room_w_px > 0) {
        if (room_w_px >= static_cast<int>(frame->view_width)) {
            const int avail_left = std::max(0, next.bg2_cam_x - room_left_px);
            const int avail_right = std::max(0, room_right_px - (next.bg2_cam_x + 240));
            const int min_left = std::max(0, extra_total - avail_right);
            const int max_left = std::min(extra_total, avail_left);
            if (min_left <= max_left) {
                native_left = std::clamp(nominal_left, min_left, max_left);
            }
        } else {
            const int pad = (static_cast<int>(frame->view_width) - room_w_px) / 2;
            native_left = std::clamp(next.bg2_cam_x - room_left_px + pad, 0, extra_total);
        }
    }
    next.native_left = native_left;
    next.active = true;

    collect_margin_sprites(next);

    g_state = std::move(next);
    gba::g_ws_native_view_left = native_left;
    gba::g_ws_pillarbox = 0;
    gba::g_ws_pillarbox_left = 0;
    gba::g_ws_pillarbox_right = 0;

    if (!g_last_active) {
        g_last_active = true;
        std::fprintf(stderr,
            "[rrr:ws] active view=%ux%u lvl=%u map=%dx%d cam=(%d,%d) native_left=%d extra_top=%d bg3=%d margin_sprites=%zu oam_world=%d\n",
            frame->view_width, frame->view_height, g_state.level_id, map_w, map_h,
            g_state.bg2_cam_x, g_state.bg2_cam_y, native_left,
            g_state.extra_top, g_state.bg3_verified ? 1 : 0,
            g_state.margin_sprites.size(),
            static_cast<int>(std::count(g_state.oam_world.begin(), g_state.oam_world.end(), true)));
    }
}

}  // namespace rrr
