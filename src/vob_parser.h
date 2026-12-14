#pragma once
#include <cstdint>
#include <string>
#include <vector>

class DVD_Drive;

enum class VOB_Pack_Type {
    Unknown,
    Navigation,   // NAV pack: PCI + DSI
    Video,        // MPEG video (0xE0-0xEF)
    Audio_MPEG,   // MPEG audio (0xC0-0xDF)
    Audio_AC3,    // Private stream 1, substream 0x80-0x87
    Audio_DTS,    // Private stream 1, substream 0x88-0x8F
    Audio_LPCM,   // Private stream 1, substream 0xA0-0xA7
    Subpicture,   // Private stream 1, substream 0x20-0x3F
    Padding,      // Padding stream (0xBE)
    Other         // anything else
};

struct VOB_Nav_Pack_Info {
    uint32_t lba;              // absolute LBA of this NAV pack
    uint32_t pci_size;         // payload size of PCI packet (without 6-byte PES header)
    uint32_t dsi_size;         // payload size of DSI packet
    uint32_t vobu_s_ptm = 0;   // presentation time of this VOBU (90 kHz)
    uint32_t vobu_e_ptm = 0;   // end presentation time of this VOBU
};


struct VOB_Subpicture_Pack_Info {
    uint32_t lba;
    uint8_t  substream;   // 0x20..0x3F
    uint32_t pes_len;
    uint32_t payload_offset; // offset within sector (after PES header + substream byte)
    bool     has_pts = false;
    uint32_t pts = 0;     // PES presentation time (90 kHz)
};
struct VOB_Stats {
    uint32_t total_packs = 0;
    uint32_t nav_packs = 0;
    uint32_t video_packs = 0;
    uint32_t audio_mpeg_packs = 0;
    uint32_t audio_ac3_packs = 0;
    uint32_t audio_dts_packs = 0;
    uint32_t audio_lpcm_packs = 0;
    uint32_t subpicture_packs = 0;
    uint32_t padding_packs = 0;
    uint32_t unknown_packs = 0;

    // For NAV packs, remember their LBA and packet sizes so we can inspect later.
    std::vector<VOB_Nav_Pack_Info> nav_pack_details;
    std::vector<VOB_Subpicture_Pack_Info> subpicture_pack_details;
    bool subpicture_has_pts = false;  // any subpicture carried a PES PTS
};


// ============================================================================
// PCI (Presentation Control Information) — from docs/dvd_spec_notes.md
// All offsets are RELATIVE TO THE START OF NAV PACK SECTOR (00 00 01 BA = 0).
// PCI data starts at 0x2D (after pack header, system header, PES header, substream).
// ============================================================================

struct VOB_PCI {
    // PCI_GI
    uint32_t nv_pck_lbn;       // 0x2D
    uint16_t vobu_cat;         // 0x31
    uint16_t reserved1;        // 0x33
    uint32_t vobu_uop_ctl;     // 0x35
    uint32_t vobu_s_ptm;       // 0x39
    uint32_t vobu_e_ptm;       // 0x3D
    uint32_t vobu_se_e_ptm;    // 0x41
    uint32_t c_eltm_raw;       // 0x45 (BCD)
    uint8_t  c_eltm_hh, c_eltm_mm, c_eltm_ss, c_eltm_ff, c_eltm_fps;
    uint8_t  vobu_isrc[32];    // 0x49

    // NSML_AGLI (non-seamless angle)
    uint32_t nsml_agl_c1_dsta; // 0x69
    uint32_t nsml_agl_c9_dsta; // 0x89

    // HLI_GI
    uint16_t hli_ss;           // 0x8D
    uint32_t hli_s_ptm;        // 0x8F
    uint32_t hli_e_ptm;        // 0x93
    uint32_t btn_sl_e_ptm;     // 0x97
    uint16_t btn_md;           // 0x9B
    uint8_t  btn_md_btngr_ns;  // number of button groups (bits 6-4 of byte 0)
    uint8_t  btn_md_btngr1_ty; // button group 1 type (bits 2-0 of byte 0: PS/LB/Normal)
    uint8_t  btn_md_btngr2_ty; // button group 2 type (bits 6-4 of byte 1)
    uint8_t  btn_md_btngr3_ty; // button group 3 type (bits 2-0 of byte 1)
    uint8_t  btn_sn;           // 0x9D
    uint8_t  btn_ns;           // 0x9E
    uint8_t  nsl_btn_ns;       // 0x9F
    uint8_t  fosl_btnn;        // 0xA1
    uint8_t  foac_btnn;        // 0xA2

    // SL_COLI (3 schemes × 8 bytes)
    uint8_t sl_coli[3][8];     // 0xA3..0xBB

    // BTN_IT (up to 36 buttons × 18 bytes)
    struct Button {
        uint8_t  raw[18];
        uint8_t  btn_coln;     // 2 bits
        uint16_t start_x;      // 10 bits
        uint16_t end_x;        // 10 bits
        bool     auto_action;
        uint16_t start_y;      // 10 bits
        uint16_t end_y;        // 10 bits
        uint8_t  adj_up, adj_down, adj_left, adj_right; // 6 bits each
        uint8_t  command[8];
    };
    std::vector<Button> buttons;
};

// ============================================================================
// DSI (Data Search Information)
// DSI data starts at 0x407 (after the Private Stream 2 PES header).
// ============================================================================

struct VOB_DSI {
    // DSI_GI
    uint32_t nv_pck_scr;       // 0x407
    uint32_t nv_pck_lbn;       // 0x40B
    uint32_t vobu_ea;          // 0x40F
    uint32_t vobu_1stref_ea;   // 0x413
    uint32_t vobu_2ndref_ea;   // 0x417
    uint32_t vobu_3rdref_ea;   // 0x41B
    uint16_t vobu_vob_idn;     // 0x41F
    uint8_t  reserved1;        // 0x421
    uint8_t  vobu_c_idn;       // 0x422
    uint32_t c_eltm_raw;       // 0x423
    uint8_t  c_eltm_hh, c_eltm_mm, c_eltm_ss, c_eltm_ff, c_eltm_fps;

    // SML_PBI
    uint16_t ilvu;             // 0x427
    uint32_t ilvu_ea;          // 0x429
    uint32_t nxt_ilvu_sa;      // 0x42D
    uint16_t nxt_ilvu_sz;      // 0x431
    uint32_t vob_v_s_ptm;      // 0x433
    uint32_t vob_v_e_ptm;      // 0x437
    // audio gap stop PTMs (8 streams × 2) and gap lengths (8 × 2) — not decoded yet

    // SML_AGLI (seamless angle) — 9 angles
    // VOBU_SRI — pointers
    // SYNCI — audio/subpicture sync
    uint16_t a_synca[8];       // 0x599: relative pointer to first audio packet
    uint32_t sp_synca[32];     // 0x5A9: relative pointer to VOBU with subpicture
};

class VOB_Parser;
class VOB_Parser {
public:
    VOB_Parser(DVD_Drive& drive);

    // Parse one VOB file (by file name, e.g. "VTS_01_1.VOB").
    // Fills out_stats. Returns false on fatal error (file not found, read failure).
    bool parse_vob(const std::string& vob_name, VOB_Stats& out_stats);

    // Parse only [first_sector, last_sector) (relative to the VOB file) and
    // append the found packs to out_stats (does not clear it). Used to scan
    // large title VOBs incrementally instead of blocking on the whole file.
    bool parse_vob_range(const std::string& vob_name, uint32_t first_sector,
                         uint32_t last_sector, VOB_Stats& out_stats,
                         bool keep_spu_state = false);

    // Parse PCI and DSI at given LBA (NAV pack). Returns true if both parsed.
    bool parse_nav_pack_at(uint32_t lba, VOB_PCI& out_pci, VOB_DSI& out_dsi);

    // Extract SPU from a subpicture PES packet at given LBA.
    // If the SPU spans multiple sectors (SPDSZ > payload_in_this_pack), the extra
    // sectors are read from the same VOB (LBA+1, LBA+2, ...).
    bool extract_subpicture_spu(uint32_t lba, std::vector<uint8_t>& out_spu_payload);

private:
    DVD_Drive& drive;

    // Number of SPU payload bytes still expected per subpicture substream.
    // Index 0..31 corresponds to substreams 0x20..0x3F. This lets us tell a
    // real SPU start (SPDSZ present) from a continuation PES packet.
    uint32_t spu_remaining_[32] = {};

    // Inspect a single 2048-byte sector/pack and update stats.
    // Returns false only on unrecoverable parse error.
    bool classify_pack(uint32_t lba, const uint8_t sector[2048], VOB_Stats& stats);

    // Scan [first_sector, last_sector) using direct block reads from the VOB
    // file (with a per-sector fallback through the drive abstraction).
    bool scan_range(const std::string& vob_name, uint32_t first_sector,
                    uint32_t last_sector, uint32_t start_lba, VOB_Stats& stats);
};
