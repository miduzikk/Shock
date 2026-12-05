#pragma once
#include "drive.h"
#include <string>
#include <vector>
#include <cstdint>

struct DVD_Video_Attributes {
    uint8_t coding_mode;      // 0 = MPEG-1, 1 = MPEG-2
    uint8_t video_standard;   // 0 = NTSC, 1 = PAL
    uint8_t aspect_ratio;     // 0 = 4:3, 3 = 16:9
    bool pan_scan_disallowed;
    bool letterbox_disallowed;

    uint16_t width;
    uint16_t height;

    bool is_letterboxed;
    bool is_film;             // only for PAL
};

struct DVD_Audio_Attributes {
    uint8_t coding_mode;      // 0 = AC3, 2 = MPEG-1, 3 = MPEG-2ext, 4 = LPCM, 6 = DTS
    uint8_t quantization;     // 0 = 16bit, 1 = 20bit, 2 = 24bit, 3 = DRC
    uint8_t sample_rate;      // 0 = 48kHz, 1 = 96kHz
    uint8_t channels;
};

struct VMG_Header {
    char signature[13];                 // Offset 0000; Size 12 + \0
    uint32_t last_sector_vmg_set;       // Offset 000C; Size 4 (last sector of BUP)
    uint32_t last_sector_ifo;           // Offset 001C; Size 4
    uint16_t dvd_version;               // Offset 0020; Size 2
    uint32_t vmg_category;              // Offset 0022; Size 4
    uint16_t num_volumes;               // Offset 0026; Size 2
    uint16_t volume_num;                // Offset 0028; Size 2
    uint8_t side_id;                    // Offset 002A; Size 1
    uint16_t num_title_sets;            // Offset 003E; Size 2
    char provider_id[33];               // Offset 0040; Size 32 + \0 (disc name)
    uint64_t vmg_pos;                   // Offset 0060; Size 8
    uint32_t end_byte_vmgi_mat;         // Offset 0080; Size 4
    uint32_t start_addr_fp_pgc;         // Offset 0084; Size 4

    uint32_t vmbm_vobs_start;           // Offset 00C0; Size 4
    uint32_t tt_srpt_start;             // Offset 00C4; Size 4
    uint32_t vmgm_pgci_ut_start;        // Offset 00C8; Size 4
    uint32_t vmg_ptl_mait_start;        // Offset 00CC; Size 4
    uint32_t vmg_vts_atrt_start;        // Offset 00D0; Size 4
    uint32_t vmg_txtdt_mg_start;        // Offset 00D4; Size 4
    uint32_t vmgm_c_adt_start;          // Offset 00D8; Size 4
    uint32_t vmgm_vobu_admap_start;     // Offset 00DC; Size 4

    uint16_t vmgm_vobs_video_attr;      // Offset 0100; Size 2
    DVD_Video_Attributes video_details;

    uint16_t vmgm_vobs_audio_count;     // Offset 0102; Size 2
    DVD_Audio_Attributes audio_details; // Offset 0104; Size 8

    uint16_t vmgm_vobs_subp_count;      // Offset 0154; Size 2
    uint8_t vmgm_vobs_subp_attr[6];     // Offset 0156; Size 6
};

// VTS IFO (VTSI_MAT) — from docs/dvd_spec_notes.md
struct VTS_Header {
    char signature[13];                 // 0x0000
    uint32_t last_sector_title_set;     // 0x000C (last sector of BUP)
    uint32_t last_sector_ifo;           // 0x001C
    uint16_t dvd_version;               // 0x0020
    uint32_t vts_category;              // 0x0022 (0=unspecified, 1=Karaoke)
    uint32_t end_byte_vts_mat;          // 0x0080

    // table sector pointers (relative to VTS IFO)
    uint32_t vtsm_vobs_start;           // 0x00C0 (start sector of Menu Vob)
    uint32_t vtstt_vobs_start;          // 0x00C4 (start sector of Title Vob)
    uint32_t vts_ptt_srpt_start;        // 0x00C8
    uint32_t vts_pgci_start;            // 0x00CC
    uint32_t vtsm_pgci_ut_start;        // 0x00D0
    uint32_t vts_tmapti_start;          // 0x00D4
    uint32_t vtsm_c_adt_start;          // 0x00D8
    uint32_t vtsm_vobu_admap_start;     // 0x00DC
    uint32_t vts_c_adt_start;           // 0x00E0
    uint32_t vts_vobu_admap_start;      // 0x00E4

    // Menu video/audio/subpicture
    uint16_t vtsm_vobs_video_attr;      // 0x0100
    DVD_Video_Attributes menu_video_details;

    uint16_t vtsm_vobs_audio_count;     // 0x0102
    DVD_Audio_Attributes menu_audio_details; // 0x0104 (8 bytes, only first 2 meaningful here)

    uint16_t vtsm_vobs_subp_count;      // 0x0154
    uint8_t  vtsm_vobs_subp_attr[6];    // 0x0156

    // Title video/audio/subpicture
    uint16_t vts_vobs_video_attr;       // 0x0200
    DVD_Video_Attributes title_video_details;

    uint16_t vts_vobs_audio_count;      // 0x0202
    DVD_Audio_Attributes title_audio_details[8]; // 0x0204 (8*8)

    uint16_t vts_vobs_subp_count;       // 0x0254
    uint8_t  vts_vobs_subp_attr[32][6]; // 0x0256 (32*6)
};

// ============================================================================
// Common tables (from docs/dvd_spec_notes.md, source: miduzik)
// Byte order: BE everywhere. Offsets are relative to the table start unless noted.
// ============================================================================


// ============================================================================
// User Operation Flags (Uops) — from docs/dvd_spec_notes.md, source: miduzik
// A set bit INHIBITS the associated control.
// ============================================================================

struct Uops {
    // 0..24; index = Uop number; true = inhibited (forbidden)
    bool inhibited[25];
};

void decode_uops(uint32_t raw, Uops& out);
const char* uop_name(int uop_number);

struct TT_SRP {
    uint8_t  title_type;
    uint8_t  num_angles;
    uint16_t num_chapters;
    uint16_t parental_mask;
    uint8_t  vts_number;
    uint8_t  vts_ttn;
    uint32_t vts_start_sector;

    bool    is_one_sequential_pgc;
    uint8_t jlc_presence;
    bool    uop_ptt_play_or_search;
    bool    uop_time_play_or_search;

    // title-level Uops (only bits 0 and 1 are defined at TT_SRPT level)
    Uops title_uops;
};

struct TT_SRPT {
    uint16_t number_of_titles;
    uint32_t end_address;
    std::vector<TT_SRP> entries;
};

struct C_ADT_Entry {
    uint16_t vob_idn;
    uint8_t  cell_idn;
    uint8_t  reserved;
    uint32_t start_sector_in_vob;
    uint32_t end_sector_in_vob;
};

struct C_ADT {
    uint16_t number_of_vobs;
    uint32_t end_address;
    std::vector<C_ADT_Entry> entries;
};

struct VOBU_ADMAP {
    uint32_t end_address;
    std::vector<uint32_t> vobu_offsets;
};

struct PGCI_LU_PGC_Entry {
    uint32_t pgc_category;
    uint32_t pgc_offset;

    bool     is_entry_pgc;
    uint8_t  menu_type;
    uint8_t  title_number;
    uint16_t parental_mask;
};

struct PGCI_LU {
    uint16_t number_of_pgcs;
    uint32_t end_address;
    uint32_t lu_offset;
    uint16_t lang_code;
    uint8_t  lang_ext;
    uint8_t  menu_existence;
    std::vector<PGCI_LU_PGC_Entry> pgcs;
};

struct PGCI_UT {
    uint16_t number_of_language_units;
    uint32_t end_address;
    std::vector<PGCI_LU> lus;
};

struct PTL_MAIT_Entry {
    uint16_t country_code;
    uint32_t ptl_mait_offset;
    std::vector<std::vector<uint16_t>> masks_by_level; // [level 0..7][vts 0..Nts]
};

struct VMG_PTL_MAIT {
    uint16_t number_of_countries;
    uint16_t number_of_title_sets;
    uint32_t end_address;
    std::vector<PTL_MAIT_Entry> entries;
};

struct VTS_ATRT {
    uint32_t end_address;
    uint32_t vts_cat;
    std::vector<uint8_t> attributes;
};

struct VMG_VTS_ATRT {
    uint16_t number_of_title_sets;
    uint32_t end_address;
    std::vector<uint32_t> vts_atrt_offsets;
    std::vector<VTS_ATRT>  title_sets;
};

struct VTS_PTT_Entry {
    uint16_t pgcn;
    uint16_t pgn;
};

struct VTS_PTT_Title {
    std::vector<VTS_PTT_Entry> entries;
};

struct VTS_PTT_SRPT {
    uint16_t number_of_titles;
    uint32_t end_address;
    std::vector<uint32_t> ptt_offsets;
    std::vector<VTS_PTT_Title> titles;
};

struct VTS_PGCI_Entry {
    uint32_t pgc_category;
    uint32_t pgc_offset;

    bool     is_entry_pgc;
    uint8_t  title_number;
    uint16_t parental_mask;
};

struct VTS_PGCI {
    uint16_t number_of_pgcs;
    uint32_t end_address;
    std::vector<VTS_PGCI_Entry> entries;
};

struct VTS_TMAP {
    uint8_t  time_unit_seconds;
    uint16_t number_of_entries;
    std::vector<uint32_t> raw_entries;
};

struct VTS_TMAPTI {
    uint16_t number_of_pgcs;
    uint32_t end_address;
    std::vector<uint32_t> tmap_offsets;
    std::vector<VTS_TMAP>  maps;
};


// ============================================================================
// PGC (Program Chain) — from docs/dvd_spec_notes.md, source: miduzik
// ============================================================================

struct PGC_Command {
    uint8_t raw[8];                // raw 8 bytes; semantics parsed later when spec arrives
};

struct Command_Table {
    uint16_t number_of_pre_commands;
    uint16_t number_of_post_commands;
    uint16_t number_of_cell_commands;
    uint16_t end_address;          // relative to command table start
    std::vector<PGC_Command> pre_commands;
    std::vector<PGC_Command> post_commands;
    std::vector<PGC_Command> cell_commands;
};

struct Program_Map_Entry {
    uint8_t entry_cell_number;     // program -> cell (1-based)
};

struct Cell_Playback_Info {
    uint32_t cell_category;
    // decoded category
    uint8_t  cell_type;            // b0,7-6
    uint8_t  block_type;           // b0,5-4
    bool     seamless_multiplex;   // b0,3
    bool     interleaved;          // b0,2
    bool     scr_discontinuity;    // b0,1
    bool     seamless_angle_linked;// b0,0
    bool     vobu_still_mode;      // b1,6
    bool     restricted;           // b1,5
    uint8_t  application_cell_type;// b1,4-0 (karaoke meanings)
    uint8_t  cell_still_time;      // b2
    uint8_t  cell_command_number;  // b3

    uint32_t cell_playback_time;   // BCD hh:mm:ss:ff (raw)
    uint8_t  cell_playback_hh;
    uint8_t  cell_playback_mm;
    uint8_t  cell_playback_ss;
    uint8_t  cell_playback_ff;
    uint8_t  cell_playback_fps;    // 30 or 25 (from bits 7-6 of last byte)

    uint32_t first_vobu_start_sector;
    uint32_t first_ilvu_end_sector;
    uint32_t last_vobu_start_sector;
    uint32_t last_vobu_end_sector;
};

struct Cell_Position_Info {
    uint16_t vob_id;
    uint8_t  reserved;
    uint8_t  cell_id;
};

struct PGC {
    // header
    uint8_t  number_of_programs;      // 0x0002
    uint8_t  number_of_cells;         // 0x0003
    uint32_t playback_time_raw;       // 0x0004
    uint8_t  playback_hh, playback_mm, playback_ss, playback_ff;
    uint8_t  playback_fps;            // 30 or 25
    uint32_t prohibited_user_ops;     // 0x0008
    Uops     pgc_uops;                // decoded from prohibited_user_ops

    uint8_t  audio_stream_control[8][2];   // 0x000C, 8 entries * 2 bytes
    uint8_t  subpicture_stream_control[32][4]; // 0x001C, 32 entries * 4 bytes

    uint16_t next_pgcn;               // 0x009C
    uint16_t prev_pgcn;               // 0x009E
    uint16_t goup_pgcn;               // 0x00A0
    uint8_t  pg_playback_mode;        // 0x00A2
    uint8_t  pgc_still_time;          // 0x00A3
    uint8_t  clut[16][4];             // 0x00A4, CLUT (0, Y, Cr, Cb)

    uint16_t offset_to_commands;      // 0x00E4
    uint16_t offset_to_program_map;   // 0x00E6
    uint16_t offset_to_cell_playback; // 0x00E8
    uint16_t offset_to_cell_position; // 0x00EA

    // bodies
    Command_Table command_table;
    std::vector<Program_Map_Entry> program_map;
    std::vector<Cell_Playback_Info> cells_playback;
    std::vector<Cell_Position_Info> cells_position;

    // convenience: total playback time as string "hh:mm:ss:ff @ NN fps"
    std::string playback_time_str() const;
};

// Helper: decode BCD time from 4 raw bytes (used by PGC header and cell playback)
void decode_bcd_time(uint32_t raw, uint8_t& hh, uint8_t& mm, uint8_t& ss, uint8_t& ff, uint8_t& fps);

class DVD_Parser {
private:
    DVD_Drive& drive;
    std::vector<std::string>* ui_logs;

    uint32_t vmgi_base_lba = 0;
    uint32_t vts_base_lba  = 0;

    void log(const std::string& msg);
    uint32_t read_u32_be(const uint8_t* buf);
    uint16_t read_u16_be(const uint8_t* buf);
    uint64_t read_u64_be(const uint8_t* buf);

    bool read_table_bytes(uint32_t base_lba, uint32_t byte_offset, uint32_t len, std::vector<uint8_t>& out);

    // shared helper: decode 2-byte video attribute block
    void decode_video_attr(uint16_t raw, DVD_Video_Attributes& out);

public:
    DVD_Parser(DVD_Drive& attached_drive);
    void connect_informer(std::vector<std::string>& logs);

    // VMG
    bool parse_vmg_manager(VMG_Header& out_vmg);

    // VTS
    bool parse_vts_manager(const std::string& vts_ifo_name, VTS_Header& out_vts);

    // VMG tables
    bool parse_tt_srpt(uint32_t tt_srpt_relative_lba, TT_SRPT& out);
    bool parse_c_adt(uint32_t base_lba, uint32_t c_adt_relative_lba, C_ADT& out);
    bool parse_vobu_admap(uint32_t base_lba, uint32_t admap_relative_lba, VOBU_ADMAP& out);
    bool parse_vmgm_pgci_ut(uint32_t pgci_ut_relative_lba, PGCI_UT& out);
    bool parse_vmg_ptl_mait(uint32_t ptl_mait_relative_lba, VMG_PTL_MAIT& out);
    bool parse_vmg_vts_atrt(uint32_t atrt_relative_lba, VMG_VTS_ATRT& out);

    // VTS tables
    bool parse_vts_ptt_srpt(uint32_t ptt_srpt_relative_lba, VTS_PTT_SRPT& out);
    bool parse_vts_pgci(uint32_t vts_pgci_relative_lba, VTS_PGCI& out);
    bool parse_vtsm_pgci_ut(uint32_t vtsm_pgci_ut_relative_lba, PGCI_UT& out);
    bool parse_vts_tmapti(uint32_t tmapti_relative_lba, VTS_TMAPTI& out);

    // PGC body (Program Chain)
    bool parse_pgc_body(uint32_t base_lba, uint32_t pgc_byte_offset, PGC& out);
};
