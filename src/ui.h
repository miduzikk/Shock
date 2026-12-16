#pragma once
struct SDL_Renderer;
struct SDL_Texture;
#include <string>
#include <vector>
#include "vm.h"
#include "parser.h"
#include "vob_parser.h"
#include "spu_parser.h"
#include "video_decoder.h"
#include "audio_decoder.h"
#include "cdg_decoder.h"

class DVD_Drive;
class DVD_Parser;


struct BV_Menu_Entry {
    uint32_t lba;
    VOB_PCI  pci;
    int      vob_width  = 720;
    int      vob_height = 576;
    uint32_t spu_lba    = 0;   // subpicture in this VOBU (0 = none)
    // Contiguous run of VOBUs that share this menu's button layout. The video
    // for the menu plays from run_first_lba up to run_end_lba, then loops.
    uint32_t run_first_lba = 0;
    uint32_t run_end_lba   = 0;   // 0 = until end of file
    uint32_t run_vobus     = 1;
};

struct SPU_Export_Job {
    bool        active = false;
    bool        all = false;
    std::string out_dir;       // for "export all"
    std::string out_file;      // for "export selected"
    uint32_t    single_lba = 0;
    size_t      index = 0;
    size_t      total = 0;
    size_t      done = 0;
    size_t      failed = 0;
};
struct PGC_UI_Entry {
    std::string domain;            // "FirstPlay", "VMGM", "VTSM", "VTST"
    int         title_set;         // 1..N for VTS*, 0 for VMG
    int         lu_index;          // language unit index (-1 if N/A)
    int         pgc_index;         // index within LU / PGCI (0-based)
    uint16_t    language_code;     // 0 if N/A
    bool        is_entry_pgc = false;
    uint8_t     menu_type    = 0;  // VMGM/VTSM menu type
    uint8_t     title_number = 0;  // VTST title number
    PGC         pgc;               // parsed PGC body
};

struct UI_Context {
    bool show_about_window = false;
    bool show_informer_window = false;
    bool show_reg_watcher = false;
    bool should_close = false;

    std::string current_status = "Status: IDLE (No disc loaded)";
    std::string disc_name = "";

    // base resolution
    int target_width = 800;
    int target_height = 600;

    std::vector<std::string> informer_logs;

    // PGC Explorer
    bool show_pgc_explorer = false;
    bool show_vob_informer = false;
    bool show_button_viewer = false;   // Menu Viewer window
    bool bv_dedup = true;
    bool bv_show_hitboxes = true;
    bool bv_show_video = false;         // decode and play menu video background
    SDL_Texture* bv_texture = nullptr;
    int          bv_tex_w = 0;
    int          bv_tex_h = 0;
    int          bv_rendered_menu = -1;
    int          bv_rendered_video = -1;
    std::vector<uint8_t> bv_rgba;

    // Animated menu video playback.
    MPEG_Video_Decoder bv_decoder;
    int      bv_decoder_menu = -1;      // menu index the decoder is positioned for
    double   bv_next_frame_time = 0.0;  // ImGui::GetTime() of the next frame

    // Audio preview.
    bool     bv_show_audio = false;
    MPEG_Audio_Decoder bv_audio;
    int      bv_audio_menu = -1;        // menu index the audio decoder is positioned for
    bool     bv_audio_ok = false;       // current menu actually has an audio stream
    uint32_t bv_audio_dev = 0;          // SDL_AudioDeviceID (0 = not opened)
    SPU_Export_Job spu_export;
    bool show_player_editor = false;
    bool show_enhancements = false;
    bool show_clut_viewer = false;
    bool window_fullscreen = false;
    bool realism_mode = false;   // simulate disc seek/read latency on dumps
    int   enh_mode = 4;          // 0=off, 1=GPU best, 2=bilinear CPU, 3=lanczos CPU, 4=GPU nearest (default)
    float enh_sharpness = 0.35f;
    int   enh_scale = 2;
    bool  pl_enh_dirty = true;
    std::vector<uint8_t> pl_enh_rgba;
    bool pgc_disable_hex = false;
    bool show_uops_viewer = false;
    int  pgc_selected_index = -1;
    std::vector<PGC_UI_Entry> pgc_entries;
    VOB_Stats vob_stats;
    std::vector<BV_Menu_Entry> bv_menus;
    int bv_selected_menu = -1;
    std::string bv_loaded_vob;
    int bv_width  = 720;
    int bv_height = 576;
    std::string vob_loaded_name;
    std::vector<std::string> vob_list_cache;
    int vob_list_selected = 0;
    uint32_t nav_selected_lba = 0xFFFFFFFF;
    VOB_PCI nav_pci;
    VOB_DSI nav_dsi;
    bool nav_parsed_ok = false;
    uint32_t spu_selected_lba = 0xFFFFFFFF;
    SPU       spu_parsed;
    SPU_State spu_state;
    bool      spu_parsed_ok = false;
    SDL_Renderer* sdl_renderer = nullptr;
    SDL_Texture*  spu_texture = nullptr;
    int           spu_tex_w = 0;
    int           spu_tex_h = 0;
    std::vector<uint8_t> spu_rgba;
    int       spu_canvas_w = 720;
    int       spu_canvas_h = 576;

    // TT_SRPT (for Title Uops view and title list)
    TT_SRPT tt_srpt;
    bool    tt_srpt_loaded = false;

    // ---- Player runtime (auto-starts when a disc is mounted) ----
    bool        pl_active = false;
    bool        pl_paused = false;
    bool        pl_show_debug = false;
    bool        pl_audio = true;
    bool        pl_start_from_menu = false;
    std::string pl_domain;         // "FirstPlay", "VMGM", "VTSM", "VTST"
    int         pl_vts = 0;
    int         pl_pgc_index = -1;
    PGC         pl_pgc;
    int         pl_cell = 0;
    int         pl_cell_loops = 0;
    int         pl_title_number = 0;

    // PTT table for the current VTS (used by JumpVTS_PTT / LinkPTTN).
    VTS_PTT_SRPT pl_ptt;
    bool         pl_ptt_loaded = false;
    int          pl_ptt_vts = -1;

    std::string pl_vob;
    uint32_t    pl_vob_start = 0;
    int64_t     pl_cell_start = 0;
    int64_t     pl_cell_end = 0;

    MPEG_Video_Decoder pl_video;
    MPEG_Audio_Decoder pl_audio_dec;
    bool        pl_video_ready = false;
    bool        pl_video_ok = false;      // cell has a decodable video stream
    bool        pl_video_eof = false;     // video stream reached the cell end
    bool        pl_audio_eof = false;     // audio stream reached the cell end
    double      pl_audio_eof_clock = -1.0;
    bool        pl_audio_ready = false;
    int         pl_audio_stream = 0;      // selected audio stream ordinal
    std::string pl_audio_path;
    VOB_Parser*  pl_scanner = nullptr;   // persistent incremental scanner
    uint64_t    pl_audio_queued_total = 0;
    double      pl_audio_base_clock = 0.0;
    int64_t     pl_audio_resync_ptm = -1;  // discard audio until this PTS after a stream switch
    double      pl_cell_duration = 0.0;   // authored cell playback time (seconds)
    double      pl_next_frame_time = 0.0;
    double      pl_frame_interval = 1.0 / 25.0;

    // PTS-based playback clock (handles slideshow-like DVD video such as karaoke).
    double      pl_play_clock = 0.0;
    double      pl_last_real = 0.0;
    double      pl_prev_display_time = 0.0;
    bool        pl_has_pending = false;
    Video_Frame pl_pending;
    double      pl_pending_time = 0.0;
    int64_t     pl_pending_pos = 0;
    int64_t     pl_cur_pos = 0;
    bool        pl_base_pts_set = false;
    int64_t     pl_base_pts = 0;
    int64_t     pl_last_pts = 0;

    // Incremental VOB scan window (avoids scanning huge title VOBs upfront).
    uint32_t    pl_scan_rel = 0;
    uint32_t    pl_scan_end = 0;
    bool        pl_ptm_valid = true;     // NAV presentation times increase monotonically
    uint32_t    pl_last_nav_ptm = 0;

    SDL_Texture* pl_texture = nullptr;
    int          pl_tex_w = 0;
    int          pl_tex_h = 0;
    int          pl_w = 720;
    int          pl_h = 576;
    std::vector<uint8_t> pl_rgba;        // composite (video + subpicture)
    std::vector<uint8_t> pl_video_rgba;  // last decoded video frame
    std::vector<uint8_t> pl_spu_rgba;    // last rendered subpicture overlay

    std::vector<VOB_Nav_Pack_Info>        pl_navs;
    std::vector<VOB_Subpicture_Pack_Info> pl_spus;
    bool        pl_spus_have_pts = false;  // scanned SPUs carry PES PTS
    VOB_PCI     pl_pci;
    bool        pl_has_pci = false;
    uint32_t    pl_nav_lba = 0;
    uint32_t    pl_spu_lba = 0;
    uint32_t    pl_rendered_nav = 0;
    uint32_t    pl_rendered_spu = 0;
    int         pl_rendered_highlight = -1;
    int         pl_rendered_action = -1;
    int         pl_highlight = 0;
    int         pl_action_button = -1;   // button currently actioned (pressed)
    double      pl_action_until = 0.0;   // min time to keep action colors visible
    uint64_t    pl_nav_sig = 0;
    std::string pl_status;

    // Realism mode: medium is a dump (ISO/folder) vs a real optical disc.
    bool        pl_is_dump = false;
    // Deferred navigation used to emulate disc seek/read latency.
    bool        pl_nav_pending = false;
    double      pl_nav_delay_until = 0.0;
    VM_ExecResult pl_pending_nav;

    // ---- CD+G playback -----------------------------------------------------
    bool        cdg_active = false;
    bool        cdg_paused = false;
    bool        cdg_black_transparent = false;
    std::string cdg_path;
    std::string cdg_audio_path;
    CDG_Decoder cdg_decoder;
    MPEG_Audio_Decoder cdg_audio_dec;
    uint32_t    cdg_audio_dev = 0;         // dedicated SDL_AudioDeviceID
    size_t      cdg_audio_queued = 0;      // bytes queued since base
    double      cdg_audio_base = 0.0;      // media time of queued base (sec)
    bool        cdg_audio_eof = false;
    bool        cdg_dirty = true;
    double      cdg_time = 0.0;
    SDL_Texture* cdg_texture = nullptr;
    int         cdg_tex_w = 0;
    int         cdg_tex_h = 0;
    std::vector<uint8_t> cdg_bg_rgba;   // cover-scaled to 288x192
    bool        cdg_has_bg = false;
    std::vector<uint8_t> cdg_rgba;
};

void ui_init(UI_Context& ctx);
void ui_render(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser, DVD_VM& vm);

// Headless smoke test for the player runtime (parses VTSM menus and runs ticks).
bool ui_player_smoke(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser, DVD_VM& vm,
                     const std::string& folder, int frames, std::vector<std::string>& out,
                     int target_vts = 0, int target_pgcn = 0, int target_program = 0,
                     bool preserve_iso = false);

// Test the "open disc" path (parse + player_start) for a VIDEO_TS folder.
bool ui_open_folder_test(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                         DVD_VM& vm, const std::string& folder);
