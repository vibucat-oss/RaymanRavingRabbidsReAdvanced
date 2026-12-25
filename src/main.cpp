#include "game_entry.h"
#include "widescreen.h"

namespace {

void configure(gbarecomp::RunOptions& opts, bool mobile) {
    (void)mobile;
    // HLE BIOS provides the native firmware services. No BIOS image is needed
    // unless the title is rebuilt as the reference LLE profile.
    opts.bios_free_supported = true;
    opts.builtin_game_name = "Rayman: Raving Rabbids (Europe)";
    opts.builtin_rom_sha1 = "78e51cb33f52ebd17383faf0f153d91e677dcac9";
    // CRC32 of the pinned Europe ROM (same dump the SHA-1 gates on).
    opts.builtin_rom_crc32 = 0x9914DA23u;
    opts.mod_game_id = "rayman-raving-rabbids-eu";
    opts.launcher_region = "EUR";
    opts.launcher_game_config = "game.toml";
    opts.launcher_save_path = "saves/rayman_raving_rabbids_eu.sav";
    rrr::configure_widescreen(opts);
}

}  // namespace

namespace gbarecomp {
GameEntry game_entry() { return {configure, nullptr}; }
}  // namespace gbarecomp
