#include "ui.h"
#include "imgui.h"
#include "drive.h"
#include "parser.h"
#include "vm.h"
#include "png_writer.h"
#include "video_decoder.h"
#include "upscaler.h"
#include "image_loader.h"
#include "portable-file-dialogs.h"
#include <SDL2/SDL.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// Enhancements settings persistence
// ---------------------------------------------------------------------------

static void save_enh_settings(const UI_Context& ctx) {
    std::filesystem::create_directories("saves");
    FILE* f = std::fopen("saves/enhancements.cfg", "w");
    if (!f) return;
    std::fprintf(f, "upscaler3=%d\n", ctx.enh_mode);
    std::fprintf(f, "sharpness=%.3f\n", ctx.enh_sharpness);
    std::fprintf(f, "scale=%d\n", ctx.enh_scale);
    std::fprintf(f, "open=%d\n", ctx.show_enhancements ? 1 : 0);
    std::fprintf(f, "realism=%d\n", ctx.realism_mode ? 1 : 0);
    std::fprintf(f, "cdg_black=%d\n", ctx.cdg_black_transparent ? 1 : 0);
    std::fclose(f);
}

static void load_enh_settings(UI_Context& ctx) {
    FILE* f = std::fopen("saves/enhancements.cfg", "r");
    if (!f) return;
    char line[128];
    bool have_v3 = false;
    int  old_v2 = -1;
    int  old_v1 = -1;
    while (std::fgets(line, sizeof(line), f)) {
        int i = 0;
        float v = 0.0f;
        if (std::sscanf(line, "upscaler3=%d", &i) == 1) {
            ctx.enh_mode = std::clamp(i, 0, 4);
            have_v3 = true;
        }
        else if (std::sscanf(line, "upscaler2=%d", &i) == 1) old_v2 = std::clamp(i, 0, 4);
        else if (std::sscanf(line, "upscaler=%d", &i) == 1) old_v1 = i;
        else if (std::sscanf(line, "sharpness=%f", &v) == 1) ctx.enh_sharpness = std::clamp(v, 0.0f, 1.0f);
        else if (std::sscanf(line, "scale=%d", &i) == 1) ctx.enh_scale = std::clamp(i, 1, 4);
        else if (std::sscanf(line, "open=%d", &i) == 1) ctx.show_enhancements = (i != 0);
        else if (std::sscanf(line, "realism=%d", &i) == 1) ctx.realism_mode = (i != 0);
        else if (std::sscanf(line, "cdg_black=%d", &i) == 1) ctx.cdg_black_transparent = (i != 0);
    }
    std::fclose(f);
    // Migrate older configs. The previous default was mode 1 (hardware/best);
    // route that (and any pre-v1.1 enabled setting) to the new default,
    // Nearest neighbor (4), so the crisp mode is actually the default.
    if (!have_v3) {
        if (old_v2 >= 0) ctx.enh_mode = (old_v2 == 0) ? 0 : (old_v2 == 1 ? 4 : old_v2);
        else if (old_v1 >= 0) ctx.enh_mode = (old_v1 == 0) ? 0 : 4;
    }
}

void ui_init(UI_Context& ctx) {
    ctx.show_about_window = false;
    ctx.show_informer_window = false;
    ctx.show_reg_watcher = false;
    ctx.should_close = false;
    ctx.current_status = "Status: IDLE (No disc loaded)";

    ctx.informer_logs.push_back("Informer subsystem init... OK");

    load_enh_settings(ctx);
}

// ---------------------------------------------------------------------------
// Shared helpers for subpicture rendering / export
// ---------------------------------------------------------------------------

static void resolve_vob_clut(const std::vector<PGC_UI_Entry>& pgc_entries,
                             const std::string& vob_name, uint8_t clut[16][3]) {
    // Grayscale fallback.
    for (int i = 0; i < 16; i++) {
        clut[i][0] = (uint8_t)(32 + i * 12);
        clut[i][1] = 128;
        clut[i][2] = 128;
    }

    int vts_num = 0;
    bool is_menu_vob = false;
    const std::string& n = vob_name;
    if (n.size() >= 10 && n.rfind("VTS_", 0) == 0 &&
        n[4] >= '0' && n[4] <= '9' && n[5] >= '0' && n[5] <= '9') {
        vts_num = (n[4] - '0') * 10 + (n[5] - '0');
        is_menu_vob = (n[6] == '_' && n[7] == '0');
    }

    auto clut_is_nonzero = [](const PGC& p) {
        for (int i = 0; i < 16; i++)
            if (p.clut[i][1] || p.clut[i][2] || p.clut[i][3]) return true;
        return false;
    };
    auto apply_clut = [&](const PGC& p) {
        for (int i = 0; i < 16; i++) {
            // PGC CLUT format is [i][0]=0, [i][1]=Y, [i][2]=Cr, [i][3]=Cb
            clut[i][0] = p.clut[i][1];
            clut[i][1] = p.clut[i][2];
            clut[i][2] = p.clut[i][3];
        }
    };

    const PGC* chosen = nullptr;
    if (vts_num > 0) {
        const char* want_domain = is_menu_vob ? "VTSM" : "VTST";
        for (const auto& pe : pgc_entries) {
            if (pe.title_set == vts_num && pe.domain == want_domain &&
                clut_is_nonzero(pe.pgc)) {
                chosen = &pe.pgc;
                break;
            }
        }
    }
    if (!chosen) {
        for (const auto& pe : pgc_entries) {
            if (clut_is_nonzero(pe.pgc)) { chosen = &pe.pgc; break; }
        }
    }
    if (chosen) apply_clut(*chosen);
}

struct SPU_Render_Output {
    SPU       spu;
    SPU_State state;
    uint8_t   clut[16][3] = {};
    std::vector<uint8_t> rgba;
    int width = 0;
    int height = 0;
};

// Extract + parse one subpicture and render it to RGBA.
// raw == true forces all pixel codes visible (Menu Viewer artwork mode).
static bool build_spu_render(DVD_Drive& drive, const VOB_Stats& stats,
                             const std::vector<PGC_UI_Entry>& pgc_entries,
                             const std::string& vob_name, uint32_t spu_lba,
                             int canvas_w, int canvas_h, bool raw,
                             SPU_Render_Output& out) {
    VOB_Parser vp(drive);
    std::vector<uint8_t> payload;
    if (!vp.extract_subpicture_spu(spu_lba, payload)) return false;
    if (!parse_spu(payload.data(), payload.size(), out.spu, out.state)) return false;

    resolve_vob_clut(pgc_entries, vob_name, out.clut);

    // PCI button highlight (selection scheme clipped to the selected button).
    // nav_pack_details is sorted by LBA, so locate the owning NAV pack in O(log n)
    // instead of scanning every NAV for every subpicture.
    SP_Highlight hl;
    uint32_t nav_lba = 0;
    if (!stats.nav_pack_details.empty()) {
        auto it = std::upper_bound(stats.nav_pack_details.begin(),
                                   stats.nav_pack_details.end(), spu_lba,
            [](uint32_t lba, const VOB_Nav_Pack_Info& n) { return lba < n.lba; });
        if (it != stats.nav_pack_details.begin()) nav_lba = std::prev(it)->lba;
    }
    if (nav_lba != 0) {
        VOB_PCI pci; VOB_DSI dsi;
        if (vp.parse_nav_pack_at(nav_lba, pci, dsi) && pci.btn_ns > 0) {
            int btn_idx = (pci.btn_sn >= 1 && pci.btn_sn <= pci.btn_ns)
                        ? (pci.btn_sn - 1) : 0;
            if (btn_idx < (int)pci.buttons.size()) {
                const VOB_PCI::Button& btn = pci.buttons[btn_idx];
                int coln = btn.btn_coln;
                if (coln >= 1 && coln <= 3) {
                    const uint8_t* s = pci.sl_coli[coln - 1];
                    hl.active = true;
                    hl.x0 = btn.start_x; hl.y0 = btn.start_y;
                    hl.x1 = btn.end_x;   hl.y1 = btn.end_y;
                    hl.colors[3] = (s[0] >> 4) & 0xF;
                    hl.colors[2] = s[0] & 0xF;
                    hl.colors[1] = (s[1] >> 4) & 0xF;
                    hl.colors[0] = s[1] & 0xF;
                    hl.contrasts[3] = (s[2] >> 4) & 0xF;
                    hl.contrasts[2] = s[2] & 0xF;
                    hl.contrasts[1] = (s[3] >> 4) & 0xF;
                    hl.contrasts[0] = s[3] & 0xF;
                }
            }
        }
    }

    out.width = canvas_w;
    out.height = canvas_h;
    out.rgba.assign((size_t)canvas_w * canvas_h * 4, 0);

    if (out.state.width <= 0 || out.state.height <= 0 ||
        out.state.width > 1920 || out.state.height > 1080) {
        return false;
    }

    SPU_State render_state = out.state;
    const SP_Highlight* hl_ptr = nullptr;
    if (raw) {
        render_state.display = true;
        render_state.contrasts[0] = render_state.contrasts[1] = 15;
        render_state.contrasts[2] = render_state.contrasts[3] = 15;
    } else if (hl.active) {
        hl_ptr = &hl;
    }

    render_spu_to_rgba(render_state, out.clut, canvas_w, canvas_h,
                       out.rgba.data(), hl_ptr);
    return true;
}

static void upload_rgba_texture(SDL_Renderer* renderer, SDL_Texture*& tex,
                                int& tex_w, int& tex_h, int w, int h,
                                const uint8_t* rgba) {
    if (!renderer || w <= 0 || h <= 0 || !rgba) return;
    if (tex && (tex_w != w || tex_h != h)) {
        SDL_DestroyTexture(tex);
        tex = nullptr;
    }
    if (!tex) {
        tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                SDL_TEXTUREACCESS_STREAMING, w, h);
        tex_w = w;
        tex_h = h;
    }
    if (tex) SDL_UpdateTexture(tex, nullptr, rgba, w * 4);
}

// Map the selected enhancement mode to an SDL texture filtering mode. This is
// what makes the "Nearest neighbor" option actually crisp: both the DVD player
// texture and the CD+G texture must use it, not a hardcoded smooth filter.
static SDL_ScaleMode enh_texture_scale_mode(const UI_Context& ctx) {
    if (ctx.enh_mode == 1) return SDL_ScaleModeBest;
    if (ctx.enh_mode == 4) return SDL_ScaleModeNearest;
    return SDL_ScaleModeLinear;
}

// Lazily open an SDL audio device in queue mode (48000 Hz, S16, stereo).
static SDL_AudioDeviceID audio_preview_device(UI_Context& ctx) {
    if (ctx.bv_audio_dev) return (SDL_AudioDeviceID)ctx.bv_audio_dev;
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) return 0;
    }
    SDL_AudioSpec want{};
    want.freq = 48000;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = nullptr; // use SDL_QueueAudio
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
    if (!dev) return 0;
    SDL_PauseAudioDevice(dev, 0);
    ctx.bv_audio_dev = dev;
    return dev;
}

static bool export_one_subpicture(DVD_Drive& drive, const VOB_Stats& stats,
                                  const std::vector<PGC_UI_Entry>& pgc_entries,
                                  const std::string& vob_name, uint32_t spu_lba,
                                  const std::string& path) {
    SPU_Render_Output out;
    if (!build_spu_render(drive, stats, pgc_entries, vob_name, spu_lba,
                          720, 576, false, out)) {
        return false;
    }
    return write_png_rgba(path, out.width, out.height, out.rgba.data());
}

// Advances a running export job by a bounded number of items so the UI stays
// responsive even for VOBs with tens of thousands of subpictures.
static void process_export_job(UI_Context& ctx, DVD_Drive& drive, size_t max_items) {
    SPU_Export_Job& job = ctx.spu_export;
    if (!job.active) return;

    if (!job.all) {
        bool ok = export_one_subpicture(drive, ctx.vob_stats, ctx.pgc_entries,
                                        ctx.vob_loaded_name, job.single_lba,
                                        job.out_file);
        job.done += ok ? 1 : 0;
        job.failed += ok ? 0 : 1;
        ctx.informer_logs.push_back(ok
            ? "[UI] Exported subpicture to " + job.out_file
            : "[UI] Failed to export subpicture LBA " + std::to_string(job.single_lba));
        job.active = false;
        return;
    }

    while (job.index < job.total && max_items > 0) {
        const VOB_Subpicture_Pack_Info& sp = ctx.vob_stats.subpicture_pack_details[job.index];
        char fname[64];
        std::snprintf(fname, sizeof(fname), "spu_%06u.png", sp.lba);
        std::filesystem::path path = std::filesystem::path(job.out_dir) / fname;
        if (export_one_subpicture(drive, ctx.vob_stats, ctx.pgc_entries,
                                  ctx.vob_loaded_name, sp.lba, path.string())) {
            job.done++;
        } else {
            job.failed++;
        }
        job.index++;
        max_items--;
    }

    if (job.index >= job.total) {
        ctx.informer_logs.push_back("[UI] Export all subpictures finished: " +
            std::to_string(job.done) + " ok, " + std::to_string(job.failed) + " failed");
        job.active = false;
    }
}

// ============================================================================
// Player runtime (auto-start, VM navigation, video + subpicture + audio)
// ============================================================================

static bool player_load_cell(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                             DVD_VM& vm, int cell, std::vector<std::string>& logs,
                             int depth);
static bool player_enter_pgc(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                             DVD_VM& vm, PGC_UI_Entry* entry,
                             std::vector<std::string>& logs, int depth,
                             int start_program = 0);
static bool player_follow_nav(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                              DVD_VM& vm, const VM_ExecResult& r,
                              std::vector<std::string>& logs, int depth);

static PGC_UI_Entry* player_find_pgc(UI_Context& ctx, const std::string& domain,
                                     int vts, int pgc_index) {
    for (auto& e : ctx.pgc_entries)
        if (e.domain == domain && e.title_set == vts && e.pgc_index == pgc_index)
            return &e;
    return nullptr;
}

static PGC_UI_Entry* player_find_entry_pgc(UI_Context& ctx, const std::string& domain,
                                           int vts, int menu_type) {
    for (auto& e : ctx.pgc_entries)
        if (e.domain == domain && e.title_set == vts && e.is_entry_pgc &&
            (int)e.menu_type == menu_type)
            return &e;
    for (auto& e : ctx.pgc_entries)
        if (e.domain == domain && e.title_set == vts && e.is_entry_pgc)
            return &e;
    for (auto& e : ctx.pgc_entries)
        if (e.domain == domain && e.title_set == vts && e.pgc.number_of_cells > 0)
            return &e;
    return nullptr;
}

static PGC_UI_Entry* player_find_title_pgc(UI_Context& ctx, int vts, int title_number) {
    for (auto& e : ctx.pgc_entries)
        if (e.domain == "VTST" && e.title_set == vts &&
            (int)e.title_number == title_number)
            return &e;
    for (auto& e : ctx.pgc_entries)
        if (e.domain == "VTST" && e.title_set == vts && e.pgc_index == title_number - 1)
            return &e;
    return nullptr;
}

static VTS_PTT_SRPT* player_get_ptt(UI_Context& ctx, DVD_Drive& drive,
                                    DVD_Parser& parser, int vts) {
    (void)drive;
    if (ctx.pl_ptt_loaded && ctx.pl_ptt_vts == vts) return &ctx.pl_ptt;
    char ifo[32];
    std::snprintf(ifo, sizeof(ifo), "VTS_%02d_0.IFO", vts);
    VTS_Header vh{};
    if (!parser.parse_vts_manager(ifo, vh)) return nullptr;
    if (!parser.parse_vts_ptt_srpt(vh.vts_ptt_srpt_start, ctx.pl_ptt)) return nullptr;
    ctx.pl_ptt_loaded = true;
    ctx.pl_ptt_vts = vts;
    return &ctx.pl_ptt;
}

static void player_stop(UI_Context& ctx) {
    ctx.pl_active = false;
    ctx.pl_nav_pending = false;
    ctx.pl_action_button = -1;
    ctx.pl_video.close();
    ctx.pl_audio_dec.close();
    ctx.pl_video_ready = false;
    ctx.pl_audio_ready = false;
    if (ctx.pl_texture) {
        SDL_DestroyTexture(ctx.pl_texture);
        ctx.pl_texture = nullptr;
    }
    ctx.pl_tex_w = ctx.pl_tex_h = 0;
    ctx.pl_rgba.clear();
    ctx.pl_video_rgba.clear();
    ctx.pl_spu_rgba.clear();
    ctx.pl_navs.clear();
    ctx.pl_spus.clear();
    ctx.pl_spus_have_pts = false;
    ctx.pl_has_pci = false;
    ctx.pl_status.clear();
    if (ctx.pl_scanner) { delete ctx.pl_scanner; ctx.pl_scanner = nullptr; }
}

// Pause/resume DVD playback. The SDL audio device is paused too so the queued
// soundtrack does not keep running while the picture is frozen (which would
// desynchronise audio and video after resume).
static void player_set_paused(UI_Context& ctx, bool paused) {
    if (!ctx.pl_active) return;
    ctx.pl_paused = paused;
    if (ctx.pl_audio_ready && ctx.bv_audio_dev)
        SDL_PauseAudioDevice((SDL_AudioDeviceID)ctx.bv_audio_dev, paused ? 1 : 0);
    // Don't feed the whole pause duration into the playback clock on resume.
    if (!paused) ctx.pl_last_real = ImGui::GetTime();
}

static void player_toggle_paused(UI_Context& ctx) {
    if (ctx.pl_active) player_set_paused(ctx, !ctx.pl_paused);
}

// ---------------------------------------------------------------------------
// CD+G playback
// ---------------------------------------------------------------------------

static std::string cdg_audio_extension_rank(const std::string& ext_lower) {
    static const char* kPref[] = {
        ".mp3", ".mpga", ".ogg", ".wav", ".flac",
        ".m4a", ".aac", ".opus", ".mp2", ".mpa"
    };
    for (int i = 0; i < (int)(sizeof(kPref) / sizeof(kPref[0])); i++)
        if (ext_lower == kPref[i]) return std::to_string(i);
    return "999"; // any other sibling with the same basename
}

// Find an audio file next to `cdg_path` with the same base name but a
// different extension (case-insensitive, extension itself irrelevant).
static std::string find_cdg_audio(const std::string& cdg_path) {
    namespace fs = std::filesystem;
    fs::path p(cdg_path);
    std::string stem = p.stem().string();
    std::string stem_l;
    for (char c : stem) stem_l += (char)std::tolower((unsigned char)c);

    std::string best;
    int best_rank = 1000;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(p.parent_path(), ec)) {
        if (ec || !entry.is_regular_file()) continue;
        fs::path ep = entry.path();
        std::string base_l;
        for (char c : ep.stem().string()) base_l += (char)std::tolower((unsigned char)c);
        if (base_l != stem_l) continue;
        std::string ext_l;
        for (char c : ep.extension().string()) ext_l += (char)std::tolower((unsigned char)c);
        if (ext_l == ".cdg") continue;
        int rank = std::stoi(cdg_audio_extension_rank(ext_l));
        if (rank < best_rank) { best_rank = rank; best = ep.string(); }
    }
    return best;
}

static SDL_AudioDeviceID cdg_audio_device(UI_Context& ctx) {
    if (ctx.cdg_audio_dev) return (SDL_AudioDeviceID)ctx.cdg_audio_dev;
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) return 0;
    }
    SDL_AudioSpec want{};
    want.freq = 48000;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = nullptr; // SDL_QueueAudio
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
    if (!dev) return 0;
    SDL_PauseAudioDevice(dev, 0);
    ctx.cdg_audio_dev = (uint32_t)dev;
    return dev;
}

static void cdg_stop(UI_Context& ctx) {
    ctx.cdg_active = false;
    ctx.cdg_paused = false;
    ctx.cdg_audio_dec.close();
    if (ctx.cdg_audio_dev) {
        SDL_CloseAudioDevice((SDL_AudioDeviceID)ctx.cdg_audio_dev);
        ctx.cdg_audio_dev = 0;
    }
    if (ctx.cdg_texture) {
        SDL_DestroyTexture(ctx.cdg_texture);
        ctx.cdg_texture = nullptr;
    }
    ctx.cdg_tex_w = ctx.cdg_tex_h = 0;
    ctx.cdg_rgba.clear();
    ctx.cdg_audio_queued = 0;
    ctx.cdg_audio_base = 0.0;
    ctx.cdg_audio_eof = false;
    ctx.cdg_time = 0.0;
    ctx.cdg_dirty = true;
    ctx.cdg_decoder.reset();
}

static bool cdg_load_bg(UI_Context& ctx, const std::string& path) {
    std::vector<uint8_t> src;
    int sw = 0, sh = 0;
    if (!load_image_rgba(path, src, sw, sh) || sw <= 0 || sh <= 0) {
        ctx.informer_logs.push_back("[CDG] Failed to load background image: " + path);
        return false;
    }
    // Cover-scale to the CD+G viewport once; each frame then just blends it
    // with the decoded CD+G pixels, so transparency always shows the image.
    const int DW = CDG_Decoder::VIEW_W, DH = CDG_Decoder::VIEW_H;
    ctx.cdg_bg_rgba.assign((size_t)DW * DH * 4, 0);
    double scale = std::max((double)DW / (double)sw, (double)DH / (double)sh);
    double offset_x = (DW - sw * scale) * 0.5;
    double offset_y = (DH - sh * scale) * 0.5;
    for (int y = 0; y < DH; y++) {
        double fy = (y - offset_y) / scale;
        if (fy < 0) fy = 0;
        if (fy > sh - 1) fy = sh - 1;
        int y0 = (int)fy;
        int y1 = std::min(y0 + 1, sh - 1);
        double ty = fy - y0;
        for (int x = 0; x < DW; x++) {
            double fx = (x - offset_x) / scale;
            if (fx < 0) fx = 0;
            if (fx > sw - 1) fx = sw - 1;
            int x0 = (int)fx;
            int x1 = std::min(x0 + 1, sw - 1);
            double tx = fx - x0;
            const uint8_t* p00 = src.data() + ((size_t)y0 * sw + x0) * 4;
            const uint8_t* p10 = src.data() + ((size_t)y0 * sw + x1) * 4;
            const uint8_t* p01 = src.data() + ((size_t)y1 * sw + x0) * 4;
            const uint8_t* p11 = src.data() + ((size_t)y1 * sw + x1) * 4;
            uint8_t* d = ctx.cdg_bg_rgba.data() + ((size_t)y * DW + x) * 4;
            for (int c = 0; c < 3; c++) {
                double v = (p00[c] * (1 - tx) + p10[c] * tx) * (1 - ty) +
                           (p01[c] * (1 - tx) + p11[c] * tx) * ty;
                d[c] = (uint8_t)std::clamp(v + 0.5, 0.0, 255.0);
            }
            d[3] = 255;
        }
    }
    ctx.cdg_has_bg = true;
    ctx.cdg_dirty = true;
    ctx.informer_logs.push_back("[CDG] Background image: " +
                                std::filesystem::path(path).filename().string());
    return true;
}

static bool cdg_start(UI_Context& ctx, const std::string& cdg_path) {
    cdg_stop(ctx);
    player_stop(ctx);

    if (!ctx.cdg_decoder.load(cdg_path)) {
        ctx.informer_logs.push_back("[CDG] Failed to load file: " + cdg_path);
        return false;
    }
    ctx.cdg_decoder.set_black_transparent(ctx.cdg_black_transparent);
    std::string audio = find_cdg_audio(cdg_path);
    if (audio.empty()) {
        ctx.informer_logs.push_back(
            "[CDG] No matching audio file (same basename) found next to " + cdg_path);
        ctx.cdg_decoder.reset();
        return false;
    }
    if (!ctx.cdg_audio_dec.open(audio, 48000, 2, -1) ||
        !ctx.cdg_audio_dec.has_audio()) {
        ctx.informer_logs.push_back("[CDG] Failed to open audio: " + audio);
        ctx.cdg_audio_dec.close();
        ctx.cdg_decoder.reset();
        return false;
    }
    SDL_AudioDeviceID dev = cdg_audio_device(ctx);
    if (!dev) {
        ctx.informer_logs.push_back(std::string("[CDG] Audio device error: ") + SDL_GetError());
        ctx.cdg_audio_dec.close();
        ctx.cdg_decoder.reset();
        return false;
    }
    SDL_ClearQueuedAudio(dev);

    ctx.cdg_path = cdg_path;
    ctx.cdg_audio_path = audio;
    ctx.cdg_audio_queued = 0;
    ctx.cdg_audio_base = 0.0;
    ctx.cdg_audio_eof = false;
    ctx.cdg_time = 0.0;
    ctx.cdg_dirty = true;
    ctx.cdg_paused = false;
    ctx.cdg_active = true;
    ctx.disc_name.clear();

    std::filesystem::path pp(audio);
    ctx.informer_logs.push_back("[CDG] Playing " +
        std::filesystem::path(cdg_path).filename().string() +
        " (audio: " + pp.filename().string() + ")");
    return true;
}

static void cdg_set_paused(UI_Context& ctx, bool paused) {
    if (!ctx.cdg_active) return;
    ctx.cdg_paused = paused;
    if (ctx.cdg_audio_dev)
        SDL_PauseAudioDevice((SDL_AudioDeviceID)ctx.cdg_audio_dev, paused ? 1 : 0);
}

static void cdg_toggle_paused(UI_Context& ctx) {
    if (ctx.cdg_active) cdg_set_paused(ctx, !ctx.cdg_paused);
}

static void cdg_tick(UI_Context& ctx) {
    if (!ctx.cdg_active) return;
    bool changed = false;
    if (!ctx.cdg_paused) {
        SDL_AudioDeviceID dev = (SDL_AudioDeviceID)ctx.cdg_audio_dev;
        const double bytes_per_sec = 48000.0 * 2.0 * 2.0;

        if (dev) {
            if (!ctx.cdg_audio_eof) {
                int guard = 0;
                while (SDL_GetQueuedAudioSize(dev) < (Uint32)(bytes_per_sec * 0.6) &&
                       guard++ < 64) {
                    Audio_Samples s;
                    if (!ctx.cdg_audio_dec.next_samples(s)) {
                        ctx.cdg_audio_eof = true;
                        break;
                    }
                    if (!s.pcm.empty() && s.sample_rate == 48000 && s.channels == 2) {
                        SDL_QueueAudio(dev, s.pcm.data(), (Uint32)s.pcm.size());
                        ctx.cdg_audio_queued += s.pcm.size();
                    }
                }
            }
            Uint32 q = SDL_GetQueuedAudioSize(dev);
            int64_t played_bytes = (int64_t)ctx.cdg_audio_queued - (int64_t)q;
            if (played_bytes < 0) played_bytes = 0;
            ctx.cdg_time = ctx.cdg_audio_base + (double)played_bytes / bytes_per_sec;
        }

        size_t target = (size_t)(ctx.cdg_time * 300.0);
        changed = ctx.cdg_decoder.advance_to(target + 1);
    }
    if (changed || ctx.cdg_dirty || !ctx.cdg_texture) {
        ctx.cdg_rgba.resize((size_t)CDG_Decoder::VIEW_W * CDG_Decoder::VIEW_H * 4);
        ctx.cdg_decoder.to_rgba(ctx.cdg_rgba.data());
        // Bake the background into transparent CD+G pixels. Doing it on the CPU
        // guarantees the image shows regardless of ImGui/SDL blending quirks.
        if (ctx.cdg_has_bg && ctx.cdg_bg_rgba.size() == ctx.cdg_rgba.size()) {
            for (size_t i = 0; i < ctx.cdg_rgba.size(); i += 4) {
                uint8_t a = ctx.cdg_rgba[i + 3];
                const uint8_t* bg = &ctx.cdg_bg_rgba[i];
                if (a == 255) continue;
                for (int c = 0; c < 3; c++) {
                    uint8_t v = (a == 0)
                        ? bg[c]
                        : (uint8_t)((ctx.cdg_rgba[i + c] * a + bg[c] * (255 - a)) / 255);
                    ctx.cdg_rgba[i + c] = v;
                }
                ctx.cdg_rgba[i + 3] = 255;
            }
        }
        upload_rgba_texture(ctx.sdl_renderer, ctx.cdg_texture,
                            ctx.cdg_tex_w, ctx.cdg_tex_h,
                            CDG_Decoder::VIEW_W, CDG_Decoder::VIEW_H,
                            ctx.cdg_rgba.data());
        if (ctx.cdg_texture)
            SDL_SetTextureScaleMode(ctx.cdg_texture, enh_texture_scale_mode(ctx));
        ctx.cdg_dirty = false;
    }
}

static void cdg_draw(UI_Context& ctx) {
    if (!ctx.cdg_active) return;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoBringToFrontOnFocus |
                             ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBackground;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##CDGSurface", nullptr, flags);
    ImGui::PopStyleVar();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y),
                      IM_COL32(0, 0, 0, 255));
    float ar = (float)CDG_Decoder::VIEW_W / (float)CDG_Decoder::VIEW_H;
    float w = avail.x, h = w / ar;
    if (h > avail.y) { h = avail.y; w = h * ar; }
    ImVec2 img_pos(vp->Pos.x + (avail.x - w) * 0.5f,
                   vp->Pos.y + (avail.y - h) * 0.5f);
    ImGui::SetCursorScreenPos(img_pos);
    if (ctx.cdg_texture) {
        ImGui::Image((ImTextureID)(intptr_t)ctx.cdg_texture, ImVec2(w, h));
    } else {
        ImGui::GetWindowDrawList()->AddRectFilled(
            img_pos, ImVec2(img_pos.x + w, img_pos.y + h), IM_COL32(0, 0, 0, 255));
        ImGui::Dummy(ImVec2(w, h));
    }

    ImGui::End();
}

static void player_render_spu(UI_Context& ctx, DVD_Drive& drive) {
    ctx.pl_spu_rgba.clear();
    if (ctx.pl_spu_lba == 0) return;

    VOB_Parser vp(drive);
    std::vector<uint8_t> payload;
    if (!vp.extract_subpicture_spu(ctx.pl_spu_lba, payload)) return;

    SPU spu;
    SPU_State state;
    if (!parse_spu(payload.data(), payload.size(), spu, state)) return;

    uint8_t clut[16][3] = {};
    for (int i = 0; i < 16; i++) {
        clut[i][0] = ctx.pl_pgc.clut[i][1];
        clut[i][1] = ctx.pl_pgc.clut[i][2];
        clut[i][2] = ctx.pl_pgc.clut[i][3];
    }

    SP_Highlight hl;
    const SP_Highlight* hl_ptr = nullptr;
    if (ctx.pl_has_pci && ctx.pl_highlight >= 0 &&
        ctx.pl_highlight < (int)ctx.pl_pci.buttons.size()) {
        const VOB_PCI::Button& b = ctx.pl_pci.buttons[ctx.pl_highlight];
        int coln = b.btn_coln;
        if (coln >= 1 && coln <= 3) {
            const uint8_t* s = ctx.pl_pci.sl_coli[coln - 1];
            // SL_COLI holds two schemes: bytes 0-3 are the "selection"
            // (highlighted) colors, bytes 4-7 the "action" (pressed) colors.
            bool actioned = (ctx.pl_action_button >= 0 &&
                             ctx.pl_action_button == ctx.pl_highlight);
            int off = actioned ? 4 : 0;
            hl.active = true;
            hl.x0 = b.start_x; hl.y0 = b.start_y;
            hl.x1 = b.end_x;   hl.y1 = b.end_y;
            hl.colors[3] = (s[off + 0] >> 4) & 0xF;
            hl.colors[2] = s[off + 0] & 0xF;
            hl.colors[1] = (s[off + 1] >> 4) & 0xF;
            hl.colors[0] = s[off + 1] & 0xF;
            hl.contrasts[3] = (s[off + 2] >> 4) & 0xF;
            hl.contrasts[2] = s[off + 2] & 0xF;
            hl.contrasts[1] = (s[off + 3] >> 4) & 0xF;
            hl.contrasts[0] = s[off + 3] & 0xF;
            hl_ptr = &hl;
        }
    }

    ctx.pl_spu_rgba.assign((size_t)ctx.pl_w * ctx.pl_h * 4, 0);
    render_spu_to_rgba(state, clut, ctx.pl_w, ctx.pl_h, ctx.pl_spu_rgba.data(), hl_ptr);
}

// Composite the current video frame with the subpicture overlay and upload it
// to the player texture. Split out so the Realism-mode "read" pause can keep
// refreshing the highlight (e.g. show action colors) without advancing video.
static void player_compose_and_upload(UI_Context& ctx) {
    if (ctx.pl_video_rgba.empty()) return;
    ctx.pl_rgba = ctx.pl_video_rgba;
    if (!ctx.pl_spu_rgba.empty() &&
        ctx.pl_spu_rgba.size() == ctx.pl_rgba.size()) {
        for (size_t i = 0; i < ctx.pl_rgba.size(); i += 4) {
            uint8_t a = ctx.pl_spu_rgba[i + 3];
            if (!a) continue;
            uint8_t ia = (uint8_t)(255 - a);
            for (int c = 0; c < 3; c++) {
                ctx.pl_rgba[i + c] = (uint8_t)(
                    (ctx.pl_spu_rgba[i + c] * a + ctx.pl_rgba[i + c] * ia) / 255);
            }
        }
    }
    const uint8_t* upload_src = ctx.pl_rgba.data();
    int up_w = ctx.pl_w;
    int up_h = ctx.pl_h;

    // Mode 1 is the hardware path: upload the native frame and let the GPU
    // filter it during the final blit. No per-frame CPU pixel work at all.
    // Modes 2/3 are software upscalers (bilinear / Lanczos3).
    bool cpu_upscale = (ctx.enh_mode == 2 || ctx.enh_mode == 3);
    if (cpu_upscale && ctx.enh_scale > 1) {
        double scale = std::clamp(ctx.enh_scale, 1, 4);

        // Never render more pixels than the window can actually display. This
        // avoids e.g. scaling a 720x576 menu to 4x on a 1280x720 window. The
        // factor is uniform so the picture keeps its aspect ratio.
        int win_w = 0, win_h = 0;
        if (ctx.sdl_renderer &&
            SDL_GetRendererOutputSize(ctx.sdl_renderer, &win_w, &win_h) == 0 &&
            win_w > 0 && win_h > 0) {
            double fit = std::min((double)win_w / (double)ctx.pl_w,
                                  (double)win_h / (double)ctx.pl_h);
            if (fit < scale) scale = fit;
        }
        if (scale < 1.0) scale = 1.0;
        up_w = (int)std::lround((double)ctx.pl_w * scale);
        up_h = (int)std::lround((double)ctx.pl_h * scale);

        if (up_w != ctx.pl_w || up_h != ctx.pl_h) {
            ctx.pl_enh_rgba.resize((size_t)up_w * up_h * 4);
            if (ctx.enh_mode == 2) {
                upscale_bilinear(ctx.pl_rgba.data(), ctx.pl_w, ctx.pl_h,
                                 ctx.pl_enh_rgba.data(), up_w, up_h);
            } else {
                upscale_lanczos3(ctx.pl_rgba.data(), ctx.pl_w, ctx.pl_h,
                                 ctx.pl_enh_rgba.data(), up_w, up_h,
                                 ctx.enh_sharpness);
            }
            upload_src = ctx.pl_enh_rgba.data();
        }
    }
    upload_rgba_texture(ctx.sdl_renderer, ctx.pl_texture, ctx.pl_tex_w,
                        ctx.pl_tex_h, up_w, up_h, upload_src);
    if (ctx.pl_texture)
        SDL_SetTextureScaleMode(ctx.pl_texture, enh_texture_scale_mode(ctx));
    ctx.pl_enh_dirty = false;
}

// Resolve a cumulative title-set sector range to the actual VTS_XX_N.VOB file
// (cell sectors in cells_playback/C_ADT are cumulative across the VOB set).
static bool player_resolve_vtst_cell(DVD_Drive& drive, int vts,
                                     uint32_t first_cum, uint32_t last_cum,
                                     std::string& vob, uint32_t& rel_start,
                                     uint32_t& rel_end) {
    uint64_t acc = 0;
    for (int idx = 1; idx <= 99; idx++) {
        char name[32];
        std::snprintf(name, sizeof(name), "VTS_%02d_%d.VOB", vts, idx);
        uint32_t n = drive.get_file_sector_count(name);
        if (n == 0) break;
        if ((uint64_t)first_cum < acc + n) {
            vob = name;
            rel_start = (uint32_t)((uint64_t)first_cum - acc);
            uint64_t end_excl = (uint64_t)last_cum + 1;
            if (end_excl > acc + n) end_excl = acc + n;
            rel_end = (uint32_t)(end_excl - acc);
            return rel_end > rel_start;
        }
        acc += n;
    }
    return false;
}

static bool player_load_cell(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                             DVD_VM& vm, int cell, std::vector<std::string>& logs,
                             int depth) {
    if (depth > 24) { logs.push_back("[PLAYER] cell/nav depth exceeded"); return false; }
    const PGC& pgc = ctx.pl_pgc;
    if (cell < 0 || cell >= (int)pgc.cells_playback.size()) return false;

    (void)parser;
    ctx.pl_cell = cell;
    ctx.pl_cell_loops = 0;
    ctx.pl_action_button = -1;
    const Cell_Playback_Info& cp = pgc.cells_playback[cell];
    Cell_Position_Info pos{};
    if (cell < (int)pgc.cells_position.size()) pos = pgc.cells_position[cell];

    std::string vob;
    char name[32];
    uint32_t cell_first = cp.first_vobu_start_sector;
    uint32_t cell_last_excl = cp.last_vobu_end_sector + 1;
    if (ctx.pl_domain == "VTST") {
        uint32_t rel_start = 0, rel_end = 0;
        if (!player_resolve_vtst_cell(drive, ctx.pl_vts, cp.first_vobu_start_sector,
                                      cp.last_vobu_end_sector, vob, rel_start, rel_end)) {
            logs.push_back("[PLAYER] cannot resolve title VOB sector range");
            return false;
        }
        cell_first = rel_start;
        cell_last_excl = rel_end;
    } else if (ctx.pl_domain == "VMGM" || ctx.pl_domain == "FirstPlay") {
        vob = "VIDEO_TS.VOB";
    } else {
        std::snprintf(name, sizeof(name), "VTS_%02d_0.VOB", ctx.pl_vts);
        vob = name;
    }

    uint32_t vob_start = drive.get_file_start_lba(vob);
    std::string path;
    if (vob_start == 0xFFFFFFFF || !drive.get_file_full_path(vob, path)) {
        logs.push_back("[PLAYER] cannot open VOB " + vob);
        return false;
    }

    ctx.pl_vob = vob;
    ctx.pl_vob_start = vob_start;
    ctx.pl_cell_start = (int64_t)cell_first * 2048;
    ctx.pl_cell_end   = (int64_t)cell_last_excl * 2048;

    {
        auto bcd = [](uint8_t v) -> int { return (v >> 4) * 10 + (v & 0x0F); };
        int cfps = cp.cell_playback_fps ? cp.cell_playback_fps : 25;
        ctx.pl_cell_duration = bcd(cp.cell_playback_hh) * 3600.0 +
                               bcd(cp.cell_playback_mm) * 60.0 +
                               bcd(cp.cell_playback_ss) +
                               (double)bcd(cp.cell_playback_ff) / cfps;
    }

    ctx.pl_video_eof = false;
    ctx.pl_audio_eof = false;
    ctx.pl_audio_eof_clock = -1.0;
    ctx.pl_video.close();
    // Video may live in a different VOB than the cell's audio/subpictures on
    // karaoke discs, so keep a separate path for the video decoder and never
    // use it for audio.
    std::string video_path = path;
    ctx.pl_video_ok = ctx.pl_video.open(video_path) && ctx.pl_video.seek_byte(ctx.pl_cell_start);
    if (!ctx.pl_video_ok) {
        // Split karaoke VOBs may only contain the video stream from the cell
        // offset onwards; probe there before trying other VOB files.
        ctx.pl_video.close();
        ctx.pl_video_ok = ctx.pl_video.open(video_path, ctx.pl_cell_start) &&
                          ctx.pl_video.seek_byte(ctx.pl_cell_start);
    }

    // Some karaoke discs store the video and an audio-only copy in separate VOB
    // files (e.g. VTS_01_3.VOB is audio+subpicture only, while VTS_01_4.VOB
    // holds the matching video at the same offset). If the resolved cell VOB
    // has no video stream, try sibling VOBs at the same relative offset.
    if (!ctx.pl_video_ok && ctx.pl_domain == "VTST") {
        ctx.pl_video.close();
        std::vector<std::string> sibs;
        for (int i = 1; i <= 99; i++) {
            char n[32];
            std::snprintf(n, sizeof(n), "VTS_%02d_%d.VOB", ctx.pl_vts, i);
            if (drive.get_file_start_lba(n) == 0xFFFFFFFF) break;
            sibs.push_back(n);
        }
        int cur = -1;
        for (int i = 0; i < (int)sibs.size(); i++)
            if (sibs[i] == vob) { cur = i; break; }
        std::vector<int> order;
        if (cur >= 0) {
            if (cur + 1 < (int)sibs.size()) order.push_back(cur + 1);
            if (cur - 1 >= 0) order.push_back(cur - 1);
            for (int i = 0; i < (int)sibs.size(); i++)
                if (i != cur && i != cur + 1 && i != cur - 1) order.push_back(i);
        }
        for (int oi : order) {
            std::string cp;
            if (!drive.get_file_full_path(sibs[oi], cp)) continue;
            if (ctx.pl_video.open(cp) && ctx.pl_video.seek_byte(ctx.pl_cell_start)) {
                // Use this file only for video; audio and subpictures stay in
                // the original cell VOB (path / ctx.pl_vob).
                video_path = cp;
                ctx.pl_video_ok = true;
                logs.push_back("[PLAYER] video VOB fallback: " + sibs[oi]);
                break;
            }
            ctx.pl_video.close();
        }
    }

    double fps = 25.0;
    if (ctx.pl_video_ok) {
        fps = ctx.pl_video.frame_rate();
        if (fps < 1.0 || fps > 120.0) fps = 25.0;
    }
    ctx.pl_frame_interval = 1.0 / fps;
    ctx.pl_video_rgba.clear();
    ctx.pl_rgba.clear();
    ctx.pl_spu_rgba.clear();
    if (!ctx.pl_video_ok) {
        // Audio-only cell (e.g. some karaoke songs): neutral background.
        ctx.pl_w = 720;
        ctx.pl_h = 576;
        ctx.pl_video_rgba.assign((size_t)ctx.pl_w * ctx.pl_h * 4, 0);
        for (size_t p = 0; p < ctx.pl_video_rgba.size(); p += 4) {
            ctx.pl_video_rgba[p + 0] = 16;
            ctx.pl_video_rgba[p + 1] = 16;
            ctx.pl_video_rgba[p + 2] = 18;
            ctx.pl_video_rgba[p + 3] = 255;
        }
    }

    ctx.pl_audio_dec.close();
    ctx.pl_audio_ready = false;
    ctx.pl_audio_stream = 0;
    ctx.pl_audio_path = path;
    ctx.pl_audio_queued_total = 0;
    ctx.pl_audio_base_clock = 0.0;
    ctx.pl_audio_resync_ptm = -1;
    if (ctx.bv_audio_dev) SDL_ClearQueuedAudio(ctx.bv_audio_dev);
    if (ctx.pl_audio) {
        int want = (int)vm.SPRM[1];
        if (want < 0) want = 0;
        if (ctx.pl_audio_dec.open(path, 48000, 2, want) &&
            ctx.pl_audio_dec.has_audio()) {
            ctx.pl_audio_stream = want;
            ctx.pl_audio_ready = ctx.pl_audio_dec.seek_byte(ctx.pl_cell_start);
        }
    }

    ctx.pl_video_ready = ctx.pl_video_ok || ctx.pl_audio_ready;

    // NAV/SPU tables for this cell only, scanned incrementally so huge title
    // VOBs do not block for seconds. The first chunk covers the current VOBU(s).
    ctx.pl_navs.clear();
    ctx.pl_spus.clear();
    ctx.pl_spus_have_pts = false;
    ctx.pl_ptm_valid = true;
    ctx.pl_last_nav_ptm = 0;
    ctx.pl_scan_rel = cell_first;
    ctx.pl_scan_end = cell_last_excl;
    {
        if (ctx.pl_scanner) { delete ctx.pl_scanner; ctx.pl_scanner = nullptr; }
        ctx.pl_scanner = new VOB_Parser(drive);
        uint32_t end = std::min(ctx.pl_scan_end, ctx.pl_scan_rel + 64);
        VOB_Stats st;
        if (ctx.pl_scanner->parse_vob_range(vob, ctx.pl_scan_rel, end, st, false)) {
            for (const auto& n : st.nav_pack_details) {
                if (!ctx.pl_navs.empty() && n.vobu_s_ptm <= ctx.pl_last_nav_ptm)
                    ctx.pl_ptm_valid = false;
                ctx.pl_last_nav_ptm = n.vobu_s_ptm;
                ctx.pl_navs.push_back(n);
            }
            ctx.pl_spus = std::move(st.subpicture_pack_details);
            ctx.pl_spus_have_pts = st.subpicture_has_pts;
        }
        ctx.pl_scan_rel = end;
    }

    ctx.pl_nav_lba = 0;
    ctx.pl_spu_lba = 0;
    ctx.pl_rendered_nav = 0;
    ctx.pl_rendered_spu = 0;
    ctx.pl_rendered_highlight = -1;
    ctx.pl_has_pci = false;
    ctx.pl_highlight = -1; // initialised from SPRM 8 / btn_sn on first NAV
    ctx.pl_nav_sig = 0;
    ctx.pl_next_frame_time = 0.0;
    ctx.pl_play_clock = 0.0;
    ctx.pl_last_real = 0.0;
    ctx.pl_prev_display_time = 0.0;
    ctx.pl_has_pending = false;
    ctx.pl_pending_time = 0.0;
    ctx.pl_pending_pos = 0;
    ctx.pl_cur_pos = ctx.pl_cell_start;
    ctx.pl_base_pts_set = false;
    ctx.pl_base_pts = 0;
    ctx.pl_last_pts = 0;
    if (!ctx.pl_video_ok && !ctx.pl_navs.empty() && ctx.pl_navs[0].vobu_s_ptm != 0) {
        ctx.pl_base_pts = ctx.pl_navs[0].vobu_s_ptm;
        ctx.pl_base_pts_set = true;
    }

    char st2[160];
    std::snprintf(st2, sizeof(st2), "%s VTS %d PGC %d cell %d (%s)",
                  ctx.pl_domain.c_str(), ctx.pl_vts, ctx.pl_pgc_index + 1,
                  cell + 1, vob.c_str());
    ctx.pl_status = st2;
    logs.push_back("[PLAYER] play " + ctx.pl_status);

    return ctx.pl_video_ready;
}

static bool player_follow_nav(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                              DVD_VM& vm, const VM_ExecResult& r,
                              std::vector<std::string>& logs, int depth) {
    if (depth > 24) { logs.push_back("[PLAYER] nav depth exceeded"); return false; }
    PGC_UI_Entry* e = nullptr;

    if (r.link_target != LinkTarget::NONE) {
        switch (r.link_target) {
            case LinkTarget::LinkPGCN:
                e = player_find_pgc(ctx, ctx.pl_domain, ctx.pl_vts, (int)r.param1 - 1);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            case LinkTarget::LinkPGN:
                if (r.param1 >= 1 && r.param1 <= ctx.pl_pgc.program_map.size())
                    return player_load_cell(ctx, drive, parser, vm,
                        (int)ctx.pl_pgc.program_map[r.param1 - 1].entry_cell_number - 1,
                        logs, depth + 1);
                return false;
            case LinkTarget::LinkCN:
                return player_load_cell(ctx, drive, parser, vm, (int)r.param1 - 1,
                                        logs, depth + 1);
            case LinkTarget::LinkTopCell:
                return player_load_cell(ctx, drive, parser, vm, 0, logs, depth + 1);
            case LinkTarget::LinkNextCell:
                return player_load_cell(ctx, drive, parser, vm, ctx.pl_cell + 1,
                                        logs, depth + 1);
            case LinkTarget::LinkPrevCell:
                return player_load_cell(ctx, drive, parser, vm, ctx.pl_cell - 1,
                                        logs, depth + 1);
            case LinkTarget::LinkTopPGC:
                e = player_find_pgc(ctx, ctx.pl_domain, ctx.pl_vts, ctx.pl_pgc_index);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            case LinkTarget::LinkNextPGC:
            case LinkTarget::LinkPrevPGC:
            case LinkTarget::LinkGoUpPGC: {
                uint16_t pgcn = (r.link_target == LinkTarget::LinkNextPGC)
                                    ? ctx.pl_pgc.next_pgcn
                                    : (r.link_target == LinkTarget::LinkPrevPGC
                                           ? ctx.pl_pgc.prev_pgcn
                                           : ctx.pl_pgc.goup_pgcn);
                if (pgcn > 0) {
                    e = player_find_pgc(ctx, ctx.pl_domain, ctx.pl_vts, pgcn - 1);
                    if (e) return player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
                }
                return false;
            }
            case LinkTarget::LinkTailPGC: {
                VM_ExecResult pr = vm.execute_list(
                    ctx.pl_pgc.command_table.post_commands, 0);
                if (pr.action == VM_Action::Link || pr.action == VM_Action::Jump ||
                    pr.action == VM_Action::Call) {
                    return player_follow_nav(ctx, drive, parser, vm, pr, logs, depth + 1);
                }
                return true;
            }
            case LinkTarget::LinkPTTN: {
                int ttn = ctx.pl_title_number;
                int chapter = (int)r.param1;
                VTS_PTT_SRPT* ptt = player_get_ptt(ctx, drive, parser, ctx.pl_vts);
                if (ttn >= 1 && ptt && ttn <= (int)ptt->titles.size()) {
                    const auto& entries = ptt->titles[ttn - 1].entries;
                    if (chapter >= 1 && chapter <= (int)entries.size()) {
                        PGC_UI_Entry* target = player_find_pgc(
                            ctx, "VTST", ctx.pl_vts, (int)entries[chapter - 1].pgcn - 1);
                        if (target)
                            return player_enter_pgc(ctx, drive, parser, vm, target,
                                                    logs, depth + 1,
                                                    (int)entries[chapter - 1].pgn);
                    }
                }
                return false;
            }
            case LinkTarget::LinkNoLink:
                return true;
            case LinkTarget::RSM:
                logs.push_back("[PLAYER] RSM (resume) not implemented yet");
                return false;
            default:
                logs.push_back("[PLAYER] unsupported link target");
                return false;
        }
    }

    if (r.jump_target != JumpTarget::NONE) {
        switch (r.jump_target) {
            case JumpTarget::Exit:
                player_stop(ctx);
                return false;
            case JumpTarget::JumpSS_FP:
            case JumpTarget::CallSS_FP:
                e = player_find_pgc(ctx, "FirstPlay", 0, 0);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            case JumpTarget::JumpSS_VMGM_menu:
            case JumpTarget::CallSS_VMGM_menu:
                e = player_find_entry_pgc(ctx, "VMGM", 0, (int)r.param1);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            case JumpTarget::JumpSS_VMGM_pgc:
            case JumpTarget::CallSS_VMGM_pgc:
                e = player_find_pgc(ctx, "VMGM", 0, (int)r.param1 - 1);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            case JumpTarget::JumpSS_VTSM:
            case JumpTarget::CallSS_VTSM:
                e = player_find_entry_pgc(ctx, "VTSM", (int)r.param2, (int)r.param1);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            case JumpTarget::JumpTT: {
                int vts = 0, ttn = 0;
                int title = (int)r.param1;
                if (ctx.tt_srpt_loaded && title >= 1 &&
                    title <= (int)ctx.tt_srpt.entries.size()) {
                    vts = ctx.tt_srpt.entries[title - 1].vts_number;
                    ttn = ctx.tt_srpt.entries[title - 1].vts_ttn;
                }
                e = player_find_title_pgc(ctx, vts, ttn);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            }
            case JumpTarget::JumpVTS_TT:
                e = player_find_title_pgc(ctx, ctx.pl_vts, (int)r.param1);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            case JumpTarget::JumpVTS_PTT: {
                int ttn = (int)r.param1;
                int chapter = (int)r.param2;
                VTS_PTT_SRPT* ptt = player_get_ptt(ctx, drive, parser, ctx.pl_vts);
                if (ptt && ttn >= 1 && ttn <= (int)ptt->titles.size()) {
                    const auto& entries = ptt->titles[ttn - 1].entries;
                    if (chapter >= 1 && chapter <= (int)entries.size()) {
                        PGC_UI_Entry* target = player_find_pgc(
                            ctx, "VTST", ctx.pl_vts, (int)entries[chapter - 1].pgcn - 1);
                        if (target)
                            return player_enter_pgc(ctx, drive, parser, vm, target,
                                                    logs, depth + 1,
                                                    (int)entries[chapter - 1].pgn);
                    }
                }
                // Fallback: enter the title at its beginning.
                e = player_find_title_pgc(ctx, ctx.pl_vts, ttn);
                return e && player_enter_pgc(ctx, drive, parser, vm, e, logs, depth + 1);
            }
            default:
                logs.push_back("[PLAYER] unsupported jump target");
                return false;
        }
    }
    return true;
}

// Route a navigation result either straight to player_follow_nav or, in
// Realism mode on a disc dump, behind a short "disc read" delay. Real optical
// media already pays this latency in hardware, so it is only emulated for
// ISO/folder dumps.
static void player_request_nav(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                               DVD_VM& vm, const VM_ExecResult& r,
                               std::vector<std::string>& logs) {
    bool navigating = (r.action == VM_Action::Link || r.action == VM_Action::Jump ||
                       r.action == VM_Action::Call);
    if (!navigating) return;

    // Never stall session teardown or a no-op link.
    bool real_transition =
        (r.link_target != LinkTarget::NONE || r.jump_target != JumpTarget::NONE) &&
        r.jump_target != JumpTarget::Exit &&
        r.link_target != LinkTarget::LinkNoLink;

    if (real_transition && ctx.realism_mode && ctx.pl_is_dump &&
        !ctx.pl_nav_pending) {
        ctx.pl_nav_pending = true;
        ctx.pl_nav_delay_until = ImGui::GetTime() + 1.0;
        // Keep the pressed button in its action colors for the whole read.
        if (ctx.pl_action_button >= 0)
            ctx.pl_action_until = ctx.pl_nav_delay_until + 0.05;
        ctx.pl_pending_nav = r;
        logs.push_back("[PLAYER] Realism: emulating ~1s disc read before transition");
        return;
    }
    player_follow_nav(ctx, drive, parser, vm, r, logs, 0);
}

static bool player_enter_pgc(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                             DVD_VM& vm, PGC_UI_Entry* entry,
                             std::vector<std::string>& logs, int depth,
                             int start_program) {
    if (!entry || depth > 24) return false;

    ctx.pl_action_button = -1;
    ctx.pl_domain = entry->domain;
    ctx.pl_vts = entry->title_set;
    ctx.pl_pgc_index = entry->pgc_index;
    ctx.pl_pgc = entry->pgc;
    ctx.pl_cell = 0;
    ctx.pl_title_number = (entry->domain == "VTST") ? entry->title_number : 0;

    // System registers describing the current title/PGC.
    vm.SPRM[6] = (uint16_t)(entry->pgc_index + 1);
    if (entry->domain == "VTST") {
        vm.SPRM[5] = entry->title_number ? entry->title_number : 1;
        if (ctx.tt_srpt_loaded) {
            for (size_t i = 0; i < ctx.tt_srpt.entries.size(); i++) {
                const TT_SRP& t = ctx.tt_srpt.entries[i];
                if (t.vts_number == entry->title_set && t.vts_ttn == entry->title_number) {
                    vm.SPRM[4] = (uint16_t)(i + 1);
                    break;
                }
            }
        }
    }

    VM_ExecResult r = vm.execute_list(entry->pgc.command_table.pre_commands, 0);
    if (r.action == VM_Action::Exit) { player_stop(ctx); return false; }
    if (r.action == VM_Action::Link || r.action == VM_Action::Jump ||
        r.action == VM_Action::Call) {
        return player_follow_nav(ctx, drive, parser, vm, r, logs, depth + 1);
    }

    if (entry->pgc.number_of_cells == 0) {
        logs.push_back("[PLAYER] PGC has no cells and no pre-command navigation");
        return false;
    }

    int cell = 0;
    if (!entry->pgc.program_map.empty()) {
        int prog = (start_program > 0) ? start_program : 1;
        if (prog >= 1 && prog <= (int)entry->pgc.program_map.size()) {
            int c = (int)entry->pgc.program_map[prog - 1].entry_cell_number - 1;
            if (c >= 0 && c < (int)entry->pgc.cells_playback.size()) cell = c;
        }
    }
    return player_load_cell(ctx, drive, parser, vm, cell, logs, depth + 1);
}

static void player_start(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                         DVD_VM& vm, std::vector<std::string>& logs) {
    cdg_stop(ctx);
    player_stop(ctx);
    if (ctx.bv_audio_dev)
        SDL_PauseAudioDevice((SDL_AudioDeviceID)ctx.bv_audio_dev, 0);
    vm.reset();
    logs.push_back("[PLAYER] Starting runtime...");

    PGC_UI_Entry* candidates[8] = {};
    int nc = 0;
    auto add = [&](PGC_UI_Entry* e) { if (e && nc < 8) candidates[nc++] = e; };

    // "Start from menu" = open on the first real menu PGC. Otherwise follow the
    // disc's authored First Play chain (the standard DVD behaviour).
    if (!ctx.pl_start_from_menu)
        add(player_find_pgc(ctx, "FirstPlay", 0, 0));

    // Prefer an actual menu PGC (one that has cells) so the player can open on
    // the menu instead of a First-Play intro that may jump into a title.
    for (int vts = 1; vts <= 9; vts++) {
        for (auto& e : ctx.pgc_entries) {
            if (e.domain == "VTSM" && e.title_set == vts &&
                e.pgc.number_of_cells > 0) {
                add(&e);
                break;
            }
        }
    }
    add(player_find_pgc(ctx, "FirstPlay", 0, 0));
    for (auto& e : ctx.pgc_entries)
        if (e.domain == "VMGM" && e.pgc.number_of_cells > 0) { add(&e); break; }
    for (int vts = 1; vts <= 9; vts++)
        add(player_find_entry_pgc(ctx, "VTSM", vts, 3));
    for (auto& e : ctx.pgc_entries)
        if (e.domain == "VTST") { add(&e); break; }

    ctx.pl_active = true;
    ctx.pl_paused = false;

    for (int i = 0; i < nc; i++) {
        if (player_enter_pgc(ctx, drive, parser, vm, candidates[i], logs, 0) &&
            ctx.pl_video_ready) {
            return;
        }
    }

    logs.push_back("[PLAYER] Could not start playback (no playable PGC).");
    if (!ctx.pl_video_ready) ctx.pl_paused = true;
}

static void player_tick(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                        DVD_VM& vm, double now) {
    if (!ctx.pl_active) return;

    // Paused: freeze video, audio (device paused by player_set_paused) and any
    // pending Realism-mode transition so nothing advances while stopped.
    if (ctx.pl_paused) {
        if (ctx.pl_nav_pending) {
            double ref = (ctx.pl_last_real > 0.0) ? ctx.pl_last_real : now;
            double pdt = now - ref;
            if (pdt > 0.0) ctx.pl_nav_delay_until += pdt;
        }
        ctx.pl_last_real = now;
        return;
    }

    // Clear a transient action highlight once its minimum display time ends
    // (only relevant for non-navigating buttons).
    if (ctx.pl_action_button >= 0 && !ctx.pl_nav_pending &&
        now >= ctx.pl_action_until) {
        ctx.pl_action_button = -1;
    }

    // Realism mode: freeze the current picture while the "virtual laser" seeks
    // and reads the target, then perform the deferred transition. Keep
    // refreshing the subpicture so the pressed button shows its action colors.
    if (ctx.pl_nav_pending) {
        if (!ctx.pl_video_rgba.empty()) {
            player_render_spu(ctx, drive);
            player_compose_and_upload(ctx);
        }
        if (now >= ctx.pl_nav_delay_until) {
            ctx.pl_nav_pending = false;
            ctx.pl_action_button = -1;
            VM_ExecResult r = ctx.pl_pending_nav;
            player_follow_nav(ctx, drive, parser, vm, r, ctx.informer_logs, 0);
        }
        return;
    }

    if (!ctx.pl_video_ready) return;

    int64_t bound = (ctx.pl_cell_end > ctx.pl_cell_start) ? ctx.pl_cell_end : -1;

    // PTS-driven playback clock. This keeps slideshow-like video (e.g. the
    // karaoke disc: 21 frames spread over 200 seconds) in real time, while
    // still playing ordinary CFR video correctly. Falls back to the stream
    // frame interval when timestamps are missing/duplicated.
    if (ctx.pl_last_real == 0.0) ctx.pl_last_real = now;
    double dt = now - ctx.pl_last_real;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.25) dt = 0.25; // don't fast-forward after a stall/pause
    ctx.pl_last_real = now;
    ctx.pl_play_clock += dt;

    auto current_ptm = [&]() -> int64_t {
        int64_t base = ctx.pl_base_pts;
        if (!ctx.pl_navs.empty() && ctx.pl_navs[0].vobu_s_ptm != 0)
            base = (int64_t)ctx.pl_navs[0].vobu_s_ptm;
        return base + (int64_t)(ctx.pl_play_clock * 90000.0);
    };

    // Incremental NAV/SPU scan, kept ahead of the *time-based* playback
    // position (not the sparse video-frame position, which would let subtitles
    // run out of already-scanned data on slideshow-like karaoke video).
    if (ctx.pl_scan_rel < ctx.pl_scan_end) {
        uint32_t anchor_rel = (uint32_t)(ctx.pl_cur_pos / 2048);
        if (ctx.pl_ptm_valid && !ctx.pl_navs.empty()) {
            int64_t cur = current_ptm();
            size_t lo = 0, hi = ctx.pl_navs.size();
            while (lo < hi) {
                size_t mid = (lo + hi) / 2;
                if ((int64_t)ctx.pl_navs[mid].vobu_s_ptm <= cur) lo = mid + 1;
                else hi = mid;
            }
            uint32_t lba = (lo > 0) ? ctx.pl_navs[lo - 1].lba
                                    : ctx.pl_navs[0].lba;
            if (lba >= ctx.pl_vob_start) anchor_rel = lba - ctx.pl_vob_start;
        }
        uint32_t limit = anchor_rel + 2048;
        if (limit > ctx.pl_scan_end) limit = ctx.pl_scan_end;
        if (ctx.pl_scan_rel < limit) {
            uint32_t scan_end = std::min(limit, ctx.pl_scan_rel + 32);
            VOB_Stats st;
            if (ctx.pl_scanner &&
                ctx.pl_scanner->parse_vob_range(ctx.pl_vob, ctx.pl_scan_rel,
                                                scan_end, st, true)) {
                for (const auto& n : st.nav_pack_details) {
                    if (!ctx.pl_navs.empty() && n.vobu_s_ptm <= ctx.pl_last_nav_ptm)
                        ctx.pl_ptm_valid = false;
                    ctx.pl_last_nav_ptm = n.vobu_s_ptm;
                    ctx.pl_navs.push_back(n);
                }
                ctx.pl_spus.insert(ctx.pl_spus.end(),
                                   st.subpicture_pack_details.begin(),
                                   st.subpicture_pack_details.end());
                ctx.pl_spus_have_pts = ctx.pl_spus_have_pts || st.subpicture_has_pts;
            }
            ctx.pl_scan_rel = scan_end;
        }
    }

    auto reset_clock = [&]() {
        ctx.pl_base_pts_set = false;
        ctx.pl_base_pts = 0;
        ctx.pl_last_pts = 0;
        ctx.pl_play_clock = 0.0;
        ctx.pl_prev_display_time = 0.0;
        ctx.pl_has_pending = false;
        ctx.pl_video_eof = false;
        ctx.pl_audio_eof = false;
        ctx.pl_audio_eof_clock = -1.0;
        ctx.pl_cur_pos = ctx.pl_cell_start;
        if (ctx.pl_audio_ready) ctx.pl_audio_dec.seek_byte(ctx.pl_cell_start);
        if (ctx.bv_audio_dev) SDL_ClearQueuedAudio(ctx.bv_audio_dev);
        ctx.pl_audio_queued_total = 0;
        ctx.pl_audio_base_clock = 0.0;
        ctx.pl_audio_resync_ptm = -1;
    };

    auto handle_cell_end = [&]() -> bool {
        uint8_t ccn = (ctx.pl_cell < (int)ctx.pl_pgc.cells_playback.size())
                          ? ctx.pl_pgc.cells_playback[ctx.pl_cell].cell_command_number
                          : 0;
        if (ccn > 0 && ccn <= ctx.pl_pgc.command_table.cell_commands.size()) {
            VM_ExecResult cr = vm.execute_instruction(
                ctx.pl_pgc.command_table.cell_commands[ccn - 1].raw);
            if (cr.action == VM_Action::Link || cr.action == VM_Action::Jump ||
                cr.action == VM_Action::Call) {
                if (cr.link_target == LinkTarget::LinkTopCell) {
                    ctx.pl_video.seek_byte(ctx.pl_cell_start);
                    reset_clock();
                    return false;
                }
                player_request_nav(ctx, drive, parser, vm, cr, ctx.informer_logs);
                return true;
            }
        }
        // Advance through this PGC's cells first, then run its post commands.
        // This applies to menus/intros too (e.g. a warning PGC whose last cell
        // links to the next PGC from a post command).
        int next = ctx.pl_cell + 1;
        if (next < (int)ctx.pl_pgc.cells_playback.size()) {
            player_load_cell(ctx, drive, parser, vm, next, ctx.informer_logs, 0);
            return true;
        }
        VM_ExecResult r = vm.execute_list(ctx.pl_pgc.command_table.post_commands, 0);
        if (r.action == VM_Action::Link || r.action == VM_Action::Jump ||
            r.action == VM_Action::Call) {
            player_request_nav(ctx, drive, parser, vm, r, ctx.informer_logs);
            return true;
        }
        // No navigation: menus without an explicit loop keep looping; titles end.
        if (ctx.pl_domain != "VTST") {
            // Guard against an unreadable cell (e.g. a scratched disc) that
            // yields no frames and would otherwise retry forever.
            if (ctx.pl_video_ok && ctx.pl_cell_loops >= 3) {
                ctx.pl_paused = true;
                ctx.pl_status += " [read error]";
                return true;
            }
            ctx.pl_cell_loops++;
            ctx.pl_video.seek_byte(ctx.pl_cell_start);
            reset_clock();
            return false;
        }
        ctx.pl_paused = true;
        ctx.pl_status += " [end]";
        return true;
    };

    bool new_video = false;
    if (ctx.pl_video_ok && !ctx.pl_video_eof) {
        int budget = 8;
        while (budget-- > 0) {
            if (!ctx.pl_has_pending) {
                Video_Frame vf;
                if (!ctx.pl_video.next_frame(vf, bound)) {
                    // Video reached the cell end. Hold the last frame until the
                    // authored duration (and, for titles, until audio ends) before
                    // running cell/post commands.
                    ctx.pl_video_eof = true;
                    break;
                }
                if (vf.width > 0 && vf.height > 0) {
                    ctx.pl_w = vf.width;
                    ctx.pl_h = vf.height;
                }
                ctx.pl_pending = std::move(vf);
                ctx.pl_pending_pos = ctx.pl_video.frame_position();

                int64_t pts = ctx.pl_video.frame_pts();
                bool pts_ok = (pts > 0 && (ctx.pl_last_pts == 0 || pts > ctx.pl_last_pts));
                double t;
                if (pts_ok) {
                    if (!ctx.pl_base_pts_set) {
                        ctx.pl_base_pts = pts;
                        ctx.pl_base_pts_set = true;
                    }
                    t = (double)(pts - ctx.pl_base_pts) / 90000.0;
                } else {
                    t = ctx.pl_prev_display_time + ctx.pl_frame_interval;
                }
                ctx.pl_last_pts = pts;
                if (t < ctx.pl_prev_display_time) t = ctx.pl_prev_display_time;
                ctx.pl_pending_time = t;
                ctx.pl_has_pending = true;
            }

            if (ctx.pl_play_clock + 1e-6 < ctx.pl_pending_time) break;

            ctx.pl_video_rgba = std::move(ctx.pl_pending.rgba);
            ctx.pl_cur_pos = ctx.pl_pending_pos;
            ctx.pl_prev_display_time = ctx.pl_pending_time;
            ctx.pl_has_pending = false;
            new_video = true;
        }
    }
    if (new_video) ctx.pl_cell_loops = 0;

    // Current NAV / subpicture for the displayed frame.
    int64_t rel_sector = ctx.pl_cur_pos / 2048;
    int64_t abs_lba = (int64_t)ctx.pl_vob_start + rel_sector;
    uint32_t nav_lba = 0, next_nav = 0, spu_lba = 0;
    if (!ctx.pl_navs.empty()) {
        bool by_time = ctx.pl_ptm_valid && ctx.pl_base_pts_set;
        if (by_time) {
            // Accurate VOBU/subtitle timing even when video frames are sparse
            // (e.g. karaoke: 21 frames over 200 s but NAVs every ~0.48 s).
            int64_t cur_ptm = current_ptm();
            size_t lo = 0, hi = ctx.pl_navs.size();
            while (lo < hi) {
                size_t mid = (lo + hi) / 2;
                if ((int64_t)ctx.pl_navs[mid].vobu_s_ptm <= cur_ptm) lo = mid + 1;
                else hi = mid;
            }
            if (lo > 0) {
                nav_lba = ctx.pl_navs[lo - 1].lba;
                if (lo < ctx.pl_navs.size()) next_nav = ctx.pl_navs[lo].lba;
            } else {
                nav_lba = ctx.pl_navs[0].lba;
                if (ctx.pl_navs.size() > 1) next_nav = ctx.pl_navs[1].lba;
            }
        } else {
            auto it = std::upper_bound(ctx.pl_navs.begin(), ctx.pl_navs.end(),
                (uint32_t)abs_lba,
                [](uint32_t v, const VOB_Nav_Pack_Info& n) { return v < n.lba; });
            if (it != ctx.pl_navs.begin()) nav_lba = std::prev(it)->lba;
            if (it != ctx.pl_navs.end()) next_nav = it->lba;
        }
    }
    if (!ctx.pl_spus.empty()) {
        // Titles: switch subpictures by their PES presentation timestamp, like a
        // real decoder. The old VOBU-based heuristic switched to the first SPU
        // stored in a VOBU even when its PTS was later, making karaoke lyrics
        // jump early by up to one VOBU (~0.3-0.5 s).
        bool pts_timed = (ctx.pl_domain == "VTST") && ctx.pl_spus_have_pts &&
                         ctx.pl_ptm_valid;
        if (pts_timed) {
            int want_substream = -1;
            int s = vm.SPRM[2] & 0x3F;
            if (s < 32) want_substream = 0x20 + s;
            int64_t cur = current_ptm();
            int best = -1;
            // Scanned list is sorted by LBA/PTS; scan back from the newest and
            // stop at the most recent SPU whose PTS is already due.
            for (size_t k = ctx.pl_spus.size(); k-- > 0; ) {
                const VOB_Subpicture_Pack_Info& sp = ctx.pl_spus[k];
                if (!sp.has_pts) continue;
                if (want_substream >= 0 && sp.substream != (uint8_t)want_substream) continue;
                if ((int64_t)sp.pts <= cur) { best = (int)k; break; }
            }
            if (best >= 0) spu_lba = ctx.pl_spus[best].lba;
            else spu_lba = ctx.pl_spu_lba; // nothing due yet / scan behind
        } else {
            // Menus (and discs without PTS): keep the first subpicture inside
            // the current VOBU, persisting the active one when there is none.
            if (nav_lba != 0) {
                auto it = std::lower_bound(ctx.pl_spus.begin(), ctx.pl_spus.end(), nav_lba,
                    [](const VOB_Subpicture_Pack_Info& s, uint32_t v) { return s.lba < v; });
                if (it != ctx.pl_spus.end() && (next_nav == 0 || it->lba < next_nav))
                    spu_lba = it->lba;
            }
            if (spu_lba == 0) spu_lba = ctx.pl_spu_lba;
        }
    }
    // In titles, SPRM2 controls whether subtitles are shown. Menus always draw
    // their SPU (button highlights), so only gate the title domain.
    if (ctx.pl_domain == "VTST" && !subpicture_display_enabled(vm.SPRM[2])) {
        spu_lba = 0;
    }

    bool need_compose = new_video || ctx.pl_rgba.empty() || ctx.pl_enh_dirty;

    if (nav_lba != 0 && nav_lba != ctx.pl_rendered_nav) {
        VOB_Parser vp(drive);
        VOB_PCI pci;
        VOB_DSI dsi;
        if (vp.parse_nav_pack_at(nav_lba, pci, dsi)) {
            ctx.pl_pci = pci;
            ctx.pl_nav_lba = nav_lba;
            ctx.pl_has_pci = pci.btn_ns > 0;

            // Detect a button-layout change (e.g. a new page of a multi-picture
            // menu) and re-initialise the highlight from SPRM 8 / btn_sn.
            uint64_t sig = 1469598103934665603ull;
            auto mix = [&](uint64_t v) { sig ^= v; sig *= 1099511628211ull; };
            mix(pci.btn_ns);
            mix(pci.btn_sn);
            for (const VOB_PCI::Button& b : pci.buttons) {
                mix(b.start_x); mix(b.start_y); mix(b.end_x); mix(b.end_y);
                mix(b.btn_coln);
            }
            if (sig != ctx.pl_nav_sig) {
                ctx.pl_nav_sig = sig;
                ctx.pl_highlight = -1;
            }

            if (ctx.pl_highlight < 0) {
                int hb = (int)(vm.SPRM[8] / 1024);
                if (hb >= 1 && hb <= pci.btn_ns)
                    ctx.pl_highlight = hb - 1;
                else
                    ctx.pl_highlight = (pci.btn_sn >= 1 && pci.btn_sn <= pci.btn_ns)
                                           ? pci.btn_sn - 1 : 0;
            }
            if (pci.btn_ns > 0 && ctx.pl_highlight >= 0 &&
                ctx.pl_highlight < (int)pci.btn_ns) {
                vm.SPRM[8] = (uint16_t)((ctx.pl_highlight + 1) * 1024);
            }
            ctx.pl_rendered_highlight = -1;
            need_compose = true;
        }
        ctx.pl_rendered_nav = nav_lba;
    }

    if (spu_lba != ctx.pl_rendered_spu ||
        ctx.pl_highlight != ctx.pl_rendered_highlight ||
        ctx.pl_action_button != ctx.pl_rendered_action) {
        ctx.pl_spu_lba = spu_lba;
        ctx.pl_rendered_spu = spu_lba;
        ctx.pl_rendered_highlight = ctx.pl_highlight;
        ctx.pl_rendered_action = ctx.pl_action_button;
        player_render_spu(ctx, drive);
        need_compose = true;
    }

    if (need_compose) player_compose_and_upload(ctx);

    // Audio: switch streams (karaoke guide vocal), keep a healthy buffer and
    // resync forward if the audio falls behind the playback clock.
    if (ctx.pl_audio && ctx.pl_audio_ready) {
        SDL_AudioDeviceID dev = audio_preview_device(ctx);
        if (dev) {
            int want_stream = (int)vm.SPRM[1];
            if (want_stream < 0) want_stream = 0;
            if (want_stream != ctx.pl_audio_stream) {
                int64_t cur = current_ptm();
                // Use the current VOBU position (time-aligned) rather than a
                // PTS: compilation VOBs can restart PTS per song, so a PTS
                // seek may jump to another track. Fall back to the last audio
                // packet / video frame position.
                int64_t seek_pos = 0;
                if (ctx.pl_nav_lba >= ctx.pl_vob_start)
                    seek_pos = (int64_t)(ctx.pl_nav_lba - ctx.pl_vob_start) * 2048;
                if (seek_pos <= 0)
                    seek_pos = ctx.pl_audio_dec.last_byte_position();
                if (seek_pos <= 0) seek_pos = ctx.pl_cur_pos;
                if (seek_pos <= 0) seek_pos = ctx.pl_cell_start;
                ctx.pl_audio_dec.close();
                bool opened = ctx.pl_audio_dec.open(ctx.pl_audio_path, 48000, 2,
                                                    want_stream) &&
                              ctx.pl_audio_dec.has_audio();
                bool seek_ok = false;
                if (opened) {
                    // Seek by byte position: on multi-song VOBs a PTS seek can
                    // land at the start of the file (i.e. another song).
                    seek_ok = ctx.pl_audio_dec.seek_byte(seek_pos);
                    if (!seek_ok && ctx.pl_ptm_valid)
                        seek_ok = ctx.pl_audio_dec.seek_ptm(cur);
                }
                if (opened && seek_ok) {
                    ctx.pl_audio_stream = want_stream;
                    ctx.pl_audio_eof = false;
                    ctx.pl_audio_eof_clock = -1.0;
                    SDL_ClearQueuedAudio(dev);
                    ctx.pl_audio_queued_total = 0;
                    ctx.pl_audio_base_clock = ctx.pl_play_clock;
                    ctx.pl_audio_resync_ptm = cur;
                } else {
                    ctx.pl_audio_dec.open(ctx.pl_audio_path, 48000, 2,
                                          ctx.pl_audio_stream);
                    bool reseek = ctx.pl_audio_dec.seek_byte(seek_pos);
                    if (!reseek && ctx.pl_ptm_valid)
                        ctx.pl_audio_dec.seek_ptm(cur);
                    ctx.pl_audio_eof = false;
                    ctx.pl_audio_eof_clock = -1.0;
                    SDL_ClearQueuedAudio(dev);
                    ctx.pl_audio_queued_total = 0;
                    ctx.pl_audio_base_clock = ctx.pl_play_clock;
                    ctx.pl_audio_resync_ptm = cur;
                }
            }

            const Uint32 target = 48000u * 4u * 400u / 1000u; // ~400 ms
            Uint32 queued = SDL_GetQueuedAudioSize(dev);
            int abudget = (ctx.pl_audio_resync_ptm >= 0) ? 400 : 24;
            while (!ctx.pl_audio_eof && queued < target && abudget-- > 0) {
                Audio_Samples s;
                bool ok = ctx.pl_audio_dec.next_samples(s, bound);
                if (!ok) {
                    if (ctx.pl_domain != "VTST") {
                        if (!ctx.pl_audio_dec.seek_byte(ctx.pl_cell_start)) break;
                        ok = ctx.pl_audio_dec.next_samples(s, bound);
                    } else {
                        ctx.pl_audio_eof = true;
                        ctx.pl_audio_eof_clock = ctx.pl_play_clock;
                        break;
                    }
                }
                if (!ok || s.pcm.empty()) break;
                // After an audio-track switch we may have restarted at the
                // start of the current VOBU. Drop samples until we reach the
                // current video PTS so audio lines up with the picture/subs.
                if (ctx.pl_audio_resync_ptm >= 0) {
                    int64_t pts = ctx.pl_audio_dec.last_frame_pts();
                    if (pts >= 0 && pts < ctx.pl_audio_resync_ptm) continue;
                    ctx.pl_audio_resync_ptm = -1;
                }
                SDL_QueueAudio(dev, s.pcm.data(), (Uint32)s.pcm.size());
                ctx.pl_audio_queued_total += s.pcm.size();
                queued += (Uint32)s.pcm.size();
            }

        }
    }

    // End of a cell: once the video is done, hold the last frame until the
    // authored cell duration / still time (and, for titles, until the audio
    // stream and queued samples finish) before running cell/post commands.
    if (ctx.pl_video_eof || !ctx.pl_video_ok) {
        double still_sec = 0.0;
        if (ctx.pl_cell >= 0 && ctx.pl_cell < (int)ctx.pl_pgc.cells_playback.size()) {
            uint8_t st = ctx.pl_pgc.cells_playback[ctx.pl_cell].cell_still_time;
            still_sec = (st == 0xFF) ? 1e9 : (double)st;
        }
        double need = std::max(ctx.pl_cell_duration, still_sec);
        bool done = (need <= 0.0) || (ctx.pl_play_clock >= need);

        if (done && ctx.pl_domain == "VTST" &&
            ctx.pl_audio_ready && ctx.bv_audio_dev) {
            done = ctx.pl_audio_eof;
            if (done) {
                SDL_AudioDeviceID dev = (SDL_AudioDeviceID)ctx.bv_audio_dev;
                bool still_queued = SDL_GetQueuedAudioSize(dev) > 0;
                bool drain_timeout =
                    ctx.pl_audio_eof_clock >= 0.0 &&
                    ctx.pl_play_clock - ctx.pl_audio_eof_clock > 1.5;
                if (still_queued && !drain_timeout) done = false;
            }
        }
        if (done) {
            if (handle_cell_end()) return;
        }
    }
}

static void player_set_highlight(UI_Context& ctx, DVD_VM& vm, int idx) {
    if (!ctx.pl_has_pci || idx < 0 || idx >= (int)ctx.pl_pci.buttons.size()) return;
    int cur = ctx.pl_highlight;
    ctx.pl_highlight = idx;
    vm.SPRM[8] = (uint16_t)((idx + 1) * 1024);
    if (cur != idx) ctx.pl_rendered_highlight = -1;
}

static void player_move_highlight(UI_Context& ctx, DVD_VM& vm, int dx, int dy) {
    if (!ctx.pl_has_pci || ctx.pl_highlight < 0 ||
        ctx.pl_highlight >= (int)ctx.pl_pci.buttons.size()) return;
    const auto& bs = ctx.pl_pci.buttons;
    int hi = ctx.pl_highlight;
    int hx = ((int)bs[hi].start_x + (int)bs[hi].end_x) / 2;
    int hy = ((int)bs[hi].start_y + (int)bs[hi].end_y) / 2;
    int best = -1;
    double best_score = 1e18;
    const int eps = 4;
    for (int j = 0; j < (int)bs.size(); j++) {
        if (j == hi) continue;
        int jx = ((int)bs[j].start_x + (int)bs[j].end_x) / 2;
        int jy = ((int)bs[j].start_y + (int)bs[j].end_y) / 2;
        int ddx = jx - hx, ddy = jy - hy;
        if (dx > 0 && ddx <= eps) continue;
        if (dx < 0 && ddx >= -eps) continue;
        if (dy > 0 && ddy <= eps) continue;
        if (dy < 0 && ddy >= -eps) continue;
        int adx = ddx < 0 ? -ddx : ddx;
        int ady = ddy < 0 ? -ddy : ddy;
        double primary = (dx != 0) ? (double)adx : (double)ady;
        double perp = (dx != 0) ? (double)ady : (double)adx;
        double score = primary + 0.6 * perp;
        if (score < best_score) { best_score = score; best = j; }
    }
    if (best >= 0) player_set_highlight(ctx, vm, best);
}

static void player_activate(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                            DVD_VM& vm, std::vector<std::string>& logs) {
    if (ctx.pl_nav_pending) return; // already "reading" the next block
    if (!ctx.pl_has_pci || ctx.pl_highlight < 0 ||
        ctx.pl_highlight >= (int)ctx.pl_pci.buttons.size()) return;
    player_set_highlight(ctx, vm, ctx.pl_highlight);
    // Show the button's "action" color scheme (SL_COLI bytes 4-7) while it is
    // pressed. It stays visible for at least a short moment, and for the whole
    // Realism-mode read pause, before the transition happens.
    ctx.pl_action_button = ctx.pl_highlight;
    ctx.pl_action_until = ImGui::GetTime() + 0.35;
    const VOB_PCI::Button& b = ctx.pl_pci.buttons[ctx.pl_highlight];
    VM_ExecResult r = vm.execute_instruction(b.command);
    int btn = (int)(vm.SPRM[8] / 1024);
    if (btn >= 1 && btn <= (int)ctx.pl_pci.buttons.size())
        ctx.pl_highlight = btn - 1;
    if (r.action == VM_Action::Link || r.action == VM_Action::Jump ||
        r.action == VM_Action::Call) {
        player_request_nav(ctx, drive, parser, vm, r, logs);
    }
}

static void player_draw(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                        DVD_VM& vm, std::vector<std::string>& logs) {
    if (!ctx.pl_active) return;

    // Keyboard navigation for menus: arrows move the highlight, Enter/Space
    // activates, number keys jump directly to a button. Ignore input while a
    // Realism-mode read is in progress.
    if (!ctx.pl_nav_pending && !ImGui::GetIO().WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))  player_move_highlight(ctx, vm, -1, 0);
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) player_move_highlight(ctx, vm, 1, 0);
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))    player_move_highlight(ctx, vm, 0, -1);
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))  player_move_highlight(ctx, vm, 0, 1);
        if (ImGui::IsKeyPressed(ImGuiKey_Enter) ||
            ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) {
            player_activate(ctx, drive, parser, vm, logs);
        }
        for (int n = 0; n < 9; n++) {
            if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + n)))
                player_set_highlight(ctx, vm, n);
        }
    }

    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoBringToFrontOnFocus |
                             ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBackground;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##PlayerSurface", nullptr, flags);
    ImGui::PopStyleVar();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    float scale = 1.0f;
    if (ctx.pl_w > 0 && ctx.pl_h > 0) {
        float sx = avail.x / (float)ctx.pl_w;
        float sy = avail.y / (float)ctx.pl_h;
        scale = sx < sy ? sx : sy;
        if (scale <= 0.0f) scale = 1.0f;
    }
    ImVec2 img_size((float)ctx.pl_w * scale, (float)ctx.pl_h * scale);
    ImVec2 origin = vp->Pos;
    ImVec2 img_pos(origin.x + (avail.x - img_size.x) * 0.5f,
                   origin.y + (avail.y - img_size.y) * 0.5f);

    ImGui::SetCursorScreenPos(img_pos);
    if (ctx.pl_texture) {
        ImGui::Image((ImTextureID)(intptr_t)ctx.pl_texture, img_size);
    } else {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(img_pos, ImVec2(img_pos.x + img_size.x, img_pos.y + img_size.y),
                          IM_COL32(16, 16, 18, 255));
        ImGui::Dummy(img_size);
    }

    bool window_hovered = ImGui::IsWindowHovered();

    if (!ctx.pl_nav_pending && ctx.pl_has_pci && !ctx.pl_pci.buttons.empty()) {
        ImVec2 mouse = ImGui::GetMousePos();
        ImVec2 mdelta = ImGui::GetIO().MouseDelta;
        bool mouse_moved = mdelta.x != 0.0f || mdelta.y != 0.0f;
        for (size_t bi = 0; bi < ctx.pl_pci.buttons.size(); bi++) {
            const VOB_PCI::Button& b = ctx.pl_pci.buttons[bi];
            ImVec2 r0(img_pos.x + (float)b.start_x * scale,
                      img_pos.y + (float)b.start_y * scale);
            ImVec2 r1(img_pos.x + (float)b.end_x * scale,
                      img_pos.y + (float)b.end_y * scale);
            bool hovered = window_hovered && mouse.x >= r0.x && mouse.x <= r1.x &&
                           mouse.y >= r0.y && mouse.y <= r1.y;
            if (hovered) {
                // Mouse takes over only while it actually moves, so keyboard
                // navigation is not immediately overridden by a resting cursor.
                int idx = (int)bi;
                if ((mouse_moved || ImGui::IsMouseClicked(0)) && ctx.pl_highlight != idx)
                    player_set_highlight(ctx, vm, idx);
                if (ImGui::IsMouseClicked(0)) {
                    player_activate(ctx, drive, parser, vm, logs);
                    break;
                }
            }
        }
    }

    // Debug HUD (Player -> Debug Info).
    if (ctx.pl_show_debug) {
        ImGui::SetCursorScreenPos(ImVec2(vp->Pos.x + 16.0f, vp->Pos.y + 40.0f));
        ImGui::BeginGroup();
        ImGui::TextColored(ImVec4(1, 1, 1, 1), "%s", ctx.pl_status.c_str());
        ImGui::TextDisabled("%s | %.2f fps | audio %s | %s",
                            ctx.pl_paused ? "PAUSED" : "PLAYING",
                            ctx.pl_frame_interval > 0 ? 1.0 / ctx.pl_frame_interval : 0.0,
                            ctx.pl_audio_ready ? "on" : "off",
                            ctx.pl_vob.c_str());
        ImGui::EndGroup();
    }

    ImGui::End();
}

bool ui_player_smoke(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser, DVD_VM& vm,
                     const std::string& folder, int frames, std::vector<std::string>& out,
                     int target_vts, int target_pgcn, int target_program,
                     bool preserve_iso) {
    if (!drive.mount_folder(folder, preserve_iso)) return false;
    ctx.pl_is_dump = true;
    VMG_Header vmg{};
    if (!parser.parse_vmg_manager(vmg)) return false;
    ctx.disc_name = vmg.provider_id;
    ctx.pgc_entries.clear();
    ctx.tt_srpt = TT_SRPT{};
    ctx.tt_srpt_loaded = false;

    if (vmg.tt_srpt_start)
        ctx.tt_srpt_loaded = parser.parse_tt_srpt(vmg.tt_srpt_start, ctx.tt_srpt);

    // FirstPlay PGC.
    if (vmg.start_addr_fp_pgc) {
        PGC_UI_Entry e;
        e.domain = "FirstPlay";
        e.title_set = 0;
        e.lu_index = -1;
        e.pgc_index = 0;
        e.is_entry_pgc = true;
        if (parser.parse_pgc_body(drive.get_file_start_lba("VIDEO_TS.IFO"),
                                  vmg.start_addr_fp_pgc, e.pgc))
            ctx.pgc_entries.push_back(std::move(e));
    }

    // VMGM + VTSM + VTST PGCs.
    if (vmg.vmgm_pgci_ut_start) {
        PGCI_UT ut{};
        if (parser.parse_vmgm_pgci_ut(vmg.vmgm_pgci_ut_start, ut)) {
            uint32_t base = drive.get_file_start_lba("VIDEO_TS.IFO") + vmg.vmgm_pgci_ut_start;
            for (auto& lu : ut.lus)
                for (size_t i = 0; i < lu.pgcs.size(); i++) {
                    PGC_UI_Entry e;
                    e.domain = "VMGM";
                    e.title_set = 0;
                    e.lu_index = -1;
                    e.pgc_index = (int)i;
                    e.is_entry_pgc = lu.pgcs[i].is_entry_pgc;
                    e.menu_type = lu.pgcs[i].menu_type;
                    if (parser.parse_pgc_body(base, lu.lu_offset + lu.pgcs[i].pgc_offset, e.pgc))
                        ctx.pgc_entries.push_back(std::move(e));
                }
        }
    }
    for (int vts = 1; vts <= 9; vts++) {
        char ifo[32];
        std::snprintf(ifo, sizeof(ifo), "VTS_%02d_0.IFO", vts);
        uint32_t vb = drive.get_file_start_lba(ifo);
        if (vb == 0xFFFFFFFF) continue;
        VTS_Header vh{};
        if (!parser.parse_vts_manager(ifo, vh)) continue;
        if (vh.vtsm_pgci_ut_start) {
            PGCI_UT ut{};
            if (parser.parse_vtsm_pgci_ut(vh.vtsm_pgci_ut_start, ut)) {
                uint32_t base = vb + vh.vtsm_pgci_ut_start;
                for (auto& lu : ut.lus)
                    for (size_t i = 0; i < lu.pgcs.size(); i++) {
                        PGC_UI_Entry e;
                        e.domain = "VTSM";
                        e.title_set = vts;
                        e.lu_index = -1;
                        e.pgc_index = (int)i;
                        e.is_entry_pgc = lu.pgcs[i].is_entry_pgc;
                        e.menu_type = lu.pgcs[i].menu_type;
                        if (parser.parse_pgc_body(base, lu.lu_offset + lu.pgcs[i].pgc_offset, e.pgc))
                            ctx.pgc_entries.push_back(std::move(e));
                    }
            }
        }
        if (vh.vts_pgci_start) {
            VTS_PGCI pg{};
            if (parser.parse_vts_pgci(vh.vts_pgci_start, pg)) {
                uint32_t base = vb + vh.vts_pgci_start;
                for (size_t i = 0; i < pg.entries.size(); i++) {
                    PGC_UI_Entry e;
                    e.domain = "VTST";
                    e.title_set = vts;
                    e.lu_index = -1;
                    e.pgc_index = (int)i;
                    e.is_entry_pgc = pg.entries[i].is_entry_pgc;
                    e.title_number = pg.entries[i].title_number;
                    if (parser.parse_pgc_body(base, pg.entries[i].pgc_offset, e.pgc))
                        ctx.pgc_entries.push_back(std::move(e));
                }
            }
        }
    }

    if (target_pgcn > 0) {
        ctx.pl_active = true;
        ctx.pl_paused = false;
        PGC_UI_Entry* target = player_find_pgc(ctx, "VTST", target_vts, target_pgcn - 1);
        if (!target) target = player_find_pgc(ctx, "VTSM", target_vts, target_pgcn - 1);
        if (target)
            player_enter_pgc(ctx, drive, parser, vm, target, out, 0, target_program);
        else
            out.push_back("[SMOKE] target PGC not found");
    } else {
        player_start(ctx, drive, parser, vm, out);
    }
    double t = 0.0;
    double zero_since = -1.0, max_gap = 0.0, max_gap_at = 0.0;
    std::string last_status = ctx.pl_status;
    for (int i = 0; i < frames; i++) {
        t += 0.016;
        player_tick(ctx, drive, parser, vm, t);
        if (ctx.pl_status != last_status) {
            out.push_back("[SMOKE] t=" + std::to_string(t) +
                          " status=" + ctx.pl_status);
            last_status = ctx.pl_status;
        }
        bool has_spu = false;
        for (size_t k = 3; k < ctx.pl_spu_rgba.size(); k += 4)
            if (ctx.pl_spu_rgba[k]) { has_spu = true; break; }
        if (t > 2.0 && !has_spu) {
            if (zero_since < 0.0) {
                zero_since = t;
            }
        } else if (has_spu && zero_since >= 0.0) {
            double g = t - zero_since;
            if (g > max_gap) { max_gap = g; max_gap_at = zero_since; }
            if (g > 0.2 && !ctx.pl_spu_rgba.empty())
                out.push_back("[SMOKE] gap " + std::to_string(zero_since) +
                              ".." + std::to_string(t) + " (" +
                              std::to_string(g) + "s)");
            zero_since = -1.0;
        }
    }
    if (zero_since >= 0.0) {
        double g = t - zero_since;
        if (g > max_gap) { max_gap = g; max_gap_at = zero_since; }
    }

    // Per-button highlight check using the real runtime SPU/CLUT/PCI state.
    if (ctx.pl_active && ctx.pl_has_pci && !ctx.pl_pci.buttons.empty()) {
        for (size_t bi = 0; bi < ctx.pl_pci.buttons.size(); bi++) {
            ctx.pl_highlight = (int)bi;
            vm.SPRM[8] = (uint16_t)((bi + 1) * 1024);
            ctx.pl_rendered_highlight = -1;
            player_tick(ctx, drive, parser, vm, t + 0.016);
            const VOB_PCI::Button& b = ctx.pl_pci.buttons[bi];
            size_t in_rect = 0;
            for (int y = b.start_y; y <= (int)b.end_y && y < ctx.pl_h; y++) {
                for (int x = b.start_x; x <= (int)b.end_x && x < ctx.pl_w; x++) {
                    size_t idx = ((size_t)y * ctx.pl_w + x) * 4;
                    if (idx + 3 < ctx.pl_spu_rgba.size() && ctx.pl_spu_rgba[idx + 3])
                        in_rect++;
                }
            }
            out.push_back("[SMOKE] highlight btn" + std::to_string(bi + 1) +
                          " in_rect=" + std::to_string(in_rect));
        }
    }

    if (ctx.pl_has_pci && ctx.pl_pci.buttons.size() >= 2) {
        auto move = [&](int dx, int dy, int start) {
            ctx.pl_highlight = start;
            vm.SPRM[8] = (uint16_t)((start + 1) * 1024);
            player_move_highlight(ctx, vm, dx, dy);
            return ctx.pl_highlight;
        };
        out.push_back("[SMOKE] nav right 0->" + std::to_string(move(1, 0, 0)));
        out.push_back("[SMOKE] nav down 0->" + std::to_string(move(0, 1, 0)));
        out.push_back("[SMOKE] nav up 0->" + std::to_string(move(0, -1, 0)));
        out.push_back("[SMOKE] nav left 0->" + std::to_string(move(-1, 0, 0)));
    }

    out.push_back("[SMOKE] max_spu_gap=" + std::to_string(max_gap) +
                  "s at " + std::to_string(max_gap_at) + "s");
    size_t spu_px = 0;
    for (size_t i = 3; i < ctx.pl_spu_rgba.size(); i += 4)
        if (ctx.pl_spu_rgba[i]) spu_px++;
    out.push_back("[SMOKE] active=" + std::string(ctx.pl_active ? "1" : "0") +
                  " video=" + std::string(ctx.pl_video_ready ? "1" : "0") +
                  " vok=" + std::string(ctx.pl_video_ok ? "1" : "0") +
                  " spu_vis=" + std::to_string(spu_px) +
                  " audio=" + std::string(ctx.pl_audio_ready ? "1" : "0") +
                  " hl=" + std::to_string(ctx.pl_highlight) +
                  " status=" + ctx.pl_status);
    return ctx.pl_active && ctx.pl_video_ready;
}

static void ui_open_video_ts(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                             DVD_VM& vm, const std::string& folder,
                             bool preserve_iso = false, bool from_optical = false) {
    cdg_stop(ctx);
    ctx.pl_is_dump = !from_optical;
    if (!drive.mount_folder(folder, preserve_iso)) {
        ctx.current_status = "Status: ERROR (Invalid DVD Folder)";
        return;
    }
                        player_stop(ctx);
                        ctx.current_status = "Status: MOUNTED (" + std::filesystem::path(folder).filename().string() + ")";
                        ctx.informer_logs.clear();
                        ctx.vob_list_cache.clear();
                        ctx.pgc_entries.clear();
                        ctx.pgc_selected_index = -1;
                        ctx.tt_srpt = TT_SRPT{};
                        ctx.tt_srpt_loaded = false;
                        ctx.informer_logs.push_back("[UI] Media successfully attached. Initializing VMG Core parsing...");

                        VMG_Header vmg_header;
                        if (parser.parse_vmg_manager(vmg_header)) {
                            ctx.informer_logs.push_back("[UI] VMG Parsing completed successfully.");
                            ctx.disc_name = vmg_header.provider_id;
                            ctx.target_width = vmg_header.video_details.width;
                            ctx.target_height = vmg_header.video_details.height;

                            // ---- VMG tables ----
                            ctx.informer_logs.push_back("[UI] === Parsing VMG tables ===");

                            if (vmg_header.tt_srpt_start != 0) {
                                TT_SRPT tt;
                                if (parser.parse_tt_srpt(vmg_header.tt_srpt_start, tt)) {
                                    ctx.tt_srpt = tt;
                                    ctx.tt_srpt_loaded = true;
                                    for (size_t i = 0; i < tt.entries.size(); i++) {
                                        const TT_SRP& e = tt.entries[i];
                                        char vts_name[32];
                                        std::snprintf(vts_name, sizeof(vts_name), "VTS_%02u_1.VOB", (unsigned)e.vts_number);
                                        uint32_t vob_lba = drive.get_file_start_lba(vts_name);
                                        std::string vob_lba_str = (vob_lba == 0xFFFFFFFF)
                                            ? std::string("N/A")
                                            : std::to_string(vob_lba);
                                        ctx.informer_logs.push_back(
                                            "[UI]   Title " + std::to_string(i + 1) +
                                            ": VTS " + std::to_string(e.vts_number) +
                                            ", VTS_TTN " + std::to_string(e.vts_ttn) +
                                            ", angles " + std::to_string(e.num_angles) +
                                            ", chapters " + std::to_string(e.num_chapters) +
                                            ", ifo_start_lba " + std::to_string(e.vts_start_sector) +
                                            ", actual_vob_lba " + vob_lba_str);
                                    }
                                }
                            } else {
                                ctx.informer_logs.push_back("[UI] TT_SRPT: no table on disc.");
                            }

                            if (vmg_header.vmgm_pgci_ut_start != 0) {
                                PGCI_UT ut;
                                if (parser.parse_vmgm_pgci_ut(vmg_header.vmgm_pgci_ut_start, ut)) {
                                    for (size_t i = 0; i < ut.lus.size(); i++) {
                                        const PGCI_LU& lu = ut.lus[i];
                                        char lang[3] = { (char)((lu.lang_code >> 8) & 0xFF), (char)(lu.lang_code & 0xFF), 0 };
                                        char hexbuf[16];
                                        std::snprintf(hexbuf, sizeof(hexbuf), "0x%02X", (unsigned)lu.menu_existence);
                                        ctx.informer_logs.push_back(
                                            "[UI]   LU " + std::to_string(i + 1) +
                                            " lang='" + std::string(lang) + "'" +
                                            ", PGCs=" + std::to_string(lu.number_of_pgcs) +
                                            ", menu_exists=" + std::string(hexbuf));
                                    }
                                }
                            }

                            if (vmg_header.vmgm_c_adt_start != 0) {
                                C_ADT adt;
                                if (parser.parse_c_adt(0, vmg_header.vmgm_c_adt_start, adt)) {
                                    ctx.informer_logs.push_back(
                                        "[UI]   VMGM_C_ADT: " + std::to_string(adt.entries.size()) + " cells across " +
                                        std::to_string(adt.number_of_vobs) + " VOBs");
                                }
                            }

                            if (vmg_header.vmgm_vobu_admap_start != 0) {
                                VOBU_ADMAP map;
                                if (parser.parse_vobu_admap(0, vmg_header.vmgm_vobu_admap_start, map)) {
                                    ctx.informer_logs.push_back(
                                        "[UI]   VMGM_VOBU_ADMAP: " + std::to_string(map.vobu_offsets.size()) + " VOBUs");
                                }
                            }

                            if (vmg_header.vmg_ptl_mait_start != 0) {
                                VMG_PTL_MAIT ptl;
                                if (parser.parse_vmg_ptl_mait(vmg_header.vmg_ptl_mait_start, ptl)) {
                                    ctx.informer_logs.push_back(
                                        "[UI]   VMG_PTL_MAIT: " + std::to_string(ptl.entries.size()) +
                                        " countries, Nts=" + std::to_string(ptl.number_of_title_sets));
                                }
                            }

                            if (vmg_header.vmg_vts_atrt_start != 0) {
                                VMG_VTS_ATRT atrt;
                                if (parser.parse_vmg_vts_atrt(vmg_header.vmg_vts_atrt_start, atrt)) {
                                    ctx.informer_logs.push_back(
                                        "[UI]   VMG_VTS_ATRT: " + std::to_string(atrt.title_sets.size()) + " title sets");
                                }
                            }

                            // ---- First Play PGC (from VMGI_MAT start_addr_fp_pgc) ----
                            if (vmg_header.start_addr_fp_pgc != 0) {
                                uint32_t fp_base_lba = drive.get_file_start_lba("VIDEO_TS.IFO");
                                ctx.informer_logs.push_back("[UI] FP PGC: start_addr_fp_pgc = " +
                                                            std::to_string(vmg_header.start_addr_fp_pgc) +
                                                            " (base LBA " + std::to_string(fp_base_lba) + ")");
                                PGC_UI_Entry e;
                                e.domain = "FirstPlay";
                                e.title_set = 0;
                                e.lu_index = -1;
                                e.pgc_index = 0;
                                e.language_code = 0;
                                e.is_entry_pgc = true;
                                bool ok = false;
                                try {
                                    ok = parser.parse_pgc_body(fp_base_lba, vmg_header.start_addr_fp_pgc, e.pgc);
                                } catch (const std::exception& ex) {
                                    ctx.informer_logs.push_back("[UI] EXCEPTION parsing FP PGC: " + std::string(ex.what()));
                                    ok = false;
                                }
                                if (ok) {
                                    ctx.pgc_entries.push_back(std::move(e));
                                    ctx.informer_logs.push_back("[UI] First Play PGC: parsed OK");
                                } else {
                                    ctx.informer_logs.push_back("[UI] First Play PGC: parse FAILED");
                                }
                            } else {
                                ctx.informer_logs.push_back("[UI] First Play PGC: not present (start_addr_fp_pgc=0)");
                            }

                            // ---- Populate PGC Explorer: VMG PGCs ----
                            if (vmg_header.vmgm_pgci_ut_start != 0) {
                                PGCI_UT vmg_ut;
                                if (parser.parse_vmgm_pgci_ut(vmg_header.vmgm_pgci_ut_start, vmg_ut)) {
                                    uint32_t vmg_pgci_base_lba = drive.get_file_start_lba("VIDEO_TS.IFO")
                                                                 + vmg_header.vmgm_pgci_ut_start;
                                    for (size_t lu_i = 0; lu_i < vmg_ut.lus.size(); lu_i++) {
                                        const PGCI_LU& lu = vmg_ut.lus[lu_i];
                                        for (size_t pgc_i = 0; pgc_i < lu.pgcs.size(); pgc_i++) {
                                            const PGCI_LU_PGC_Entry& pe = lu.pgcs[pgc_i];
                                            PGC_UI_Entry e;
                                            e.domain = "VMGM";
                                            e.title_set = 0;
                                            e.lu_index = (int)lu_i;
                                            e.pgc_index = (int)pgc_i;
                                            e.language_code = lu.lang_code;
                                            e.is_entry_pgc = pe.is_entry_pgc;
                                            e.menu_type    = pe.menu_type;
                                            bool ok = false;
                                            try {
                                                ok = parser.parse_pgc_body(vmg_pgci_base_lba, lu.lu_offset + pe.pgc_offset, e.pgc);
                                            } catch (const std::exception& ex) {
                                                ctx.informer_logs.push_back("[UI] EXCEPTION parsing VMGM PGC " + std::to_string(pgc_i + 1) + ": " + ex.what());
                                                ok = false;
                                            }
                                            if (ok && ctx.pgc_entries.size() < 1000) {
                                                ctx.pgc_entries.push_back(std::move(e));
                                            } else if (!ok) {
                                                ctx.informer_logs.push_back("[UI] WARN: failed to parse VMGM PGC " + std::to_string(pgc_i + 1));
                                            }
                                        }
                                    }
                                    ctx.informer_logs.push_back("[UI] VMG PGC body: parsed " + std::to_string(ctx.pgc_entries.size()) + " PGCs");
                                }
                            }

                            // ---- VTS tables: loop over every VTS_XX_0.IFO we can find ----
                            for (int vts_num = 1; vts_num <= 99; vts_num++) {
                                char vts_ifo_name[32];
                                std::snprintf(vts_ifo_name, sizeof(vts_ifo_name), "VTS_%02d_0.IFO", vts_num);
                                if (drive.get_file_start_lba(vts_ifo_name) == 0xFFFFFFFF) continue;

                                ctx.informer_logs.push_back(std::string("[UI] === Parsing VTS tables (") + vts_ifo_name + ") ===");
                                VTS_Header vts_header;
                                if (parser.parse_vts_manager(vts_ifo_name, vts_header)) {

                                    if (vts_header.vts_ptt_srpt_start != 0) {
                                        VTS_PTT_SRPT srpt;
                                        if (parser.parse_vts_ptt_srpt(vts_header.vts_ptt_srpt_start, srpt)) {
                                            for (size_t i = 0; i < srpt.titles.size(); i++) {
                                                ctx.informer_logs.push_back(
                                                    "[UI]   VTS_PTT title " + std::to_string(i + 1) +
                                                    ": " + std::to_string(srpt.titles[i].entries.size()) + " chapters");
                                            }
                                        }
                                    }

                                    if (vts_header.vts_pgci_start != 0) {
                                        VTS_PGCI pgci;
                                        if (parser.parse_vts_pgci(vts_header.vts_pgci_start, pgci)) {
                                            ctx.informer_logs.push_back(
                                                "[UI]   VTS_PGCI: " + std::to_string(pgci.entries.size()) + " PGC entries");
                                        }
                                    }

                                    if (vts_header.vtsm_pgci_ut_start != 0) {
                                        PGCI_UT ut;
                                        if (parser.parse_vtsm_pgci_ut(vts_header.vtsm_pgci_ut_start, ut)) {
                                            ctx.informer_logs.push_back(
                                                "[UI]   VTSM_PGCI_UT: " + std::to_string(ut.lus.size()) + " language units");
                                        }
                                    }

                                    if (vts_header.vts_tmapti_start != 0) {
                                        VTS_TMAPTI tmap;
                                        if (parser.parse_vts_tmapti(vts_header.vts_tmapti_start, tmap)) {
                                            ctx.informer_logs.push_back(
                                                "[UI]   VTS_TMAPTI: " + std::to_string(tmap.maps.size()) + " time maps");
                                        }
                                    }

                                    if (vts_header.vts_c_adt_start != 0) {
                                        C_ADT adt;
                                        if (parser.parse_c_adt(drive.get_file_start_lba("VTS_01_0.IFO"), vts_header.vts_c_adt_start, adt)) {
                                            ctx.informer_logs.push_back(
                                                "[UI]   VTS_C_ADT: " + std::to_string(adt.entries.size()) + " cells");
                                        }
                                    }

                                    if (vts_header.vts_vobu_admap_start != 0) {
                                        VOBU_ADMAP map;
                                        if (parser.parse_vobu_admap(drive.get_file_start_lba(vts_ifo_name), vts_header.vts_vobu_admap_start, map)) {
                                            ctx.informer_logs.push_back(
                                                "[UI]   VTS_VOBU_ADMAP: " + std::to_string(map.vobu_offsets.size()) + " VOBUs");
                                        }
                                    }

                                    // ---- Populate PGC Explorer: VTS title PGCs ----
                                    if (vts_header.vts_pgci_start != 0) {
                                        VTS_PGCI pgci;
                                        if (parser.parse_vts_pgci(vts_header.vts_pgci_start, pgci)) {
                                            uint32_t pgci_base_lba = drive.get_file_start_lba(vts_ifo_name) + vts_header.vts_pgci_start;
                                            for (size_t pgc_i = 0; pgc_i < pgci.entries.size(); pgc_i++) {
                                                const VTS_PGCI_Entry& pe = pgci.entries[pgc_i];
                                                PGC_UI_Entry e;
                                                e.domain = "VTST";
                                                e.title_set = vts_num;
                                                e.lu_index = -1;
                                                e.pgc_index = (int)pgc_i;
                                                e.language_code = 0;
                                                e.is_entry_pgc = pe.is_entry_pgc;
                                                e.title_number = pe.title_number;
                                                bool ok = false;
                                                try {
                                                    ok = parser.parse_pgc_body(pgci_base_lba, pe.pgc_offset, e.pgc);
                                                } catch (const std::exception& ex) {
                                                    ctx.informer_logs.push_back("[UI] EXCEPTION parsing VTS " + std::to_string(vts_num) + " PGC " + std::to_string(pgc_i + 1) + ": " + ex.what());
                                                    ok = false;
                                                }
                                                if (ok && ctx.pgc_entries.size() < 1000) {
                                                    ctx.pgc_entries.push_back(std::move(e));
                                                } else if (!ok) {
                                                    ctx.informer_logs.push_back("[UI] WARN: failed to parse VTS " + std::to_string(vts_num) + " PGC " + std::to_string(pgc_i + 1));
                                                }
                                            }
                                        }
                                    }

                                    // ---- Populate PGC Explorer: VTSM menu PGCs ----
                                    if (vts_header.vtsm_pgci_ut_start != 0) {
                                        PGCI_UT vtsm_ut;
                                        if (parser.parse_vtsm_pgci_ut(vts_header.vtsm_pgci_ut_start, vtsm_ut)) {
                                            uint32_t vtsm_base_lba = drive.get_file_start_lba(vts_ifo_name) + vts_header.vtsm_pgci_ut_start;
                                            for (size_t lu_i = 0; lu_i < vtsm_ut.lus.size(); lu_i++) {
                                                const PGCI_LU& lu = vtsm_ut.lus[lu_i];
                                                for (size_t pgc_i = 0; pgc_i < lu.pgcs.size(); pgc_i++) {
                                                    const PGCI_LU_PGC_Entry& pe = lu.pgcs[pgc_i];
                                                    PGC_UI_Entry e;
                                                    e.domain = "VTSM";
                                                    e.title_set = vts_num;
                                                    e.lu_index = (int)lu_i;
                                                    e.pgc_index = (int)pgc_i;
                                                    e.language_code = lu.lang_code;
                                                    e.is_entry_pgc = pe.is_entry_pgc;
                                                    e.menu_type    = pe.menu_type;
                                                    bool ok = false;
                                                    try {
                                                        ok = parser.parse_pgc_body(vtsm_base_lba, lu.lu_offset + pe.pgc_offset, e.pgc);
                                                    } catch (const std::exception& ex) {
                                                        ctx.informer_logs.push_back("[UI] EXCEPTION parsing VTSM PGC " + std::to_string(pgc_i + 1) + ": " + ex.what());
                                                        ok = false;
                                                    }
                                                    if (ok && ctx.pgc_entries.size() < 1000) {
                                                        ctx.pgc_entries.push_back(std::move(e));
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }

                            // Everything is parsed: start the player runtime.
                            player_start(ctx, drive, parser, vm, ctx.informer_logs);

                        } else {
                            ctx.informer_logs.push_back("[UI] VMG Parsing failed! Disc structure might be corrupted.");
                        }


}

bool ui_open_folder_test(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser,
                         DVD_VM& vm, const std::string& folder) {
    ui_open_video_ts(ctx, drive, parser, vm, folder);
    return ctx.pl_active && ctx.pl_video_ready;
}

// Keep the Informer a rolling log so it can never grow without bound (which
// used to leak memory as drives/players emitted messages non-stop).
static void informer_trim(UI_Context& ctx) {
    constexpr size_t kMaxInformerLines = 1000;
    if (ctx.informer_logs.size() > kMaxInformerLines) {
        size_t drop = ctx.informer_logs.size() - kMaxInformerLines;
        ctx.informer_logs.erase(ctx.informer_logs.begin(),
                                ctx.informer_logs.begin() + drop);
    }
}

void ui_render(UI_Context& ctx, DVD_Drive& drive, DVD_Parser& parser, DVD_VM& vm) {
    informer_trim(ctx);
    // Keep long PNG exports responsive: do a little work every frame.
    process_export_job(ctx, drive, 4);

    // Space toggles pause for both DVD and CD+G playback (works for menus too).
    if (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Space)) {
        if (ctx.cdg_active) cdg_toggle_paused(ctx);
        else if (ctx.pl_active) player_toggle_paused(ctx);
    }

    // Player surface runs behind all tool windows.
    if (ctx.cdg_active) {
        cdg_tick(ctx);
        cdg_draw(ctx);
    } else {
        player_tick(ctx, drive, parser, vm, ImGui::GetTime());
        player_draw(ctx, drive, parser, vm, ctx.informer_logs);
    }

    // main menu (hidden in fullscreen)
    if (!ctx.window_fullscreen && ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("Open DVD Drive (auto)", "Ctrl+D")) {
                player_stop(ctx);
                ctx.informer_logs.push_back("[UI] Searching for a mounted DVD / optical drive...");
                std::string folder, err;
                if (drive.mount_optical_drive(folder, err)) {
                    ui_open_video_ts(ctx, drive, parser, vm, folder, false, true);
                } else {
                    ctx.informer_logs.push_back("[UI] No disc opened: " + err);
                }
            }
            if (ImGui::MenuItem("Open ISO...", "Ctrl+O")) {
                player_stop(ctx);
                auto sel = pfd::open_file("Select DVD-Video ISO", ".",
                                          { "ISO image", "*.iso *.ISO" }).result();
                if (!sel.empty()) {
                    ctx.informer_logs.push_back("[UI] Mounting ISO: " + sel[0]);
                    std::string folder, err;
                    if (drive.mount_iso(sel[0], folder, err)) {
                        ui_open_video_ts(ctx, drive, parser, vm, folder, true);
                    } else {
                        ctx.informer_logs.push_back("[UI] Failed to mount ISO: " + err);
                    }
                }
            }
            if (ImGui::MenuItem("Open Folder...", "Ctrl+F")) {
                player_stop(ctx);
                ctx.informer_logs.push_back("[UI] Opening folder selection dialog...");
                auto folder = pfd::select_folder("Select VIDEO_TS folder", ".").result();
                if (!folder.empty()) {
                    ui_open_video_ts(ctx, drive, parser, vm, folder);
                } else {
                    ctx.informer_logs.push_back("[UI] Folder selection canceled by user.");
                }
            }
            if (ImGui::MenuItem("Open CDG...", nullptr, false, true)) {
                auto sel = pfd::open_file("Select CD+G file", ".",
                                          { "CD+G", "*.cdg *.CDG" }).result();
                if (!sel.empty()) {
                    ctx.informer_logs.push_back("[UI] Opening CD+G: " + sel[0]);
                    cdg_start(ctx, sel[0]);
                } else {
                    ctx.informer_logs.push_back("[UI] CD+G selection canceled by user.");
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Exit", "Alt+F4")) {
                ctx.should_close = true;
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Player")) {
            bool media_active = ctx.pl_active || ctx.cdg_active;
            bool media_paused = ctx.cdg_active ? ctx.cdg_paused : ctx.pl_paused;
            if (ImGui::MenuItem(media_paused ? "Play" : "Pause", "Space", false, media_active)) {
                if (ctx.cdg_active) cdg_toggle_paused(ctx);
                else player_toggle_paused(ctx);
            }
            if (ImGui::MenuItem("Restart", nullptr, false, media_active)) {
                if (ctx.cdg_active) {
                    std::string p = ctx.cdg_path;
                    cdg_start(ctx, p);
                } else {
                    player_start(ctx, drive, parser, vm, ctx.informer_logs);
                }
            }
            if (ImGui::MenuItem("Stop", nullptr, false, ctx.pl_active || ctx.cdg_active)) {
                if (ctx.cdg_active) cdg_stop(ctx);
                else player_stop(ctx);
            }
            if (ImGui::MenuItem("Open BG image for CD+G...", nullptr, false, ctx.cdg_active)) {
                auto sel = pfd::open_file("Select CD+G background image", ".",
                    { "Images", "*.png *.PNG *.jpg *.JPG *.jpeg *.JPEG *.bmp *.BMP "
                                "*.gif *.GIF *.tga *.TGA *.webp *.WEBP" }).result();
                if (!sel.empty()) cdg_load_bg(ctx, sel[0]);
            }
            if (ImGui::MenuItem("Black is transparent for CD+G", nullptr,
                                ctx.cdg_black_transparent)) {
                ctx.cdg_black_transparent = !ctx.cdg_black_transparent;
                ctx.cdg_decoder.set_black_transparent(ctx.cdg_black_transparent);
                ctx.cdg_dirty = true;
                save_enh_settings(ctx);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Audio", nullptr, ctx.pl_audio)) {
                ctx.pl_audio = !ctx.pl_audio;
                if (!ctx.pl_audio) {
                    ctx.pl_audio_dec.close();
                    ctx.pl_audio_ready = false;
                } else if (ctx.pl_active) {
                    player_start(ctx, drive, parser, vm, ctx.informer_logs);
                }
            }
            if (ImGui::MenuItem("Start from menu", nullptr, ctx.pl_start_from_menu)) {
                ctx.pl_start_from_menu = !ctx.pl_start_from_menu;
                if (ctx.pl_active)
                    player_start(ctx, drive, parser, vm, ctx.informer_logs);
            }
            if (ImGui::MenuItem("Realism mode", nullptr, ctx.realism_mode)) {
                ctx.realism_mode = !ctx.realism_mode;
                if (!ctx.realism_mode) ctx.pl_nav_pending = false;
                save_enh_settings(ctx);
            }
            if (ImGui::MenuItem("Debug Info", nullptr, ctx.pl_show_debug)) {
                ctx.pl_show_debug = !ctx.pl_show_debug;
            }
            ImGui::Separator();
            ImGui::TextDisabled("%s", ctx.cdg_active
                                        ? "CD+G playing"
                                        : (ctx.pl_active ? ctx.pl_status.c_str()
                                                         : "No disc playing"));
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Config")) {
            bool have_pgc = ctx.pl_active || ctx.pl_pgc.number_of_cells > 0;
            if (!have_pgc) {
                ImGui::TextDisabled("No DVD-Video loaded");
            } else {
                const PGC& pgc = ctx.pl_pgc;
                int audio_count = 0, sub_count = 0;
                for (int i = 0; i < 8; i++)
                    if (pgc.audio_stream_control[i][0] & 0x80) audio_count++;
                for (int i = 0; i < 32; i++)
                    if (pgc.subpicture_stream_control[i][0] & 0x80) sub_count++;

                ImGui::TextDisabled("Audio streams: %d", audio_count);
                ImGui::TextDisabled("Subtitle streams: %d", sub_count);
                ImGui::Separator();

                if (ImGui::BeginMenu("Audio stream", audio_count > 0)) {
                    int cur = (int)vm.SPRM[1];
                    for (int i = 0; i < 8; i++) {
                        uint8_t ctl = pgc.audio_stream_control[i][0];
                        if (!(ctl & 0x80)) continue;
                        int sn = ctl & 0x07;
                        char lbl[48];
                        std::snprintf(lbl, sizeof(lbl), "Track %d (stream %d)", i + 1, sn);
                        if (ImGui::MenuItem(lbl, nullptr, cur == sn)) {
                            vm.SPRM[1] = (uint16_t)sn;
                        }
                    }
                    ImGui::EndMenu();
                }

                if (ImGui::BeginMenu("Subtitle stream", sub_count > 0)) {
                    bool subs_on = subpicture_display_enabled(vm.SPRM[2]);
                    if (ImGui::MenuItem("Off", nullptr, !subs_on)) {
                        vm.SPRM[2] = 62;
                        ctx.pl_spu_lba = 0;
                        ctx.pl_rendered_spu = 0;
                        ctx.pl_rendered_highlight = -1;
                    }
                    for (int i = 0; i < 32; i++) {
                        uint8_t ctl = pgc.subpicture_stream_control[i][0];
                        if (!(ctl & 0x80)) continue;
                        int sn = ctl & 0x1F;
                        bool selected = subs_on && ((vm.SPRM[2] & 0x3F) == sn);
                        char lbl[56];
                        std::snprintf(lbl, sizeof(lbl), "Track %d (stream %d)", i + 1, sn);
                        if (ImGui::MenuItem(lbl, nullptr, selected)) {
                            vm.SPRM[2] = (uint16_t)(0x40 | sn);
                            ctx.pl_spu_lba = 0;
                            ctx.pl_rendered_spu = 0;
                            ctx.pl_rendered_highlight = -1;
                        }
                    }
                    ImGui::EndMenu();
                }
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Tools")) {
            if (ImGui::MenuItem("Informer", nullptr, ctx.show_informer_window)) {
                ctx.show_informer_window = !ctx.show_informer_window;
            }
            if (ImGui::MenuItem("Reg Watcher", nullptr, ctx.show_reg_watcher)) {
                ctx.show_reg_watcher = !ctx.show_reg_watcher;
            }
            if (ImGui::MenuItem("PGC Explorer", nullptr, ctx.show_pgc_explorer)) {
                ctx.show_pgc_explorer = !ctx.show_pgc_explorer;
            }
            if (ImGui::MenuItem("UOPS Viewer", nullptr, ctx.show_uops_viewer)) {
                ctx.show_uops_viewer = !ctx.show_uops_viewer;
            }
            if (ImGui::MenuItem("Player Editor", nullptr, ctx.show_player_editor)) {
                ctx.show_player_editor = !ctx.show_player_editor;
            }
            if (ImGui::MenuItem("Enhancements", nullptr, ctx.show_enhancements)) {
                ctx.show_enhancements = !ctx.show_enhancements;
                save_enh_settings(ctx);
            }
            if (ImGui::MenuItem("CLUT Viewer", nullptr, ctx.show_clut_viewer)) {
                ctx.show_clut_viewer = !ctx.show_clut_viewer;
            }
            if (ImGui::MenuItem("VOB Informer", nullptr, ctx.show_vob_informer)) {
                ctx.show_vob_informer = !ctx.show_vob_informer;
            }
            if (ImGui::MenuItem("Menu Viewer", nullptr, ctx.show_button_viewer)) {
                ctx.show_button_viewer = !ctx.show_button_viewer;
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Help")) {
            if (ImGui::MenuItem("About Program")) {
                ctx.show_about_window = true;
            }
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }

    if (ctx.show_about_window) {
        ImGui::Begin("About Shock", &ctx.show_about_window, ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::Text("Shock v1.2 - DVD-Video VM Accurate Emulator");
        ImGui::Text("Built with C++, SDL2 and Dear ImGui");
        ImGui::Text("Created by miduzik, 2026");
        ImGui::Separator();
        if (ImGui::Button("Close", ImVec2(120, 0))) {
            ctx.show_about_window = false;
        }
        ImGui::End();
    }

    if (ctx.show_informer_window) {
        ImGui::SetNextWindowSize(ImVec2(500, 300), ImGuiCond_FirstUseEver);
        ImGui::Begin("Informer", &ctx.show_informer_window);

        if (ImGui::Button("Clear Logs")) {
            ctx.informer_logs.clear();
        }
        ImGui::SameLine();
        if (ImGui::Button("Copy Logs")) {
            std::string all;
            for (size_t i = 0; i < ctx.informer_logs.size(); i++) {
                all += ctx.informer_logs[i];
                if (i + 1 < ctx.informer_logs.size()) all += '\n';
            }
            SDL_SetClipboardText(all.c_str());
        }
        ImGui::Separator();
        ImGui::BeginChild("LogScrollRegion", ImVec2(0, 0), true, ImGuiWindowFlags_HorizontalScrollbar);

        for (const auto& log : ctx.informer_logs) {
            ImGui::TextUnformatted(log.c_str());
        }

        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
            ImGui::SetScrollHereY(1.0f);
        }

        ImGui::EndChild();
        ImGui::End();
    }


    // PGC Explorer window
    if (ctx.show_pgc_explorer) {
        ImGui::SetNextWindowSize(ImVec2(1100, 700), ImGuiCond_FirstUseEver);
        ImGui::Begin("PGC Explorer", &ctx.show_pgc_explorer);

        ImGui::Text("Total PGCs parsed: %d", (int)ctx.pgc_entries.size());
        ImGui::SameLine();
        if (ImGui::Button("Clear List")) {
            ctx.pgc_entries.clear();
            ctx.pgc_selected_index = -1;
        }
        ImGui::SameLine();
        ImGui::Checkbox("Disable HEX (show decimal)", &ctx.pgc_disable_hex);
        if (false) {
            ctx.pgc_entries.clear();
            ctx.pgc_selected_index = -1;
        }
        ImGui::Separator();

        ImGui::BeginChild("PGCList", ImVec2(320, 0), true);
        std::string last_group;
        for (int i = 0; i < (int)ctx.pgc_entries.size(); i++) {
            const PGC_UI_Entry& e = ctx.pgc_entries[i];
            std::string group = e.domain + " / TS " + std::to_string(e.title_set);
            if (group != last_group) {
                ImGui::SeparatorText(group.c_str());
                last_group = group;
            }
            char label[128];
            std::snprintf(label, sizeof(label), "PGC %d (lu=%d, P=%u, C=%u)##pgc_%d",
                          e.pgc_index + 1, e.lu_index,
                          (unsigned)e.pgc.number_of_programs,
                          (unsigned)e.pgc.number_of_cells,
                          i);
            if (ImGui::Selectable(label, ctx.pgc_selected_index == i)) {
                ctx.pgc_selected_index = i;
            }
        }
        ImGui::EndChild();

        ImGui::SameLine();

        ImGui::BeginChild("PGCDetail", ImVec2(0, 0), true);
        if (ctx.pgc_selected_index >= 0 && ctx.pgc_selected_index < (int)ctx.pgc_entries.size()) {
            const PGC_UI_Entry& e = ctx.pgc_entries[ctx.pgc_selected_index];
            const PGC& pgc = e.pgc;

            ImGui::Text("Domain: %s   TS: %d   LU: %d   PGC index: %d",
                        e.domain.c_str(), e.title_set, e.lu_index, e.pgc_index + 1);
            if (ImGui::Button("Play this PGC")) {
                player_stop(ctx);
                ctx.pl_active = true;
                player_set_paused(ctx, false);
                ctx.pl_highlight = -1;
                if (!player_enter_pgc(ctx, drive, parser, vm,
                                      &ctx.pgc_entries[ctx.pgc_selected_index],
                                      ctx.informer_logs, 0)) {
                    ctx.informer_logs.push_back("[PLAYER] Failed to play selected PGC");
                }
            }
            ImGui::SameLine();
            if (ImGui::Button(ctx.pl_paused ? "Resume" : "Pause")) {
                player_toggle_paused(ctx);
            }
            char lang[3] = { (char)((e.language_code >> 8) & 0xFF), (char)(e.language_code & 0xFF), 0 };
            if (e.language_code) ImGui::Text("Language: %s", lang);

            ImGui::SeparatorText("Header");
            ImGui::Text("Programs: %u   Cells: %u", (unsigned)pgc.number_of_programs, (unsigned)pgc.number_of_cells);
            ImGui::Text("Playback time: %s", pgc.playback_time_str().c_str());
            ImGui::Text("Prohibited UOps: 0x%08X", pgc.prohibited_user_ops);
            ImGui::Text("Next PGCN: %u   Prev PGCN: %u   GoUp PGCN: %u",
                        pgc.next_pgcn, pgc.prev_pgcn, pgc.goup_pgcn);
            ImGui::Text("PG playback mode: 0x%02X   PGC still time: %u",
                        (unsigned)pgc.pg_playback_mode, (unsigned)pgc.pgc_still_time);

            ImGui::SeparatorText("Commands (decoded from 8-byte raw)");
            auto dump_cmd_table = [&ctx](const char* label, const std::vector<PGC_Command>& cmds) {
                ImGui::Text("%s: %d", label, (int)cmds.size());
                std::string table_id = std::string(label) + "##cmdtable";
                if (ImGui::BeginTable(table_id.c_str(), 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
                    ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 30.0f);
                    ImGui::TableSetupColumn("bytes 0-3", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("bytes 4-7", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("Decoded mnemonic", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableHeadersRow();
                    for (int i = 0; i < (int)cmds.size(); i++) {
                        const uint8_t* r = cmds[i].raw;
                        DVD_Command decoded;
                        bool ok = decode_command(r, decoded, ctx.pgc_disable_hex);
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0); ImGui::Text("%d", i + 1);
                        ImGui::TableSetColumnIndex(1); ImGui::Text("%02X %02X %02X %02X", r[0], r[1], r[2], r[3]);
                        ImGui::TableSetColumnIndex(2); ImGui::Text("%02X %02X %02X %02X", r[4], r[5], r[6], r[7]);
                        ImGui::TableSetColumnIndex(3);
                        if (ok) {
                            ImGui::TextUnformatted(decoded.mnemonic.c_str());
                        } else {
                            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "%s", decoded.mnemonic.c_str());
                        }
                    }
                    ImGui::EndTable();
                }
            };
            dump_cmd_table("Pre commands", pgc.command_table.pre_commands);
            dump_cmd_table("Post commands", pgc.command_table.post_commands);
            dump_cmd_table("Cell commands", pgc.command_table.cell_commands);

            ImGui::SeparatorText("Program map");
            for (int i = 0; i < (int)pgc.program_map.size(); i++) {
                ImGui::Text("Program %d -> entry cell %d", i + 1, (int)pgc.program_map[i].entry_cell_number);
            }

            ImGui::SeparatorText("Cell playback info");
            if (ImGui::BeginTable("CellsPlayback", 9, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX)) {
                ImGui::TableSetupColumn("#");
                ImGui::TableSetupColumn("type");
                ImGui::TableSetupColumn("block");
                ImGui::TableSetupColumn("still");
                ImGui::TableSetupColumn("cmd#");
                ImGui::TableSetupColumn("playback");
                ImGui::TableSetupColumn("first VOBU");
                ImGui::TableSetupColumn("last VOBU start");
                ImGui::TableSetupColumn("last VOBU end");
                ImGui::TableHeadersRow();
                for (int i = 0; i < (int)pgc.cells_playback.size(); i++) {
                    const Cell_Playback_Info& c = pgc.cells_playback[i];
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::Text("%d", i + 1);
                    ImGui::TableSetColumnIndex(1); ImGui::Text("%u", c.cell_type);
                    ImGui::TableSetColumnIndex(2); ImGui::Text("%u", c.block_type);
                    ImGui::TableSetColumnIndex(3); ImGui::Text("%u", c.cell_still_time);
                    ImGui::TableSetColumnIndex(4); ImGui::Text("%u", c.cell_command_number);
                    ImGui::TableSetColumnIndex(5);
                    ImGui::Text("%02u:%02u:%02u:%02u @%u",
                                c.cell_playback_hh, c.cell_playback_mm,
                                c.cell_playback_ss, c.cell_playback_ff, c.cell_playback_fps);
                    ImGui::TableSetColumnIndex(6); ImGui::Text("%u", c.first_vobu_start_sector);
                    ImGui::TableSetColumnIndex(7); ImGui::Text("%u", c.last_vobu_start_sector);
                    ImGui::TableSetColumnIndex(8); ImGui::Text("%u", c.last_vobu_end_sector);
                }
                ImGui::EndTable();
            }

            ImGui::SeparatorText("Cell position info");
            if (ImGui::BeginTable("CellsPosition", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("#");
                ImGui::TableSetupColumn("VOB id");
                ImGui::TableSetupColumn("Cell id");
                ImGui::TableHeadersRow();
                for (int i = 0; i < (int)pgc.cells_position.size(); i++) {
                    const Cell_Position_Info& c = pgc.cells_position[i];
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::Text("%d", i + 1);
                    ImGui::TableSetColumnIndex(1); ImGui::Text("%u", c.vob_id);
                    ImGui::TableSetColumnIndex(2); ImGui::Text("%u", c.cell_id);
                }
                ImGui::EndTable();
            }
        } else {
            ImGui::TextDisabled("Select a PGC on the left.");
        }
        ImGui::EndChild();

        ImGui::End();
    }


    // UOPS Viewer window
    if (ctx.show_uops_viewer) {
        ImGui::SetNextWindowSize(ImVec2(900, 700), ImGuiCond_FirstUseEver);
        ImGui::Begin("UOPS Viewer", &ctx.show_uops_viewer);

        ImGui::Text("User Operation Flags: a SET bit = INHIBITED (forbidden).");
        ImGui::Text("These flags are ORed across TT_SRPT (bits 0-1), PGC, and VOBU/PCI.");
        ImGui::Separator();

        if (ctx.pgc_entries.empty()) {
            ImGui::TextDisabled("No PGCs parsed yet. Mount a disc first.");
        } else {
            // Left: list of PGCs (reuse same grouping as PGC Explorer)
            ImGui::BeginChild("UOPS_PGCList", ImVec2(340, 0), true);
            std::string last_group;
            for (int i = 0; i < (int)ctx.pgc_entries.size(); i++) {
                const PGC_UI_Entry& e = ctx.pgc_entries[i];
                std::string group = e.domain + " / TS " + std::to_string(e.title_set);
                if (group != last_group) {
                    ImGui::SeparatorText(group.c_str());
                    last_group = group;
                }
                char label[128];
                std::snprintf(label, sizeof(label), "PGC %d (lu=%d, Uops=0x%08X)##uops_%d",
                              e.pgc_index + 1, e.lu_index,
                              (unsigned)e.pgc.prohibited_user_ops,
                              i);
                if (ImGui::Selectable(label, ctx.pgc_selected_index == i)) {
                    ctx.pgc_selected_index = i;
                }
            }
            ImGui::EndChild();
            ImGui::SameLine();

            ImGui::BeginChild("UOPS_Detail", ImVec2(0, 0), true);

            if (ImGui::BeginTabBar("UOPS_Tabs", ImGuiTabBarFlags_None)) {
              if (ImGui::BeginTabItem("PGC Uops")) {
                // Right: table of Uops for selected PGC
                if (ctx.pgc_selected_index >= 0 && ctx.pgc_selected_index < (int)ctx.pgc_entries.size()) {
                const PGC_UI_Entry& e = ctx.pgc_entries[ctx.pgc_selected_index];
                const PGC& pgc = e.pgc;

                ImGui::Text("PGC: domain=%s, TS=%d, lu=%d, index=%d",
                            e.domain.c_str(), e.title_set, e.lu_index, e.pgc_index + 1);
                ImGui::Text("prohibited_user_ops = 0x%08X", (unsigned)pgc.prohibited_user_ops);
                ImGui::Separator();

                // Decode VOBU-level Uops if a NAV pack is selected in VOB Informer
                Uops vobu_uops{};
                bool has_vobu_uops = false;
                if (ctx.nav_parsed_ok) {
                    decode_uops(ctx.nav_pci.vobu_uop_ctl, vobu_uops);
                    has_vobu_uops = true;
                }

                if (ImGui::BeginTable("UopsTable", 4,
                        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("Uop #", ImGuiTableColumnFlags_WidthFixed, 60.0f);
                    ImGui::TableSetupColumn("Control affected", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("PGC-level", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("VOBU-level (NAV pack)", ImGuiTableColumnFlags_WidthFixed, 140.0f);
                    ImGui::TableHeadersRow();

                    for (int u = 0; u < 25; u++) {
                        bool inhibited_pgc = pgc.pgc_uops.inhibited[u];
                        bool inhibited_vobu = has_vobu_uops && vobu_uops.inhibited[u];
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%d", u);
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextUnformatted(uop_name(u));
                        ImGui::TableSetColumnIndex(2);
                        if (inhibited_pgc) {
                            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "INHIBITED");
                        } else {
                            ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "allowed");
                        }
                        ImGui::TableSetColumnIndex(3);
                        if (has_vobu_uops) {
                            if (inhibited_vobu) {
                                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "INHIBITED");
                            } else {
                                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "allowed");
                            }
                        } else {
                            ImGui::TextDisabled("-");
                        }
                    }
                    ImGui::EndTable();
                }

                ImGui::Separator();
                if (has_vobu_uops) {
                    ImGui::Text("VOBU-level Uops from NAV pack at LBA %u (vobu_uop_ctl = 0x%08X)",
                                ctx.nav_selected_lba, ctx.nav_pci.vobu_uop_ctl);
                    ImGui::TextDisabled("OR the PGC-level and VOBU-level columns to get the effective per-VOBU permission mask.");
                } else {
                    ImGui::TextDisabled("Select a NAV pack in VOB Informer to see VOBU-level Uops.");
                }
                } else {
                    ImGui::TextDisabled("Select a PGC on the left.");
                }
                ImGui::EndTabItem();
              }

              if (ImGui::BeginTabItem("Title Uops")) {
                if (!ctx.tt_srpt_loaded) {
                    ImGui::TextDisabled("TT_SRPT not loaded (no titles).");
                } else {
                    ImGui::Text("Title-level Uops come from TT_SRPT title_type bits 0 and 1.");
                    ImGui::Text("These flags are ORed with PGC-level and VOBU-level Uops at runtime.");
                    ImGui::Separator();

                    // Try to figure out which title is "current" (based on selected PGC domain/title_set).
                    int current_vts_number = -1;
                    if (ctx.pgc_selected_index >= 0 && ctx.pgc_selected_index < (int)ctx.pgc_entries.size()) {
                        const PGC_UI_Entry& e = ctx.pgc_entries[ctx.pgc_selected_index];
                        if ((e.domain == "VTST" || e.domain == "VTSM") && e.title_set > 0) {
                            current_vts_number = e.title_set;
                        }
                    }

                    if (ImGui::BeginTable("TitleUopsTable", 6,
                            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                        ImGui::TableSetupColumn("Title #", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                        ImGui::TableSetupColumn("VTS", ImGuiTableColumnFlags_WidthFixed, 50.0f);
                        ImGui::TableSetupColumn("VTS_TTN", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                        ImGui::TableSetupColumn("Uop 0 (Time play/search)", ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableSetupColumn("Uop 1 (PTT play/search)", ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableSetupColumn("Chapters", ImGuiTableColumnFlags_WidthFixed, 80.0f);
                        ImGui::TableHeadersRow();

                        for (int i = 0; i < (int)ctx.tt_srpt.entries.size(); i++) {
                            const TT_SRP& t = ctx.tt_srpt.entries[i];
                            bool highlight = (current_vts_number > 0 && t.vts_number == current_vts_number);

                            ImGui::TableNextRow();
                            if (highlight) {
                                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                                       ImGui::GetColorU32(ImVec4(0.2f, 0.3f, 0.5f, 0.6f)));
                            }
                            ImGui::TableSetColumnIndex(0);
                            ImGui::Text("%d", i + 1);
                            ImGui::TableSetColumnIndex(1);
                            ImGui::Text("%u", (unsigned)t.vts_number);
                            ImGui::TableSetColumnIndex(2);
                            ImGui::Text("%u", (unsigned)t.vts_ttn);
                            ImGui::TableSetColumnIndex(3);
                            if (t.title_uops.inhibited[0]) {
                                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "INHIBITED");
                            } else {
                                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "allowed");
                            }
                            ImGui::TableSetColumnIndex(4);
                            if (t.title_uops.inhibited[1]) {
                                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "INHIBITED");
                            } else {
                                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "allowed");
                            }
                            ImGui::TableSetColumnIndex(5);
                            ImGui::Text("%u", (unsigned)t.num_chapters);
                        }
                        ImGui::EndTable();
                    }

                    if (current_vts_number > 0) {
                        ImGui::Separator();
                        ImGui::Text("Highlighted row: title whose VTS = %d (matches selected PGC's VTS).", current_vts_number);
                    } else {
                        ImGui::Separator();
                        ImGui::TextDisabled("Selected PGC is VMGM or no PGC selected; no title to highlight.");
                    }
                }
                ImGui::EndTabItem();
              }
              ImGui::EndTabBar();
            }

            ImGui::EndChild();
        }

        ImGui::End();
    }




    // Menu Viewer window
    if (ctx.show_button_viewer) {
        ImGui::SetNextWindowSize(ImVec2(1100, 800), ImGuiCond_FirstUseEver);
        ImGui::Begin("Menu Viewer", &ctx.show_button_viewer);

        ImGui::Text("Inspect menus in a VOB: animated video, subpicture artwork, buttons and hitboxes.");
        ImGui::Separator();

        if (!drive.is_inserted()) {
            ImGui::TextDisabled("No disc mounted.");
        } else {
            if (ctx.vob_list_cache.empty()) {
                ctx.vob_list_cache = drive.get_vob_files();
            }

            if (ctx.vob_list_cache.empty()) {
                ImGui::TextDisabled("No VOB files found.");
            } else {
                if (ctx.vob_list_selected < 0) ctx.vob_list_selected = 0;
                if (ctx.vob_list_selected >= (int)ctx.vob_list_cache.size())
                    ctx.vob_list_selected = (int)ctx.vob_list_cache.size() - 1;

                const char* preview = ctx.vob_list_cache[ctx.vob_list_selected].c_str();
                if (ImGui::BeginCombo("VOB file##bv", preview)) {
                    for (int i = 0; i < (int)ctx.vob_list_cache.size(); i++) {
                        bool is_selected = (ctx.vob_list_selected == i);
                        if (ImGui::Selectable(ctx.vob_list_cache[i].c_str(), is_selected))
                            ctx.vob_list_selected = i;
                        if (is_selected) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::Checkbox("Don't show duplicates", &ctx.bv_dedup);
                ImGui::Checkbox("Show hitboxes", &ctx.bv_show_hitboxes);
                if (ImGui::Checkbox("Video background", &ctx.bv_show_video)) {
                    ctx.bv_rendered_menu = -1;
                }
                if (ImGui::Checkbox("Audio Preview", &ctx.bv_show_audio)) {
                    if (ctx.bv_audio_dev) SDL_ClearQueuedAudio(ctx.bv_audio_dev);
                    ctx.bv_audio.close();
                    ctx.bv_audio_menu = -1;
                    ctx.bv_audio_ok = false;
                }
                if (ImGui::Button("Parse VOB for menus")) {
                    const std::string& name = ctx.vob_list_cache[ctx.vob_list_selected];
                    ctx.bv_loaded_vob = name;
                    ctx.bv_menus.clear();
                    ctx.bv_selected_menu = -1;
                    ctx.bv_rendered_menu = -1;
                    ctx.bv_decoder.close();
                    ctx.bv_decoder_menu = -1;
                    if (ctx.bv_audio_dev) SDL_ClearQueuedAudio(ctx.bv_audio_dev);
                    ctx.bv_audio.close();
                    ctx.bv_audio_menu = -1;
                    ctx.bv_audio_ok = false;

                    ctx.bv_width = 720;
                    ctx.bv_height = 576;

                    VOB_Parser vp(drive);
                    VOB_Stats stats;
                    if (vp.parse_vob(name, stats)) {
                        ctx.vob_stats = stats;
                        struct TmpNav {
                            uint32_t lba;
                            VOB_PCI  pci;
                            uint32_t spu_lba;
                            std::string sig;
                        };
                        std::vector<TmpNav> navs;
                        size_t spu_i = 0;

                        for (size_t ni = 0; ni < stats.nav_pack_details.size(); ni++) {
                            uint32_t nav_lba = stats.nav_pack_details[ni].lba;
                            uint32_t next_nav = (ni + 1 < stats.nav_pack_details.size())
                                              ? stats.nav_pack_details[ni + 1].lba : 0xFFFFFFFFu;

                            // SPU lists and NAV lists are sorted by LBA; advance linearly.
                            while (spu_i < stats.subpicture_pack_details.size() &&
                                   stats.subpicture_pack_details[spu_i].lba < nav_lba) {
                                spu_i++;
                            }
                            uint32_t spu_lba = (spu_i < stats.subpicture_pack_details.size() &&
                                                stats.subpicture_pack_details[spu_i].lba < next_nav)
                                             ? stats.subpicture_pack_details[spu_i].lba : 0;

                            VOB_PCI pci; VOB_DSI dsi;
                            if (!vp.parse_nav_pack_at(nav_lba, pci, dsi)) continue;
                            if (pci.btn_ns == 0) continue;

                            std::string sig;
                            char buf[32];
                            for (const VOB_PCI::Button& b : pci.buttons) {
                                std::snprintf(buf, sizeof(buf), "%u,%u,%u,%u|",
                                              b.start_x, b.start_y, b.end_x, b.end_y);
                                sig += buf;
                                for (int k = 0; k < 8; k++) {
                                    std::snprintf(buf, sizeof(buf), "%02X", b.command[k]);
                                    sig += buf;
                                }
                                sig += ";";
                            }
                            navs.push_back({nav_lba, pci, spu_lba, std::move(sig)});
                        }

                        auto add_entry = [&](const TmpNav& nav, uint32_t run_first,
                                             uint32_t run_end, uint32_t run_vobus) {
                            BV_Menu_Entry entry;
                            entry.lba = nav.lba;
                            entry.pci = nav.pci;
                            entry.vob_width = ctx.bv_width;
                            entry.vob_height = ctx.bv_height;
                            entry.spu_lba = nav.spu_lba;
                            entry.run_first_lba = run_first;
                            entry.run_end_lba = run_end;
                            entry.run_vobus = run_vobus;
                            ctx.bv_menus.push_back(std::move(entry));
                        };

                        int skipped_dups = 0;
                        if (!ctx.bv_dedup) {
                            // One entry per VOBU: inspect individual frames.
                            for (size_t k = 0; k < navs.size(); k++) {
                                uint32_t end = (k + 1 < navs.size()) ? navs[k + 1].lba : 0;
                                add_entry(navs[k], navs[k].lba, end, 1);
                            }
                        } else {
                            // Group contiguous VOBUs with identical button layout into
                            // one menu; the whole group is the menu's animated video.
                            std::unordered_map<std::string, size_t> sig_to_idx;
                            size_t i = 0;
                            while (i < navs.size()) {
                                size_t j = i + 1;
                                while (j < navs.size() && navs[j].sig == navs[i].sig) j++;

                                uint32_t run_first = navs[i].lba;
                                uint32_t run_end = (j < navs.size()) ? navs[j].lba : 0;
                                uint32_t run_vobus = (uint32_t)(j - i);

                                size_t rep = i;
                                for (size_t k = i; k < j; k++) {
                                    if (navs[k].spu_lba != 0) { rep = k; break; }
                                }

                                auto it = sig_to_idx.find(navs[i].sig);
                                if (it != sig_to_idx.end()) {
                                    skipped_dups++;
                                    BV_Menu_Entry& ex = ctx.bv_menus[it->second];
                                    // Prefer the VOBU that actually carries a subpicture.
                                    if (ex.spu_lba == 0 && navs[rep].spu_lba != 0) {
                                        ex.lba = navs[rep].lba;
                                        ex.pci = navs[rep].pci;
                                        ex.spu_lba = navs[rep].spu_lba;
                                    }
                                } else {
                                    sig_to_idx[navs[i].sig] = ctx.bv_menus.size();
                                    add_entry(navs[rep], run_first, run_end, run_vobus);
                                }
                                i = j;
                            }
                        }

                        if (!ctx.bv_menus.empty()) ctx.bv_selected_menu = 0;

                        char msg[256];
                        std::snprintf(msg, sizeof(msg), "[UI] Menu Viewer: %d menus found in %s (%d duplicates skipped)",
                                      (int)ctx.bv_menus.size(), name.c_str(), skipped_dups);
                        ctx.informer_logs.push_back(msg);
                    } else {
                        ctx.informer_logs.push_back("[UI] Menu Viewer: failed to parse " + name);
                    }
                }

                if (!ctx.bv_loaded_vob.empty()) {
                    ImGui::SeparatorText("Menus");
                    if (ctx.bv_menus.empty()) {
                        ImGui::TextDisabled("No NAV packs with buttons found in this VOB.");
                    } else {
                        ImGui::BeginChild("MenuList", ImVec2(240, 0), true);
                        {
                            ImGuiListClipper clipper;
                            clipper.Begin((int)ctx.bv_menus.size());
                            while (clipper.Step()) {
                                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
                                    const BV_Menu_Entry& m = ctx.bv_menus[i];
                                    char lbl[160];
                                    std::snprintf(lbl, sizeof(lbl),
                                                  "Menu #%d (LBA %u, %u btn, %s%s)##bv_%d",
                                                  i + 1, m.lba, (unsigned)m.pci.btn_ns,
                                                  (m.run_vobus > 1) ? "video" : "still",
                                                  m.spu_lba ? ", SPU" : "", i);
                                    if (ImGui::Selectable(lbl, ctx.bv_selected_menu == i)) {
                                        ctx.bv_selected_menu = i;
                                    }
                                }
                            }
                        }
                        ImGui::EndChild();
                        ImGui::SameLine();
                        ImGui::BeginChild("MenuCanvas", ImVec2(0, 0), true);
                        if (ctx.bv_selected_menu >= 0 &&
                            ctx.bv_selected_menu < (int)ctx.bv_menus.size()) {
                            const BV_Menu_Entry& m = ctx.bv_menus[ctx.bv_selected_menu];
                            const VOB_PCI& pci = m.pci;

                            ImGui::Text("Menu LBA %u | %d x %d | %u buttons | %s | SPU: %s | %s (%u VOBU)",
                                        m.lba, m.vob_width, m.vob_height, (unsigned)pci.btn_ns,
                                        (m.vob_width == 720 && m.vob_height == 576) ? "PAL" : "NTSC",
                                        m.spu_lba ? "yes" : "none",
                                        (m.run_vobus > 1) ? "animated video" : "still image",
                                        (unsigned)m.run_vobus);

                            // (Re)build the preview when the selection or video mode changes.
                            bool want_video = ctx.bv_show_video;
                            double frame_fps = 25.0;

                            // Byte range of this menu's contiguous VOBU run.
                            int64_t run_start_byte = 0;
                            int64_t run_end_byte = 0;
                            {
                                uint32_t vob_start = drive.get_file_start_lba(ctx.bv_loaded_vob);
                                if (vob_start != 0xFFFFFFFF && m.run_first_lba >= vob_start) {
                                    run_start_byte = (int64_t)(m.run_first_lba - vob_start) * 2048;
                                    if (m.run_end_lba > vob_start)
                                        run_end_byte = (int64_t)(m.run_end_lba - vob_start) * 2048;
                                }
                            }

                            bool need_render =
                                (ctx.bv_rendered_menu != ctx.bv_selected_menu) ||
                                (ctx.bv_rendered_video != (want_video ? 1 : 0));
                            if (need_render) {
                                ctx.bv_rendered_menu = ctx.bv_selected_menu;
                                ctx.bv_rendered_video = want_video ? 1 : 0;
                                ctx.bv_rgba.clear();
                                ctx.bv_decoder.close();
                                ctx.bv_decoder_menu = -1;

                                // Experimental: decode the menu's video background by
                                // byte offset (PTM is unreliable on some discs).
                                bool video_ready = false;
                                if (want_video) {
                                    std::string vob_path;
                                    if (drive.get_file_full_path(ctx.bv_loaded_vob, vob_path) &&
                                        ctx.bv_decoder.open(vob_path) &&
                                        ctx.bv_decoder.seek_byte(run_start_byte)) {
                                        Video_Frame vf;
                                        if (ctx.bv_decoder.next_frame(vf) &&
                                            vf.width == m.vob_width && vf.height == m.vob_height) {
                                            ctx.bv_rgba = std::move(vf.rgba);
                                            ctx.bv_decoder_menu = ctx.bv_selected_menu;
                                            frame_fps = ctx.bv_decoder.frame_rate();
                                            if (frame_fps < 1.0 || frame_fps > 120.0) frame_fps = 25.0;
                                            ctx.bv_next_frame_time = ImGui::GetTime() + 1.0 / frame_fps;
                                            video_ready = true;
                                        } else {
                                            ctx.bv_decoder.close();
                                            ctx.informer_logs.push_back(
                                                "[UI] Menu Viewer: video decode failed for " +
                                                ctx.bv_loaded_vob);
                                        }
                                    } else {
                                        ctx.bv_decoder.close();
                                        ctx.informer_logs.push_back(
                                            "[UI] Menu Viewer: cannot open/seek " +
                                            ctx.bv_loaded_vob);
                                    }
                                }

                                if (video_ready && m.spu_lba != 0) {
                                    // Composite the menu's subpicture (button artwork /
                                    // highlight) over the decoded video frame.
                                    SPU_Render_Output spu_out;
                                    if (build_spu_render(drive, ctx.vob_stats, ctx.pgc_entries,
                                                         ctx.bv_loaded_vob, m.spu_lba,
                                                         m.vob_width, m.vob_height, false,
                                                         spu_out) &&
                                        spu_out.rgba.size() == ctx.bv_rgba.size()) {
                                        for (size_t i = 0; i < ctx.bv_rgba.size(); i += 4) {
                                            uint8_t a = spu_out.rgba[i + 3];
                                            if (!a) continue;
                                            uint8_t ia = (uint8_t)(255 - a);
                                            for (int c = 0; c < 3; c++)
                                                ctx.bv_rgba[i + c] = (uint8_t)(
                                                    (spu_out.rgba[i + c] * a +
                                                     ctx.bv_rgba[i + c] * ia) / 255);
                                        }
                                    }
                                }
                                if (video_ready) {
                                    upload_rgba_texture(ctx.sdl_renderer, ctx.bv_texture,
                                                        ctx.bv_tex_w, ctx.bv_tex_h,
                                                        m.vob_width, m.vob_height,
                                                        ctx.bv_rgba.data());
                                }

                                if (!video_ready) {
                                    // Fallback (or normal mode): render the raw subpicture layer.
                                    if (m.spu_lba != 0) {
                                        VOB_Stats empty_stats;
                                        SPU_Render_Output out;
                                        try {
                                            if (build_spu_render(drive, empty_stats, ctx.pgc_entries,
                                                                 ctx.bv_loaded_vob, m.spu_lba,
                                                                 m.vob_width, m.vob_height, true, out)) {
                                                ctx.bv_rgba = std::move(out.rgba);
                                            }
                                        } catch (const std::exception& ex) {
                                            ctx.informer_logs.push_back("[UI] Menu Viewer: SPU exception: " +
                                                                        std::string(ex.what()));
                                        }
                                    }
                                    if (ctx.bv_rgba.empty()) {
                                        // No artwork at all: neutral placeholder so hitboxes stay readable.
                                        ctx.bv_rgba.assign((size_t)m.vob_width * m.vob_height * 4, 0);
                                        for (size_t p = 0; p < ctx.bv_rgba.size(); p += 4) {
                                            ctx.bv_rgba[p + 0] = 26;
                                            ctx.bv_rgba[p + 1] = 26;
                                            ctx.bv_rgba[p + 2] = 30;
                                            ctx.bv_rgba[p + 3] = 255;
                                        }
                                    }
                                    upload_rgba_texture(ctx.sdl_renderer, ctx.bv_texture,
                                                        ctx.bv_tex_w, ctx.bv_tex_h,
                                                        m.vob_width, m.vob_height,
                                                        ctx.bv_rgba.data());
                                }
                            }

                            // Animated playback: advance using the stream's real
                            // frame rate. The next-frame time accumulates (instead
                            // of resetting to "now"), so UI overshoot does not
                            // progressively slow the video down. Decode a few extra
                            // frames if we are behind.
                            if (want_video && ctx.bv_decoder_menu == ctx.bv_selected_menu) {
                                double now = ImGui::GetTime();
                                double fps = ctx.bv_decoder.frame_rate();
                                if (fps < 1.0 || fps > 120.0) fps = 25.0;
                                double interval = 1.0 / fps;
                                int64_t bound = (run_end_byte > 0) ? run_end_byte : -1;

                                bool got = false;
                                int budget = 4;
                                while (now >= ctx.bv_next_frame_time && budget-- > 0) {
                                    Video_Frame vf;
                                    bool ok = ctx.bv_decoder.next_frame(vf, bound) &&
                                              vf.width == m.vob_width && vf.height == m.vob_height;
                                    if (!ok) {
                                        // End of this menu's VOBU run: restart the loop.
                                        ok = ctx.bv_decoder.seek_byte(run_start_byte) &&
                                             ctx.bv_decoder.next_frame(vf, bound) &&
                                             vf.width == m.vob_width && vf.height == m.vob_height;
                                    }
                                    if (!ok) break;
                                    ctx.bv_rgba = std::move(vf.rgba);
                                    got = true;
                                    ctx.bv_next_frame_time += interval;
                                }
                                // Fell far behind (decode hitch/seek): resync.
                                if (ctx.bv_next_frame_time < now - 0.25)
                                    ctx.bv_next_frame_time = now;

                                if (got) {
                                    upload_rgba_texture(ctx.sdl_renderer, ctx.bv_texture,
                                                        ctx.bv_tex_w, ctx.bv_tex_h,
                                                        m.vob_width, m.vob_height,
                                                        ctx.bv_rgba.data());
                                }
                            }

                            // Audio preview: decode the menu's audio run and queue
                            // it to SDL, looping when the run ends.
                            if (ctx.bv_show_audio) {
                                SDL_AudioDeviceID dev = audio_preview_device(ctx);
                                if (dev) {
                                    if (ctx.bv_audio_menu != ctx.bv_selected_menu) {
                                        SDL_ClearQueuedAudio(dev);
                                        ctx.bv_audio.close();
                                        ctx.bv_audio_ok = false;
                                        std::string apath;
                                        if (drive.get_file_full_path(ctx.bv_loaded_vob, apath) &&
                                            ctx.bv_audio.open(apath, 48000, 2) &&
                                            ctx.bv_audio.seek_byte(run_start_byte)) {
                                            ctx.bv_audio_ok = true;
                                        } else {
                                            ctx.bv_audio.close();
                                            ctx.informer_logs.push_back(
                                                "[UI] Menu Viewer: no audio stream in " +
                                                ctx.bv_loaded_vob);
                                        }
                                        ctx.bv_audio_menu = ctx.bv_selected_menu;
                                    }

                                    if (ctx.bv_audio_ok) {
                                        int64_t ab = (run_end_byte > 0) ? run_end_byte : -1;
                                        const Uint32 target = 48000u * 2u * 2u / 8u; // ~125 ms
                                        Uint32 queued = SDL_GetQueuedAudioSize(dev);
                                        int budget = 8;
                                        while (queued < target && budget-- > 0) {
                                            Audio_Samples s;
                                            bool ok = ctx.bv_audio.next_samples(s, ab);
                                            if (!ok) {
                                                // Loop the menu audio.
                                                if (!ctx.bv_audio.seek_byte(run_start_byte))
                                                    break;
                                                ok = ctx.bv_audio.next_samples(s, ab);
                                            }
                                            if (!ok || s.pcm.empty()) break;
                                            SDL_QueueAudio(dev, s.pcm.data(), (Uint32)s.pcm.size());
                                            queued += (Uint32)s.pcm.size();
                                        }
                                    }
                                }
                            } else {
                                if (ctx.bv_audio_dev) SDL_ClearQueuedAudio(ctx.bv_audio_dev);
                                if (ctx.bv_audio_menu != -1) {
                                    ctx.bv_audio.close();
                                    ctx.bv_audio_menu = -1;
                                    ctx.bv_audio_ok = false;
                                }
                            }

                            float max_w = ImGui::GetContentRegionAvail().x;
                            float scale = 1.0f;
                            if (max_w > 10 && (float)m.vob_width * scale > max_w) {
                                scale = max_w / (float)m.vob_width;
                            }
                            ImVec2 canvas_size((float)m.vob_width * scale,
                                               (float)m.vob_height * scale);
                            ImVec2 p0 = ImGui::GetCursorScreenPos();
                            ImDrawList* dl = ImGui::GetWindowDrawList();

                            if (ctx.bv_texture) {
                                ImGui::Image((ImTextureID)(intptr_t)ctx.bv_texture, canvas_size);
                            } else {
                                dl->AddRectFilled(p0,
                                    ImVec2(p0.x + canvas_size.x, p0.y + canvas_size.y),
                                    IM_COL32(26, 26, 30, 255));
                                ImGui::Dummy(canvas_size);
                            }
                            dl->AddRect(p0,
                                ImVec2(p0.x + canvas_size.x, p0.y + canvas_size.y),
                                IM_COL32(80, 80, 80, 255));

                            if (ctx.bv_show_hitboxes) {
                                for (size_t bi = 0; bi < pci.buttons.size(); bi++) {
                                    const VOB_PCI::Button& b = pci.buttons[bi];
                                    float x0 = p0.x + (float)b.start_x * scale;
                                    float y0 = p0.y + (float)b.start_y * scale;
                                    float x1 = p0.x + (float)b.end_x * scale;
                                    float y1 = p0.y + (float)b.end_y * scale;
                                    ImU32 color = b.auto_action
                                        ? IM_COL32(255, 180, 0, 220)   // orange for auto-action
                                        : IM_COL32(80, 200, 80, 220);  // green for normal
                                    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), color, 0.0f, 0, 2.0f);
                                    char lbl[16];
                                    std::snprintf(lbl, sizeof(lbl), "%d", (int)bi + 1);
                                    dl->AddText(ImVec2((x0 + x1) * 0.5f - 4.0f,
                                                       (y0 + y1) * 0.5f - 8.0f),
                                                color, lbl);
                                }
                            }

                            ImGui::SeparatorText("Buttons");
                            for (size_t bi = 0; bi < pci.buttons.size(); bi++) {
                                const VOB_PCI::Button& b = pci.buttons[bi];
                                DVD_Command decoded;
                                decode_command(b.command, decoded, ctx.pgc_disable_hex);
                                ImGui::Text("#%d: (%u,%u) - (%u,%u)%s | cmd=%s",
                                            (int)bi + 1, b.start_x, b.start_y, b.end_x, b.end_y,
                                            b.auto_action ? " [auto]" : "",
                                            decoded.mnemonic.c_str());
                            }
                        } else {
                            ImGui::TextDisabled("Select a menu on the left.");
                        }
                        ImGui::EndChild();
                    }
                }
            }
        }

        ImGui::End();
    }

    // VOB Informer window
    if (ctx.show_vob_informer) {
        ImGui::SetNextWindowSize(ImVec2(900, 700), ImGuiCond_FirstUseEver);
        ImGui::Begin("VOB Informer", &ctx.show_vob_informer);

        ImGui::Text("Parse a single VOB file (video object).");
        ImGui::TextDisabled("Use 'Open Folder...' first to mount VIDEO_TS, then choose a VOB file here.");
        ImGui::Separator();

        // List of available VOB files (from drive layout)
        if (!drive.is_inserted()) {
            ImGui::TextDisabled("No disc mounted.");
        } else {
            // Refresh VOB list from drive layout if empty
            if (ctx.vob_list_cache.empty()) {
                ctx.vob_list_cache = drive.get_vob_files();
            }

            if (ctx.vob_list_cache.empty()) {
                ImGui::TextDisabled("No VOB files found in disc layout.");
            } else {
                if (ctx.vob_list_selected < 0) ctx.vob_list_selected = 0;
                if (ctx.vob_list_selected >= (int)ctx.vob_list_cache.size())
                    ctx.vob_list_selected = (int)ctx.vob_list_cache.size() - 1;

                const char* preview = ctx.vob_list_cache[ctx.vob_list_selected].c_str();
                if (ImGui::BeginCombo("VOB file", preview)) {
                    for (int i = 0; i < (int)ctx.vob_list_cache.size(); i++) {
                        bool is_selected = (ctx.vob_list_selected == i);
                        if (ImGui::Selectable(ctx.vob_list_cache[i].c_str(), is_selected)) {
                            ctx.vob_list_selected = i;
                        }
                        if (is_selected) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (ImGui::Button("Parse VOB")) {
                    const std::string& name = ctx.vob_list_cache[ctx.vob_list_selected];
                    VOB_Parser vp(drive);
                    if (vp.parse_vob(name, ctx.vob_stats)) {
                        ctx.vob_loaded_name = name;
                        ctx.informer_logs.push_back(std::string("[UI] VOB Informer: parsed ") + name +
                            " (" + std::to_string(ctx.vob_stats.total_packs) + " packs)");
                    } else {
                        ctx.informer_logs.push_back(std::string("[UI] VOB Informer: failed to parse ") + name);
                    }
                }
            }
            ImGui::Separator();

            if (!ctx.vob_loaded_name.empty()) {
                ImGui::Text("Loaded: %s", ctx.vob_loaded_name.c_str());
                ImGui::Text("Total packs: %u", ctx.vob_stats.total_packs);

                if (ImGui::BeginTable("VOBStats", 3,
                        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("Pack type", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("%", ImGuiTableColumnFlags_WidthFixed, 80.0f);
                    ImGui::TableHeadersRow();
                    auto row = [&](const char* name, uint32_t count) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(name);
                        ImGui::TableSetColumnIndex(1); ImGui::Text("%u", count);
                        ImGui::TableSetColumnIndex(2);
                        float pct = ctx.vob_stats.total_packs > 0
                            ? 100.0f * (float)count / (float)ctx.vob_stats.total_packs : 0.0f;
                        ImGui::Text("%.2f", pct);
                    };
                    row("NAV (PCI+DSI)", ctx.vob_stats.nav_packs);
                    row("Video (0xE0-0xEF)", ctx.vob_stats.video_packs);
                    row("Audio MPEG (0xC0-0xDF)", ctx.vob_stats.audio_mpeg_packs);
                    row("Audio AC3 (substream 0x80-0x87)", ctx.vob_stats.audio_ac3_packs);
                    row("Audio DTS (substream 0x88-0x8F)", ctx.vob_stats.audio_dts_packs);
                    row("Audio LPCM (substream 0xA0-0xA7)", ctx.vob_stats.audio_lpcm_packs);
                    row("Subpicture (0x20-0x3F)", ctx.vob_stats.subpicture_packs);
                    row("Padding (0xBE)", ctx.vob_stats.padding_packs);
                    row("Unknown", ctx.vob_stats.unknown_packs);
                    ImGui::EndTable();
                }

                ImGui::SeparatorText("NAV packs (click to inspect PCI/DSI)");
                if (!ctx.vob_stats.nav_pack_details.empty()) {
                    ImGui::BeginChild("NAVList", ImVec2(220, 300), true);
                    for (size_t i = 0; i < ctx.vob_stats.nav_pack_details.size(); i++) {
                        const VOB_Nav_Pack_Info& info = ctx.vob_stats.nav_pack_details[i];
                        char label[64];
                        std::snprintf(label, sizeof(label), "LBA %u (PCI %u, DSI %u)##nav_%d",
                                      info.lba, info.pci_size, info.dsi_size, (int)i);
                        bool selected = (ctx.nav_selected_lba == info.lba);
                        if (ImGui::Selectable(label, selected)) {
                            ctx.nav_selected_lba = info.lba;
                            VOB_Parser vp(drive);
                            ctx.nav_parsed_ok = vp.parse_nav_pack_at(info.lba, ctx.nav_pci, ctx.nav_dsi);
                            if (!ctx.nav_parsed_ok) {
                                ctx.informer_logs.push_back("[UI] failed to parse NAV pack at LBA " + std::to_string(info.lba));
                            }
                        }
                    }
                    ImGui::EndChild();
                    ImGui::SameLine();
                    ImGui::BeginChild("NAVDetail", ImVec2(0, 300), true);
                    if (ctx.nav_parsed_ok) {
                        ImGui::Text("NAV pack at LBA %u", ctx.nav_selected_lba);
                        if (ImGui::BeginTabBar("NAVTabs", ImGuiTabBarFlags_None)) {
                            if (ImGui::BeginTabItem("PCI")) {
                                ImGui::Text("PCI_GI:");
                                ImGui::Text("  nv_pck_lbn    = %u (0x%08X)", ctx.nav_pci.nv_pck_lbn, ctx.nav_pci.nv_pck_lbn);
                                ImGui::Text("  vobu_cat      = 0x%04X", ctx.nav_pci.vobu_cat);
                                ImGui::Text("  vobu_uop_ctl  = 0x%08X", ctx.nav_pci.vobu_uop_ctl);
                                ImGui::Text("  vobu_s_ptm    = %u", ctx.nav_pci.vobu_s_ptm);
                                ImGui::Text("  vobu_e_ptm    = %u", ctx.nav_pci.vobu_e_ptm);
                                ImGui::Text("  c_eltm        = %02u:%02u:%02u:%02u @ %u fps",
                                            ctx.nav_pci.c_eltm_hh, ctx.nav_pci.c_eltm_mm,
                                            ctx.nav_pci.c_eltm_ss, ctx.nav_pci.c_eltm_ff, ctx.nav_pci.c_eltm_fps);
                                ImGui::Separator();
                                ImGui::Text("HLI_GI:");
                                ImGui::Text("  hli_ss        = 0x%04X", ctx.nav_pci.hli_ss);
                                ImGui::Text("  hli_s_ptm     = %u", ctx.nav_pci.hli_s_ptm);
                                ImGui::Text("  hli_e_ptm     = %u", ctx.nav_pci.hli_e_ptm);
                                ImGui::Text("  btn_sl_e_ptm  = %u", ctx.nav_pci.btn_sl_e_ptm);
                                ImGui::Text("  btn_md        = 0x%04X", ctx.nav_pci.btn_md);
                                ImGui::Text("    btngr_ns    = %u", ctx.nav_pci.btn_md_btngr_ns);
                                ImGui::Text("    btngr1_ty   = 0x%X (PS/LB/Normal)", ctx.nav_pci.btn_md_btngr1_ty);
                                ImGui::Text("    btngr2_ty   = 0x%X", ctx.nav_pci.btn_md_btngr2_ty);
                                ImGui::Text("    btngr3_ty   = 0x%X", ctx.nav_pci.btn_md_btngr3_ty);
                                ImGui::Text("  btn_sn        = %u", ctx.nav_pci.btn_sn);
                                ImGui::Text("  btn_ns        = %u", ctx.nav_pci.btn_ns);
                                ImGui::Text("  nsl_btn_ns    = %u", ctx.nav_pci.nsl_btn_ns);
                                ImGui::Text("  fosl_btnn     = %u", ctx.nav_pci.fosl_btnn);
                                ImGui::Text("  foac_btnn     = %u", ctx.nav_pci.foac_btnn);
                                ImGui::Separator();
                                ImGui::Text("Buttons (%d):", (int)ctx.nav_pci.buttons.size());
                                for (size_t bi = 0; bi < ctx.nav_pci.buttons.size(); bi++) {
                                    const VOB_PCI::Button& btn = ctx.nav_pci.buttons[bi];
                                    DVD_Command decoded;
                                    decode_command(btn.command, decoded, ctx.pgc_disable_hex);
                                    ImGui::Text("  #%d: rect (%u,%u)-(%u,%u), auto=%d, cmd=%s",
                                                (int)bi + 1, btn.start_x, btn.start_y, btn.end_x, btn.end_y,
                                                btn.auto_action ? 1 : 0, decoded.mnemonic.c_str());
                                }
                                ImGui::EndTabItem();
                            }
                            if (ImGui::BeginTabItem("Subpicture")) {
                                if (!ctx.vob_stats.subpicture_pack_details.empty()) {
                                    ImGui::TextDisabled("Pick a subpicture pack (from %d found).",
                                                        (int)ctx.vob_stats.subpicture_pack_details.size());

                                    if (!ctx.spu_export.active) {
                                        bool have_sel = (ctx.spu_selected_lba != 0xFFFFFFFF);
                                        if (!have_sel) ImGui::BeginDisabled();
                                        if (ImGui::Button("Export selected subpicture to PNG")) {
                                            std::string def = "subpicture_" +
                                                std::to_string(ctx.spu_selected_lba) + ".png";
                                            auto path = pfd::save_file("Export subpicture to PNG", def,
                                                                       {"PNG image", "*.png"}).result();
                                            if (!path.empty()) {
                                                ctx.spu_export = SPU_Export_Job{};
                                                ctx.spu_export.active = true;
                                                ctx.spu_export.all = false;
                                                ctx.spu_export.single_lba = ctx.spu_selected_lba;
                                                ctx.spu_export.out_file = path;
                                            }
                                        }
                                        if (!have_sel) ImGui::EndDisabled();
                                        ImGui::SameLine();
                                        if (ImGui::Button("Export all subpictures to PNG")) {
                                            auto dir = pfd::select_folder(
                                                "Select output folder for subpictures", ".").result();
                                            if (!dir.empty()) {
                                                ctx.spu_export = SPU_Export_Job{};
                                                ctx.spu_export.active = true;
                                                ctx.spu_export.all = true;
                                                ctx.spu_export.out_dir = dir;
                                                ctx.spu_export.total =
                                                    ctx.vob_stats.subpicture_pack_details.size();
                                            }
                                        }
                                    } else {
                                        float progress = ctx.spu_export.total
                                            ? (float)ctx.spu_export.index / (float)ctx.spu_export.total
                                            : 0.0f;
                                        char overlay[64];
                                        std::snprintf(overlay, sizeof(overlay), "%zu / %zu",
                                                      ctx.spu_export.index, ctx.spu_export.total);
                                        ImGui::ProgressBar(progress, ImVec2(-1, 0), overlay);
                                    }

                                    ImGui::BeginChild("SubpicList", ImVec2(220, 200), true);
                                    {
                                        ImGuiListClipper clipper;
                                        clipper.Begin((int)ctx.vob_stats.subpicture_pack_details.size());
                                        while (clipper.Step()) {
                                            for (int si = clipper.DisplayStart; si < clipper.DisplayEnd; si++) {
                                                const VOB_Subpicture_Pack_Info& sp =
                                                    ctx.vob_stats.subpicture_pack_details[si];
                                                char lbl[128];
                                                if (sp.has_pts)
                                                    std::snprintf(lbl, sizeof(lbl),
                                                                  "SP LBA %u (sub 0x%02X, PTS %u)##sp_%d",
                                                                  sp.lba, sp.substream, sp.pts, si);
                                                else
                                                    std::snprintf(lbl, sizeof(lbl),
                                                                  "SP LBA %u (sub 0x%02X, no PTS)##sp_%d",
                                                                  sp.lba, sp.substream, si);
                                                if (ImGui::Selectable(lbl, ctx.spu_selected_lba == sp.lba)) {
                                                    ctx.spu_selected_lba = sp.lba;
                                                    SPU_Render_Output out;
                                                    bool ok = false;
                                                    try {
                                                        ok = build_spu_render(drive, ctx.vob_stats,
                                                                              ctx.pgc_entries,
                                                                              ctx.vob_loaded_name, sp.lba,
                                                                              ctx.spu_canvas_w, ctx.spu_canvas_h,
                                                                              false, out);
                                                    } catch (const std::exception& ex) {
                                                        ctx.informer_logs.push_back("[UI] EXCEPTION parsing SPU: " + std::string(ex.what()));
                                                        ok = false;
                                                    }
                                                    if (ok) {
                                                        ctx.spu_parsed_ok = true;
                                                        ctx.spu_parsed = std::move(out.spu);
                                                        ctx.spu_state = std::move(out.state);
                                                        ctx.spu_rgba = std::move(out.rgba);
                                                        upload_rgba_texture(ctx.sdl_renderer, ctx.spu_texture,
                                                                            ctx.spu_tex_w, ctx.spu_tex_h,
                                                                            ctx.spu_canvas_w, ctx.spu_canvas_h,
                                                                            ctx.spu_rgba.data());
                                                    } else {
                                                        ctx.spu_parsed_ok = false;
                                                        ctx.informer_logs.push_back("[UI] failed to parse SPU at LBA " + std::to_string(sp.lba));
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    ImGui::EndChild();

                                    if (ctx.spu_parsed_ok) {
                                        ImGui::SameLine();
                                        ImGui::BeginChild("SubpicInfo", ImVec2(0, 200), true);
                                        ImGui::Text("SPU: %u bytes, %d DCSQs",
                                                    (unsigned)ctx.spu_parsed.spdsz,
                                                    (int)ctx.spu_parsed.dcsqs.size());
                                        if (!ctx.spu_parsed.dcsqs.empty()) {
                                            const SP_DCSQ& d = ctx.spu_parsed.dcsqs[0];
                                            ImGui::Text("DCSQ[0]: stm=%u, next=%u",
                                                        d.stm, d.next_offset);
                                            for (size_t ci = 0; ci < d.commands.size(); ci++) {
                                                const SP_Command& c = d.commands[ci];
                                                char args[64] = "";
                                                int off = 0;
                                                for (int ai = 0; ai < c.args_len && ai < 8; ai++) {
                                                    off += std::snprintf(args + off, sizeof(args) - off,
                                                                         "%02X ", c.args[ai]);
                                                }
                                                ImGui::Text("  %s %s", sp_opcode_name(c.opcode), args);
                                            }
                                        }
                                        ImGui::Text("display area: (%u,%u)-(%u,%u) %dx%d",
                                                    ctx.spu_state.start_x, ctx.spu_state.start_y,
                                                    ctx.spu_state.end_x, ctx.spu_state.end_y,
                                                    ctx.spu_state.width, ctx.spu_state.height);
                                        ImGui::Text("colors: %u %u %u %u | contrasts: %u %u %u %u",
                                                    ctx.spu_state.colors[0], ctx.spu_state.colors[1],
                                                    ctx.spu_state.colors[2], ctx.spu_state.colors[3],
                                                    ctx.spu_state.contrasts[0], ctx.spu_state.contrasts[1],
                                                    ctx.spu_state.contrasts[2], ctx.spu_state.contrasts[3]);
                                        ImGui::TextDisabled("Decoded pixels: %dx%d", ctx.spu_state.width, ctx.spu_state.height);
                                        if (ctx.spu_texture) {
                                            ImVec2 avail = ImGui::GetContentRegionAvail();
                                            float scale = 1.0f;
                                            if (avail.x > 10 && ctx.spu_canvas_w > 0) {
                                                scale = std::min(avail.x / (float)ctx.spu_canvas_w, 1.0f);
                                            }
                                            if (scale < 0.1f) scale = 0.1f;
                                            ImVec2 sz((float)ctx.spu_canvas_w * scale,
                                                      (float)ctx.spu_canvas_h * scale);
                                            ImGui::Image((ImTextureID)(intptr_t)ctx.spu_texture, sz);
                                        }
                                        ImGui::EndChild();
                                    }
                                } else {
                                    ImGui::TextDisabled("No subpicture packs found in this VOB.");
                                }
                                ImGui::EndTabItem();
                            }
                            if (ImGui::BeginTabItem("Raw PCI")) {
                                // Hex dump of PCI data: offset 43..1022 (980 bytes)
                                // We need the actual sector bytes. For now, re-read sector.
                                uint8_t sector[2048];
                                if (drive.read_sector(ctx.nav_selected_lba, sector)) {
                                    const uint8_t* pci = sector + 43;
                                    for (int row = 0; row < 62; row++) { // 62*16 = 992 >= 980
                                        char line[256];
                                        int pos = 0;
                                        pos += std::snprintf(line + pos, sizeof(line) - pos, "%04X: ", row * 16);
                                        for (int col = 0; col < 16 && (row * 16 + col) < 980; col++) {
                                            pos += std::snprintf(line + pos, sizeof(line) - pos, "%02X ",
                                                                 pci[row * 16 + col]);
                                        }
                                        ImGui::TextUnformatted(line);
                                    }
                                } else {
                                    ImGui::TextDisabled("Failed to read sector");
                                }
                                ImGui::EndTabItem();
                            }
                            if (ImGui::BeginTabItem("DSI")) {
                                ImGui::Text("DSI_GI:");
                                ImGui::Text("  nv_pck_scr     = %u", ctx.nav_dsi.nv_pck_scr);
                                ImGui::Text("  nv_pck_lbn     = %u", ctx.nav_dsi.nv_pck_lbn);
                                ImGui::Text("  vobu_ea        = %u", ctx.nav_dsi.vobu_ea);
                                ImGui::Text("  vobu_1stref_ea = %u", ctx.nav_dsi.vobu_1stref_ea);
                                ImGui::Text("  vobu_2ndref_ea = %u", ctx.nav_dsi.vobu_2ndref_ea);
                                ImGui::Text("  vobu_3rdref_ea = %u", ctx.nav_dsi.vobu_3rdref_ea);
                                ImGui::Text("  vobu_vob_idn   = %u", ctx.nav_dsi.vobu_vob_idn);
                                ImGui::Text("  vobu_c_idn     = %u", ctx.nav_dsi.vobu_c_idn);
                                ImGui::Text("  c_eltm         = %02u:%02u:%02u:%02u @ %u fps",
                                            ctx.nav_dsi.c_eltm_hh, ctx.nav_dsi.c_eltm_mm,
                                            ctx.nav_dsi.c_eltm_ss, ctx.nav_dsi.c_eltm_ff, ctx.nav_dsi.c_eltm_fps);
                                ImGui::Separator();
                                ImGui::Text("SML_PBI:");
                                ImGui::Text("  ilvu        = 0x%04X", ctx.nav_dsi.ilvu);
                                ImGui::Text("  ilvu_ea     = %u", ctx.nav_dsi.ilvu_ea);
                                ImGui::Text("  nxt_ilvu_sa = %u", ctx.nav_dsi.nxt_ilvu_sa);
                                ImGui::Text("  nxt_ilvu_sz = %u", ctx.nav_dsi.nxt_ilvu_sz);
                                ImGui::Text("  vob_v_s_ptm = %u", ctx.nav_dsi.vob_v_s_ptm);
                                ImGui::Text("  vob_v_e_ptm = %u", ctx.nav_dsi.vob_v_e_ptm);
                                ImGui::Separator();
                                ImGui::Text("  a_synca[0]  = 0x%04X", ctx.nav_dsi.a_synca[0]);
                                ImGui::Text("  sp_synca[0] = 0x%08X", ctx.nav_dsi.sp_synca[0]);
                                ImGui::EndTabItem();
                            }
                            ImGui::EndTabBar();
                        }
                    } else {
                        ImGui::TextDisabled("Click a NAV pack on the left.");
                    }
                    ImGui::EndChild();
                } else {
                    ImGui::TextDisabled("No NAV packs found.");
                }
            }
        }

        ImGui::End();
    }

    // Player Editor window
    if (ctx.show_player_editor) {
        ImGui::SetNextWindowSize(ImVec2(700, 700), ImGuiCond_FirstUseEver);
        ImGui::Begin("Player Editor (SPRM)", &ctx.show_player_editor);

        ImGui::Text("Edit SPRM registers. Defaults match a Region 1 player.");
        ImGui::TextDisabled("Config: saves/playerconfig.cfg  (loaded at startup)");
        ImGui::Separator();

        if (ImGui::Button("Reset to Defaults")) {
            vm.reset_sprm_defaults();
        }
        ImGui::SameLine();
        if (ImGui::Button("Save")) {
            std::filesystem::create_directories("saves");
            if (vm.save_sprm_config("saves/playerconfig.cfg")) {
                ctx.informer_logs.push_back("[UI] Player Editor: SPRM saved to saves/playerconfig.cfg");
            } else {
                ctx.informer_logs.push_back("[UI] Player Editor: FAILED to save SPRM");
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Load")) {
            if (vm.load_sprm_config("saves/playerconfig.cfg")) {
                ctx.informer_logs.push_back("[UI] Player Editor: SPRM loaded from saves/playerconfig.cfg");
            } else {
                ctx.informer_logs.push_back("[UI] Player Editor: no config file, using defaults");
            }
        }
        ImGui::Separator();

        // SPRM names (matching docs/dvd_spec_notes.md)
        static const char* sprm_names[24] = {
            "Menu description (lang)",
            "Audio stream",
            "Subpicture stream",
            "Angle",
            "Title",
            "PTT (chapter)",
            "Program",
            "Cell",
            "Highlighted button",
            "Nav timer",
            "NV_PGCN",
            "Karaoke audio mix",
            "Parental country",
            "Parental level",
            "Player region",
            "Reserved",
            "Reserved",
            "Reserved",
            "Reserved",
            "Reserved",
            "Region code",
            "Reserved",
            "Reserved",
            "Reserved"
        };

        if (ImGui::BeginTable("SPRMTableEdit", 4,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("SPRM", ImGuiTableColumnFlags_WidthFixed, 60.0f);
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Value (edit)", ImGuiTableColumnFlags_WidthFixed, 160.0f);
            ImGui::TableSetupColumn("Hex", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            ImGui::TableHeadersRow();

            for (int i = 0; i < 24; i++) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%d", i);
                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(sprm_names[i]);
                ImGui::TableSetColumnIndex(2);
                int tmp = (int)vm.SPRM[i];
                char input_id[32];
                std::snprintf(input_id, sizeof(input_id), "##sprm_%d", i);
                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputInt(input_id, &tmp, 1, 10)) {
                    if (tmp < 0) tmp = 0;
                    if (tmp > 0xFFFF) tmp = 0xFFFF;
                    vm.SPRM[i] = (uint16_t)tmp;
                }
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("0x%04X", (unsigned)vm.SPRM[i]);
            }
            ImGui::EndTable();
        }

        ImGui::End();
    }

    // Enhancements window
    if (ctx.show_enhancements) {
        ImGui::SetNextWindowSize(ImVec2(560, 330), ImGuiCond_FirstUseEver);
        ImGui::Begin("Enhancements", &ctx.show_enhancements);

        ImGui::Text("Real-time spatial upscaling for the player surface.");
        ImGui::Separator();

        const char* modes[] = { "Off",
                                "Hardware / GPU (fast, recommended)",
                                "Bilinear (CPU)",
                                "Lanczos3 + sharpening (CPU, quality)",
                                "Nearest neighbor (GPU, crisp / no blur)" };
        if (ImGui::Combo("Upscaler", &ctx.enh_mode, modes, IM_ARRAYSIZE(modes))) {
            ctx.enh_mode = std::clamp(ctx.enh_mode, 0, 4);
            ctx.pl_enh_dirty = true;
            save_enh_settings(ctx);
        }
        if (ctx.enh_mode == 1) {
            ImGui::TextDisabled("Native frame is scaled by the GPU during the final blit.");
            ImGui::TextDisabled("No per-frame CPU work; the smooth path.");
        }
        if (ctx.enh_mode == 4) {
            ImGui::TextDisabled("Nearest neighbor: crisp pixels, no filtering or blur.");
            ImGui::TextDisabled("Also GPU-based, with no per-frame CPU work.");
        }
        if (ctx.enh_mode == 2 || ctx.enh_mode == 3) {
            if (ImGui::SliderFloat("Sharpening", &ctx.enh_sharpness, 0.0f, 1.0f, "%.2f")) {
                ctx.pl_enh_dirty = true;
                save_enh_settings(ctx);
            }
            ImGui::Text("Scale: up to %dx  (%dx%d -> max %dx%d, capped to window)",
                        ctx.enh_scale, ctx.pl_w, ctx.pl_h,
                        ctx.pl_w * ctx.enh_scale, ctx.pl_h * ctx.enh_scale);
        }

        ImGui::Separator();
        ImGui::Text("Player");
        if (ImGui::Checkbox("Realism mode", &ctx.realism_mode)) {
            if (!ctx.realism_mode) ctx.pl_nav_pending = false;
            save_enh_settings(ctx);
        }
        ImGui::TextDisabled("Adds ~1s disc seek/read latency before transitions.");
        ImGui::TextDisabled("Only applies to ISO/folder dumps, not real optical discs.");

        ImGui::End();
        if (!ctx.show_enhancements) save_enh_settings(ctx);
    }

    // CLUT Viewer: inspect the 16-entry colour palette of a PGC and the PCI
    // selection/action colour schemes used for button highlighting.
    if (ctx.show_clut_viewer) {
        ImGui::SetNextWindowSize(ImVec2(500, 620), ImGuiCond_FirstUseEver);
        ImGui::Begin("CLUT Viewer", &ctx.show_clut_viewer);

        const PGC* pgc = nullptr;
        const char* src_label = "none";
        if (ctx.pl_active) {
            pgc = &ctx.pl_pgc;
            src_label = "Playing PGC";
        } else if (ctx.pgc_selected_index >= 0 &&
                   ctx.pgc_selected_index < (int)ctx.pgc_entries.size()) {
            pgc = &ctx.pgc_entries[ctx.pgc_selected_index].pgc;
            src_label = "Selected PGC";
        }

        auto clut_rgb = [&](int idx, uint8_t& r, uint8_t& g, uint8_t& b) {
            r = g = b = 0;
            if (!pgc || idx < 0 || idx > 15) return;
            // PGC CLUT entry is (0, Y, Cr, Cb).
            ycbcr_to_rgb(pgc->clut[idx][1], pgc->clut[idx][3],
                         pgc->clut[idx][2], r, g, b);
        };

        if (!pgc) {
            ImGui::TextDisabled("No PGC palette available.");
            ImGui::TextDisabled("Start playback or select a PGC in the PGC Explorer.");
        } else {
            ImGui::Text("%s", src_label);
            if (ctx.pl_active) {
                ImGui::SameLine();
                ImGui::TextDisabled("(%s %d PGC %d)", ctx.pl_domain.c_str(),
                                    ctx.pl_vts, ctx.pl_pgc_index + 1);
            }
            ImGui::Separator();
            if (ImGui::BeginTable("clut_table", 4,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                    ImGuiTableFlags_SizingFixedFit)) {
                ImGui::TableSetupColumn("Idx", ImGuiTableColumnFlags_WidthFixed, 34.0f);
                ImGui::TableSetupColumn("Colour", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableSetupColumn("Y / Cr / Cb", ImGuiTableColumnFlags_WidthFixed, 110.0f);
                ImGui::TableSetupColumn("RGB", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();
                for (int i = 0; i < 16; i++) {
                    uint8_t r, g, b;
                    clut_rgb(i, r, g, b);
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::Text("%2d", i);
                    ImGui::TableSetColumnIndex(1);
                    char id[24];
                    std::snprintf(id, sizeof(id), "##clut_%d", i);
                    ImGui::ColorButton(id, ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, 1.0f),
                                       0, ImVec2(52, 18));
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%3u / %3u / %3u",
                                (unsigned)pgc->clut[i][1], (unsigned)pgc->clut[i][2],
                                (unsigned)pgc->clut[i][3]);
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%3u, %3u, %3u", (unsigned)r, (unsigned)g, (unsigned)b);
                }
                ImGui::EndTable();
            }
        }

        if (ctx.pl_has_pci) {
            ImGui::Separator();
            ImGui::Text("PCI highlight schemes (SL_COLI)");
            ImGui::TextDisabled("Selection = bytes 0-3, action = bytes 4-7");
            auto swatch = [&](int color_idx, const char* id) {
                uint8_t r, g, b;
                clut_rgb(color_idx, r, g, b);
                ImGui::ColorButton(id, ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, 1.0f),
                                   0, ImVec2(20, 18));
            };
            for (int s = 0; s < 3; s++) {
                const uint8_t* sl = ctx.pl_pci.sl_coli[s];
                ImGui::Text("Scheme %d", s + 1);
                int offs[2] = { 0, 4 };
                const char* names[2] = { "  selection", "  action" };
                for (int st = 0; st < 2; st++) {
                    int o = offs[st];
                    ImGui::TextUnformatted(names[st]);
                    for (int c = 3; c >= 0; c--) {
                        int color = (sl[o + (c >= 2 ? 0 : 1)] >>
                                     (c == 3 || c == 1 ? 4 : 0)) & 0xF;
                        int contr = (sl[o + (c >= 2 ? 2 : 3)] >>
                                     (c == 3 || c == 1 ? 4 : 0)) & 0xF;
                        char id[48];
                        std::snprintf(id, sizeof(id), "##sw_%d_%d_%d", s, st, c);
                        ImGui::SameLine();
                        swatch(color, id);
                        ImGui::SameLine();
                        ImGui::TextDisabled("C%d=%X/%X", c, color, contr);
                    }
                }
            }
            ImGui::Separator();
            int hl = ctx.pl_highlight;
            int act = ctx.pl_action_button;
            if (hl >= 0 && hl < (int)ctx.pl_pci.buttons.size()) {
                ImGui::Text("Highlighted button: %d (coln=%u)  state: %s",
                            hl + 1, (unsigned)ctx.pl_pci.buttons[hl].btn_coln,
                            (act == hl) ? "ACTION" : "SELECTION");
            }
            ImGui::TextDisabled("Action button: %s", act >= 0 ? "pressed" : "none");
        } else {
            ImGui::Separator();
            ImGui::TextDisabled("No PCI (button) information loaded.");
        }

        ImGui::End();
    }

    if (ctx.show_reg_watcher) {
        ImGui::SetNextWindowSize(ImVec2(350, 450), ImGuiCond_FirstUseEver);
        ImGui::Begin("Reg Watcher", &ctx.show_reg_watcher);

        if (ImGui::BeginTabBar("RegTabs", ImGuiTabBarFlags_None)) {

            if (ImGui::BeginTabItem("GPRM (General)")) {
                if (ImGui::BeginTable("GPRMTable", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
                    ImGui::TableSetupColumn("Register", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("Value (DEC)", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("Value (HEX)", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableHeadersRow();

                    for (int i = 0; i < 16; i++) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("GPRM[%d]", i);

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%u", vm.GPRM[i]);

                        ImGui::TableSetColumnIndex(2);
                        ImGui::Text("0x%04X", vm.GPRM[i]);
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("SPRM (System)")) {
                if (ImGui::BeginTable("SPRMTable", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
                    ImGui::TableSetupColumn("Register", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("Value (DEC)", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("Value (HEX)", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableHeadersRow();

                    for (int i = 0; i < 24; i++) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("SPRM[%d]", i);

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%u", vm.SPRM[i]);

                        ImGui::TableSetColumnIndex(2);
                        ImGui::Text("0x%04X", vm.SPRM[i]);
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::End();
    }

}
