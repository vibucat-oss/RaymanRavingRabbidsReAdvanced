#include "widescreen.h"

#include "gba_bus.h"
#include "gba_ppu.h"
#include "runtime.h"
#include "runtime_bus_bridge.h"

#include <algorithm>
#include <array>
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
    "16:9 (284 px)",
    "21:9 (373 px)",
    "32:9 (569 px)",
};
constexpr std::uint16_t kAspectWidths[] = {240, 284, 373, 569};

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
    bool bg0_repeat = false;
    bool bg1_repeat = false;

    std::uint32_t view_width = 240;
    int native_left = 0;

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

    // Reusable per-scanline margin pixel buffer.
    std::array<gba::WsMarginObjPixel, gba::GbaPpu::kMaxRenderWidth> row_buf{};
};

FrameState g_state;
bool g_last_active = false;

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

        // Must be visible in expanded viewport AND outside the native 240px box
        // (sprites overlapping [0, 240) are already emitted to hardware OAM by
        // the guest, and since g_ws_obj_native_clip == 0, hardware OAM already
        // draws their protruding pixels across the seam; we only need actors
        // that were culled by the guest's [0, 240) check: sx >= 240 || sx + sz <= 0!).
        if (sx >= vis_right || sx + sz <= vis_left) continue;
        if (sy >= 160 || sy + num_parts * sz <= 0) continue;
        const bool guest_culled_x = (sx >= 240) || (sx + sz <= 0);
        if (!guest_culled_x) continue;

        const std::int16_t pal_id = mem.s16(actor + 0x0Au);
        std::array<std::uint16_t, 16> palette{};
        if (!resolve_actor_palette(mem, pal_id, palette)) continue;

        int prio = static_cast<int>(mem.u32(tables.prio_table + static_cast<std::uint32_t>(type) * 4u));
        if (prio < 0) prio = 0;
        if (prio > 3) prio = 3;

        const std::uint32_t sheet = mem.u32(actor + 0x3Cu);
        const std::uint32_t anim = mem.u32(actor + 0x38u) >> 4;
        const bool hflip = (flags & 1u) != 0;
        const bool single_part_flag = (flags & 0x40000u) != 0;

        for (int p = 0; p < num_parts; ++p) {
            if (single_part_flag && p > 0) break;
            const int part_sy = sy + p * sz;
            if (part_sy >= 160 || part_sy + sz <= 0) continue;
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
                sy < 160 && sy + 3 * sz > 0 &&
                (sx >= 240 || sx + 3 * sz <= 0)) {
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
                                part_sy >= 160 || part_sy + sz <= 0) continue;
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
    if (screen_y < 0 || screen_y >= 160) return gba::kWsTilemapUnavailable;

    if (bg == 0) return st.bg0_repeat ? gba::kWsTilemapKeepWrapped : gba::kWsTilemapUnavailable;
    if (bg == 1) return st.bg1_repeat ? gba::kWsTilemapKeepWrapped : gba::kWsTilemapUnavailable;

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

const gba::WsMarginObjPixel* margin_pixel_provider(int screen_y, int* hardware_left, int* width) {
    auto& st = g_state;
    if (!st.active || !st.bg2_verified || screen_y < 0 || screen_y >= 160) return nullptr;
    if (!st.mem.pal || !st.mem.rom) return nullptr;

    const int left = -st.native_left;
    const int count = static_cast<int>(st.view_width);
    if (count <= 240 || count > static_cast<int>(gba::GbaPpu::kMaxRenderWidth)) return nullptr;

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
        if (hx >= 0 && hx < 240) continue;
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
            if (hx >= 0 && hx < 240) continue;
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
        // Pause menu overlay: center all prio-0 pause sprites even at level edges.
        if (st.paused && st.level_id != 30) {
            const int centered_left = static_cast<int>((st.view_width - 240) / 2);
            *out_x = signed_x + (centered_left - st.native_left);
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
        // Bottom dialog box (y >= 112): keep centered within the widescreen canvas.
        if (sy >= 112 && st.level_id != 30) {
            const int centered_left = static_cast<int>((st.view_width - 240) / 2);
            *out_x = signed_x + (centered_left - st.native_left);
            return 1;
        }
    }
    return 0;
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
    g_state.active = false;
    g_state.bg2_verified = false;
    g_state.bg3_verified = false;
    g_state.margin_sprites.clear();
    gba::g_ws_native_view_left = -1;
    gba::g_ws_pillarbox = 1;
    gba::g_ws_pillarbox_left = 0;
    gba::g_ws_pillarbox_right = 0;
}

}  // namespace

void configure_widescreen(gbarecomp::RunOptions& opts) {
    opts.max_view_width = kMaxWidescreenWidth;
    opts.max_resize_view_width = kMaxWidescreenWidth;
    opts.resize_driven_view = true;
    opts.freely_resizable_window = true;
    opts.launcher_expose_widescreen = true;
    opts.launcher_expose_adaptive_view = true;
    opts.widescreen_view_width = kDefaultWidescreenWidth;
    opts.launcher_aspect_labels = kAspectLabels;
    opts.launcher_aspect_view_widths = kAspectWidths;
    opts.launcher_num_aspects = static_cast<int>(sizeof(kAspectWidths) / sizeof(kAspectWidths[0]));
    opts.launcher_default_aspect_index = 1;  // 16:9 default
    opts.extended_view_init = install_extended_view;
    opts.extended_view_frame = update_extended_view;
}

void install_extended_view(std::uint32_t /*extra_left*/, std::uint32_t /*extra_right*/) {
    gba::g_ws_tilemap_provider = tilemap_provider;
    gba::g_ws_obj_margin_provider = margin_pixel_provider;
    gba::g_ws_obj_attr_x_provider = obj_attr_x_provider;
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_obj_native_clip = 0;
    gba::g_ws_pillarbox = 1;
    gba::g_ws_native_view_left = -1;
}

void update_extended_view(const gbarecomp::ExtendedViewFrameInfo* frame) {
    if (!frame || frame->view_width <= 240 || !frame->io || frame->io_size < 0x56) {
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
        set_pillarboxed();
        if (g_last_active) {
            g_last_active = false;
            std::fprintf(stderr, "[rrr:ws] pillarbox scene=%u mode=%u dispcnt=0x%04X\n",
                         scene_id, bg_mode, dispcnt);
        }
        return;
    }

    const int map_w = mem.s32(kAddrMapWidth);
    const int map_h = mem.s32(kAddrMapHeight);
    const int super_w = mem.s32(kAddrSuperWidth);
    if (map_w < 32 || map_w > 2048 || map_h < 20 || map_h > 2048 || super_w != (map_w >> 2)) {
        set_pillarboxed();
        return;
    }

    FrameState next{};
    next.mem = mem;
    next.paused = mem.u8(kAddrPauseFlag) != 0;
    next.view_width = frame->view_width;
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
        set_pillarboxed();
        return;
    }

    const std::uint16_t bg0cnt = read_u16_le(frame->io + 0x08);
    const std::uint16_t bg1cnt = read_u16_le(frame->io + 0x0A);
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
        set_pillarboxed();
        return;
    }
    next.bg2_verified = true;

    next.bg0_repeat = ((dispcnt & 0x0100u) != 0) && ((bg0cnt >> 14) == 0);
    next.bg1_repeat = ((dispcnt & 0x0200u) != 0) && ((bg1cnt >> 14) == 0);

    if ((dispcnt & 0x0800u) != 0 && ((bg3cnt >> 14) == 0) &&
        mem.ptr(next.bg3_super, static_cast<std::size_t>(super_w) * 2u) &&
        mem.ptr(next.bg3_metas, 8) && mem.ptr(next.bg3_tiles, 8)) {
        next.bg3_verified = verify_bg3_against_vram(next, bg3cnt);
    }

    const int level_w_px = map_w * 8;
    const int extra_total = static_cast<int>(frame->view_width) - 240;
    const int nominal_left = static_cast<int>(frame->extra_left);
    int native_left = nominal_left;
    if (level_w_px >= static_cast<int>(frame->view_width)) {
        const int avail_left = std::max(0, next.bg2_cam_x);
        const int avail_right = std::max(0, level_w_px - (next.bg2_cam_x + 240));
        const int min_left = std::max(0, extra_total - avail_right);
        const int max_left = std::min(extra_total, avail_left);
        if (min_left <= max_left) {
            native_left = std::clamp(nominal_left, min_left, max_left);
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
            "[rrr:ws] active width=%u lvl=%u map=%dx%d cam=(%d,%d) native_left=%d bg3=%d margin_sprites=%zu\n",
            frame->view_width, g_state.level_id, map_w, map_h,
            g_state.bg2_cam_x, g_state.bg2_cam_y, native_left,
            g_state.bg3_verified ? 1 : 0, g_state.margin_sprites.size());
    }
}

}  // namespace rrr
