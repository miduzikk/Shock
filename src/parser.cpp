#include "parser.h"
#include <cstring>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <algorithm>

DVD_Parser::DVD_Parser(DVD_Drive& attached_drive) : drive(attached_drive), ui_logs(nullptr) {}

void DVD_Parser::connect_informer(std::vector<std::string>& logs) {
    ui_logs = &logs;
}

void DVD_Parser::log(const std::string& msg) {
    if (ui_logs) ui_logs->push_back("[PARSER] " + msg);
}

uint32_t DVD_Parser::read_u32_be(const uint8_t* buf) {
    return ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) | ((uint32_t)buf[2] << 8) | buf[3];
}

uint16_t DVD_Parser::read_u16_be(const uint8_t* buf) {
    return ((uint16_t)buf[0] << 8) | buf[1];
}

uint64_t DVD_Parser::read_u64_be(const uint8_t* buf) {
    return ((uint64_t)read_u32_be(buf) << 32) | read_u32_be(buf + 4);
}

// Read `len` bytes starting at byte offset `byte_offset` relative to table start `base_lba`.
// Tables are a continuous byte stream: offsets in the spec are BYTE offsets from the
// start of the table, not LBA deltas. So we must read the sector that contains the
// first byte, then take `byte_offset % 2048` from it, and continue across sectors.
bool DVD_Parser::read_table_bytes(uint32_t base_lba, uint32_t byte_offset, uint32_t len, std::vector<uint8_t>& out) {
    out.assign(len, 0);
    if (len == 0) return true;

    // Global sanity: no IFO table should ever need more than 64 MB.
    // A larger len means we are almost certainly reading garbage (e.g. end_address = 0xFFFFFFFF).
    if (len > 64u * 1024u * 1024u) {
        log("ERROR: read_table_bytes: requested len too large (" + std::to_string(len) +
            " bytes), base_lba=" + std::to_string(base_lba) +
            " byte_offset=" + std::to_string(byte_offset) + " — refusing");
        return false;
    }

    uint32_t abs_lba = base_lba + (byte_offset / 2048);
    uint32_t intra   = byte_offset % 2048;

    if (abs_lba >= drive.get_total_sectors()) {
        log("ERROR: read_table_bytes: abs_lba " + std::to_string(abs_lba) +
            " beyond media end (" + std::to_string(drive.get_total_sectors()) +
            "), base_lba=" + std::to_string(base_lba) +
            " byte_offset=" + std::to_string(byte_offset));
        return false;
    }

    uint32_t remaining = len;
    uint32_t out_off = 0;
    uint32_t lba = abs_lba;
    uint8_t sector[2048];

    while (remaining > 0) {
        if (!drive.read_sector(lba, sector)) {
            log("ERROR: read_table_bytes failed at LBA " + std::to_string(lba));
            return false;
        }
        uint32_t avail = 2048 - intra;
        uint32_t chunk = std::min<uint32_t>(remaining, avail);
        std::memcpy(out.data() + out_off, sector + intra, chunk);
        out_off += chunk;
        remaining -= chunk;
        intra = 0;
        lba++;
    }
    return true;
}

void DVD_Parser::decode_video_attr(uint16_t raw, DVD_Video_Attributes& out) {
    uint8_t b0 = (raw >> 8) & 0xFF;
    uint8_t b1 = raw & 0xFF;

    out.coding_mode       = (b0 >> 6) & 0x03;
    out.video_standard    = (b0 >> 4) & 0x03;
    out.aspect_ratio      = (b0 >> 2) & 0x03;
    out.pan_scan_disallowed  = (b0 >> 1) & 0x01;
    out.letterbox_disallowed = b0 & 0x01;

    out.is_letterboxed = (b1 >> 2) & 0x01;
    out.is_film        = b1 & 0x01;
    uint8_t res_code   = (b1 >> 3) & 0x07;

    bool is_pal = (out.video_standard == 1);
    switch (res_code) {
        case 0: out.width = 720; out.height = is_pal ? 576 : 480; break;
        case 1: out.width = 704; out.height = is_pal ? 576 : 480; break;
        case 2: out.width = 352; out.height = is_pal ? 576 : 480; break;
        case 3: out.width = 352; out.height = is_pal ? 288 : 240; break;
        default: out.width = 720; out.height = is_pal ? 576 : 480; break;
    }
}

// ============================================================================
// VMG manager (VIDEO_TS.IFO)
// ============================================================================

bool DVD_Parser::parse_vmg_manager(VMG_Header& out_vmg) {
    if (!drive.is_inserted()) {
        log("ERROR: Virtual drive is empty!");
        return false;
    }

    uint32_t vmg_lba = drive.get_file_start_lba("VIDEO_TS.IFO");
    if (vmg_lba == 0xFFFFFFFF) {
        vmg_lba = drive.get_file_start_lba("VIDEO_TS.BUP");
        if (vmg_lba == 0xFFFFFFFF) {
            log("FATAL ERROR: VMG table entry point not found!");
            return false;
        }
    }

    log("Parsing VMGI_MAT at absolute LBA: " + std::to_string(vmg_lba));

    uint8_t sector_buffer[2048];
    if (!drive.read_sector(vmg_lba, sector_buffer)) {
        log("FATAL ERROR: Failed to read VMG sector!");
        return false;
    }

    std::memcpy(out_vmg.signature, sector_buffer, 12);
    out_vmg.signature[12] = '\0';
    std::string sig_str(out_vmg.signature);

    if (sig_str != "DVDVIDEO-VMG") {
        log("FATAL: Mismatch signature '" + sig_str + "'");
        return false;
    }

    vmgi_base_lba = vmg_lba;

    out_vmg.last_sector_vmg_set = read_u32_be(&sector_buffer[0x000C]);
    out_vmg.last_sector_ifo     = read_u32_be(&sector_buffer[0x001C]);
    out_vmg.dvd_version         = read_u16_be(&sector_buffer[0x0020]);
    out_vmg.vmg_category        = read_u32_be(&sector_buffer[0x0022]);
    out_vmg.num_volumes         = read_u16_be(&sector_buffer[0x0026]);
    out_vmg.volume_num          = read_u16_be(&sector_buffer[0x0028]);
    out_vmg.side_id             = sector_buffer[0x002A];
    out_vmg.num_title_sets      = read_u16_be(&sector_buffer[0x003E]);

    std::memcpy(out_vmg.provider_id, &sector_buffer[0x0040], 32);
    out_vmg.provider_id[32] = '\0';

    out_vmg.vmg_pos               = read_u64_be(&sector_buffer[0x0060]);
    out_vmg.end_byte_vmgi_mat     = read_u32_be(&sector_buffer[0x0080]);
    out_vmg.start_addr_fp_pgc     = read_u32_be(&sector_buffer[0x0084]);

    out_vmg.vmbm_vobs_start        = read_u32_be(&sector_buffer[0x00C0]);
    out_vmg.tt_srpt_start          = read_u32_be(&sector_buffer[0x00C4]);
    out_vmg.vmgm_pgci_ut_start     = read_u32_be(&sector_buffer[0x00C8]);
    out_vmg.vmg_ptl_mait_start     = read_u32_be(&sector_buffer[0x00CC]);
    out_vmg.vmg_vts_atrt_start     = read_u32_be(&sector_buffer[0x00D0]);
    out_vmg.vmg_txtdt_mg_start     = read_u32_be(&sector_buffer[0x00D4]);
    out_vmg.vmgm_c_adt_start       = read_u32_be(&sector_buffer[0x00D8]);
    out_vmg.vmgm_vobu_admap_start  = read_u32_be(&sector_buffer[0x00DC]);

    out_vmg.vmgm_vobs_video_attr   = read_u16_be(&sector_buffer[0x0100]);
    decode_video_attr(out_vmg.vmgm_vobs_video_attr, out_vmg.video_details);

    out_vmg.vmgm_vobs_audio_count  = read_u16_be(&sector_buffer[0x0102]);

    uint8_t ab0 = sector_buffer[0x0104];
    uint8_t ab1 = sector_buffer[0x0105];
    out_vmg.audio_details.coding_mode  = (ab0 >> 5) & 0x07;
    out_vmg.audio_details.quantization = (ab1 >> 6) & 0x03;
    out_vmg.audio_details.sample_rate  = (ab1 >> 4) & 0x03;
    out_vmg.audio_details.channels     = (ab1 & 0x07) + 1;

    out_vmg.vmgm_vobs_subp_count   = read_u16_be(&sector_buffer[0x0154]);
    std::memcpy(out_vmg.vmgm_vobs_subp_attr, &sector_buffer[0x0156], 6);

    std::string audio_codec = "Unknown";
    switch (out_vmg.audio_details.coding_mode) {
        case 0: audio_codec = "AC3 (Dolby Digital)"; break;
        case 2: audio_codec = "MPEG-1"; break;
        case 3: audio_codec = "MPEG-2 Extension"; break;
        case 4: audio_codec = "LPCM (Uncompressed)"; break;
        case 6: audio_codec = "DTS"; break;
    }
    std::string audio_bps = "Unknown";
    switch (out_vmg.audio_details.quantization) {
        case 0: audio_bps = "16-bit"; break;
        case 1: audio_bps = "20-bit"; break;
        case 2: audio_bps = "24-bit"; break;
        case 3: audio_bps = "DRC (Dynamic Range)"; break;
    }

    bool is_pal = (out_vmg.video_details.video_standard == 1);

    log("------------------------- VIDEO ATTR ----------------");
    log("Coding Mode      : " + std::string(out_vmg.video_details.coding_mode == 1 ? "MPEG-2" : "MPEG-1"));
    log("Video Standard   : " + std::string(is_pal ? "PAL" : "NTSC"));
    log("Aspect Ratio     : " + std::string(out_vmg.video_details.aspect_ratio == 3 ? "16:9" : "4:3"));
    log("Resolution       : " + std::to_string(out_vmg.video_details.width) + "x" + std::to_string(out_vmg.video_details.height));
    log("Letterbox flag   : " + std::string(out_vmg.video_details.is_letterboxed ? "YES" : "NO"));
    if (is_pal) {
        log("PAL Source Mode  : " + std::string(out_vmg.video_details.is_film ? "Film" : "Camera"));
    }

    log("------------------------- AUDIO ATTR -------------------------");
    log("Menu Audio Streams: " + std::to_string(out_vmg.vmgm_vobs_audio_count));
    if (out_vmg.vmgm_vobs_audio_count > 0) {
        log("Codec Type       : " + audio_codec);
        log("Sample Rate      : " + std::string(out_vmg.audio_details.sample_rate == 1 ? "96 kHz" : "48 kHz"));
        log("Bit Depth / Mode : " + audio_bps);
        log("Audio Channels   : " + std::to_string(out_vmg.audio_details.channels) + " ch");
    }

    uint8_t major = (out_vmg.dvd_version >> 4) & 0x0F;
    uint8_t minor = out_vmg.dvd_version & 0x0F;
    uint8_t region_mask = (out_vmg.vmg_category >> 16) & 0xFF;

    log("========================= VMGI_MAT ===================");
    log("Provider ID (Disc Name) : " + std::string(out_vmg.provider_id));
    log("DVD Spec Version        : " + std::to_string(major) + "." + std::to_string(minor));
    log("VMG Set Last Sector     : " + std::to_string(out_vmg.last_sector_vmg_set) + " (BUP Location)");
    log("IFO File Last Sector    : " + std::to_string(out_vmg.last_sector_ifo));

    std::stringstream reg_stream;
    reg_stream << "Prohibited Region Mask  : 0x" << std::hex << (int)region_mask << " (0x" << out_vmg.vmg_category << ")";
    log(reg_stream.str());

    log("Volume Configuration    : Vol " + std::to_string(out_vmg.volume_num) + " of " + std::to_string(out_vmg.num_volumes) + " (Side: " + std::to_string(out_vmg.side_id) + ")");
    log("Number of Title Sets    : " + std::to_string(out_vmg.num_title_sets));
    log("VMGI_MAT End Byte Addr  : " + std::to_string(out_vmg.end_byte_vmgi_mat));
    log("First Play PGC Addr     : " + std::to_string(out_vmg.start_addr_fp_pgc));
    log("------------------------- TABLES -------------------------");
    log("Menu VOBS Start LBA     : " + (out_vmg.vmbm_vobs_start ? std::to_string(vmg_lba + out_vmg.vmbm_vobs_start) : "NONE"));
    log("TT_SRPT (Titles) LBA    : " + (out_vmg.tt_srpt_start ? std::to_string(vmg_lba + out_vmg.tt_srpt_start) : "NONE"));
    log("VMGM_PGCI_UT (Menus) LBA: " + (out_vmg.vmgm_pgci_ut_start ? std::to_string(vmg_lba + out_vmg.vmgm_pgci_ut_start) : "NONE"));
    log("VMG_PTL_MAIT (Parent)LBA: " + (out_vmg.vmg_ptl_mait_start ? std::to_string(vmg_lba + out_vmg.vmg_ptl_mait_start) : "NONE"));
    log("VMG_VTS_ATRT (Attr) LBA : " + (out_vmg.vmg_vts_atrt_start ? std::to_string(vmg_lba + out_vmg.vmg_vts_atrt_start) : "NONE"));
    log("VMG_TXTDT_MG (Text) LBA : " + (out_vmg.vmg_txtdt_mg_start ? std::to_string(vmg_lba + out_vmg.vmg_txtdt_mg_start) : "NONE"));
    log("VMGM_C_ADT (Cell) LBA   : " + (out_vmg.vmgm_c_adt_start ? std::to_string(vmg_lba + out_vmg.vmgm_c_adt_start) : "NONE"));
    log("VMGM_VOBU_ADMAP LBA     : " + (out_vmg.vmgm_vobu_admap_start ? std::to_string(vmg_lba + out_vmg.vmgm_vobu_admap_start) : "NONE"));
    log("------------------------ STREAMS ------------------------");
    if (out_vmg.vmbm_vobs_start == 0) {
        log("Menu Video Attributes   : N/A (no VMG menu VOB)");
    } else {
        char hb[16];
        std::snprintf(hb, sizeof(hb), "0x%04X", (unsigned)out_vmg.vmgm_vobs_video_attr);
        log("Menu Video Attributes   : " + std::string(hb));
    }
    log("Menu Audio Stream Count : " + std::to_string(out_vmg.vmgm_vobs_audio_count));
    log("Menu Subpicture Count   : " + std::to_string(out_vmg.vmgm_vobs_subp_count));
    log("=============================================================");
    return true;
}

// ============================================================================
// VTS manager (VTS_xx_0.IFO)
// ============================================================================

bool DVD_Parser::parse_vts_manager(const std::string& vts_ifo_name, VTS_Header& out_vts) {
    if (!drive.is_inserted()) {
        log("ERROR: Virtual drive is empty!");
        return false;
    }

    uint32_t vts_lba = drive.get_file_start_lba(vts_ifo_name);
    if (vts_lba == 0xFFFFFFFF) {
        log("FATAL: " + vts_ifo_name + " not found in layout!");
        return false;
    }

    log("Parsing VTSI_MAT (" + vts_ifo_name + ") at absolute LBA: " + std::to_string(vts_lba));

    uint8_t sector_buffer[2048];
    if (!drive.read_sector(vts_lba, sector_buffer)) {
        log("FATAL: Failed to read " + vts_ifo_name + " sector!");
        return false;
    }

    std::memcpy(out_vts.signature, sector_buffer, 12);
    out_vts.signature[12] = '\0';
    std::string sig_str(out_vts.signature);
    if (sig_str != "DVDVIDEO-VTS") {
        log("FATAL: " + vts_ifo_name + " signature mismatch '" + sig_str + "'");
        return false;
    }

    vts_base_lba = vts_lba;

    out_vts.last_sector_title_set = read_u32_be(&sector_buffer[0x000C]);
    out_vts.last_sector_ifo       = read_u32_be(&sector_buffer[0x001C]);
    out_vts.dvd_version           = read_u16_be(&sector_buffer[0x0020]);
    out_vts.vts_category          = read_u32_be(&sector_buffer[0x0022]);
    out_vts.end_byte_vts_mat      = read_u32_be(&sector_buffer[0x0080]);

    out_vts.vtsm_vobs_start       = read_u32_be(&sector_buffer[0x00C0]);
    out_vts.vtstt_vobs_start      = read_u32_be(&sector_buffer[0x00C4]);
    out_vts.vts_ptt_srpt_start    = read_u32_be(&sector_buffer[0x00C8]);
    out_vts.vts_pgci_start        = read_u32_be(&sector_buffer[0x00CC]);
    out_vts.vtsm_pgci_ut_start    = read_u32_be(&sector_buffer[0x00D0]);
    out_vts.vts_tmapti_start      = read_u32_be(&sector_buffer[0x00D4]);
    out_vts.vtsm_c_adt_start      = read_u32_be(&sector_buffer[0x00D8]);
    out_vts.vtsm_vobu_admap_start = read_u32_be(&sector_buffer[0x00DC]);
    out_vts.vts_c_adt_start       = read_u32_be(&sector_buffer[0x00E0]);
    out_vts.vts_vobu_admap_start  = read_u32_be(&sector_buffer[0x00E4]);

    out_vts.vtsm_vobs_video_attr = read_u16_be(&sector_buffer[0x0100]);
    decode_video_attr(out_vts.vtsm_vobs_video_attr, out_vts.menu_video_details);

    out_vts.vtsm_vobs_audio_count = read_u16_be(&sector_buffer[0x0102]);
    {
        uint8_t ab0 = sector_buffer[0x0104];
        uint8_t ab1 = sector_buffer[0x0105];
        out_vts.menu_audio_details.coding_mode  = (ab0 >> 5) & 0x07;
        out_vts.menu_audio_details.quantization = (ab1 >> 6) & 0x03;
        out_vts.menu_audio_details.sample_rate  = (ab1 >> 4) & 0x03;
        out_vts.menu_audio_details.channels     = (ab1 & 0x07) + 1;
    }

    out_vts.vtsm_vobs_subp_count = read_u16_be(&sector_buffer[0x0154]);
    std::memcpy(out_vts.vtsm_vobs_subp_attr, &sector_buffer[0x0156], 6);

    out_vts.vts_vobs_video_attr = read_u16_be(&sector_buffer[0x0200]);
    decode_video_attr(out_vts.vts_vobs_video_attr, out_vts.title_video_details);

    out_vts.vts_vobs_audio_count = read_u16_be(&sector_buffer[0x0202]);
    for (int i = 0; i < 8; i++) {
        const uint8_t* p = &sector_buffer[0x0204 + i * 8];
        uint8_t ab0 = p[0];
        uint8_t ab1 = p[1];
        out_vts.title_audio_details[i].coding_mode  = (ab0 >> 5) & 0x07;
        out_vts.title_audio_details[i].quantization = (ab1 >> 6) & 0x03;
        out_vts.title_audio_details[i].sample_rate  = (ab1 >> 4) & 0x03;
        out_vts.title_audio_details[i].channels     = (ab1 & 0x07) + 1;
    }

    out_vts.vts_vobs_subp_count = read_u16_be(&sector_buffer[0x0254]);
    std::memcpy(out_vts.vts_vobs_subp_attr, &sector_buffer[0x0256], 32 * 6);

    log("========================= VTSI_MAT (" + vts_ifo_name + ") ===================");
    log("VTS Category            : " + std::to_string(out_vts.vts_category) +
    (out_vts.vts_category == 1 ? " (Karaoke)" : " (unspecified)"));
    log("VTS Set Last Sector     : " + std::to_string(out_vts.last_sector_title_set) + " (BUP Location)");
    log("IFO File Last Sector    : " + std::to_string(out_vts.last_sector_ifo));
    log("VTSI_MAT End Byte Addr  : " + std::to_string(out_vts.end_byte_vts_mat));
    log("Menu VOBS Start LBA     : " + (out_vts.vtsm_vobs_start ? std::to_string(vts_lba + out_vts.vtsm_vobs_start) : "NONE"));
    log("Title VOBS Start LBA    : " + (out_vts.vtstt_vobs_start ? std::to_string(vts_lba + out_vts.vtstt_vobs_start) : "NONE"));
    log("VTS_PTT_SRPT LBA        : " + (out_vts.vts_ptt_srpt_start ? std::to_string(vts_lba + out_vts.vts_ptt_srpt_start) : "NONE"));
    log("VTS_PGCI LBA            : " + (out_vts.vts_pgci_start ? std::to_string(vts_lba + out_vts.vts_pgci_start) : "NONE"));
    log("VTSM_PGCI_UT LBA        : " + (out_vts.vtsm_pgci_ut_start ? std::to_string(vts_lba + out_vts.vtsm_pgci_ut_start) : "NONE"));
    log("VTS_TMAPTI LBA          : " + (out_vts.vts_tmapti_start ? std::to_string(vts_lba + out_vts.vts_tmapti_start) : "NONE"));
    log("VTSM_C_ADT LBA          : " + (out_vts.vtsm_c_adt_start ? std::to_string(vts_lba + out_vts.vtsm_c_adt_start) : "NONE"));
    log("VTSM_VOBU_ADMAP LBA     : " + (out_vts.vtsm_vobu_admap_start ? std::to_string(vts_lba + out_vts.vtsm_vobu_admap_start) : "NONE"));
    log("VTS_C_ADT LBA           : " + (out_vts.vts_c_adt_start ? std::to_string(vts_lba + out_vts.vts_c_adt_start) : "NONE"));
    log("VTS_VOBU_ADMAP LBA      : " + (out_vts.vts_vobu_admap_start ? std::to_string(vts_lba + out_vts.vts_vobu_admap_start) : "NONE"));
    log("Menu Video              : " + std::string(out_vts.menu_video_details.coding_mode == 1 ? "MPEG-2" : "MPEG-1") +
    " " + std::to_string(out_vts.menu_video_details.width) + "x" + std::to_string(out_vts.menu_video_details.height));
    log("Menu Audio Streams      : " + std::to_string(out_vts.vtsm_vobs_audio_count));
    log("Menu Subpicture Streams : " + std::to_string(out_vts.vtsm_vobs_subp_count));
    log("Title Video             : " + std::string(out_vts.title_video_details.coding_mode == 1 ? "MPEG-2" : "MPEG-1") +
    " " + std::to_string(out_vts.title_video_details.width) + "x" + std::to_string(out_vts.title_video_details.height));
    log("Title Audio Streams     : " + std::to_string(out_vts.vts_vobs_audio_count));
    log("Title Subpicture Streams: " + std::to_string(out_vts.vts_vobs_subp_count));
    log("=============================================================");
    return true;
}

// ============================================================================
// VMG tables
// ============================================================================

bool DVD_Parser::parse_tt_srpt(uint32_t tt_srpt_relative_lba, TT_SRPT& out) {
    out = TT_SRPT{};
    uint32_t base = vmgi_base_lba + tt_srpt_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_titles = read_u16_be(&buf[0]);
    out.end_address = read_u32_be(&buf[4]);

    uint32_t entries_bytes = out.end_address + 1 - 8;
    if (entries_bytes % 12 != 0) {
        log("WARN: TT_SRPT end_address implies non-multiple-of-12 entries length");
    }
    uint32_t n = entries_bytes / 12;
    if (n != out.number_of_titles) {
        log("WARN: TT_SRPT number_of_titles (" + std::to_string(out.number_of_titles) +
        ") != entries derived from end_address (" + std::to_string(n) + ")");
    }
    if (n == 0) { log("TT_SRPT: 0 titles"); return true; }

    if (!read_table_bytes(base, 0, 8 + n * 12, buf)) return false;
    out.entries.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* p = &buf[8 + i * 12];
        TT_SRP& e = out.entries[i];
        e.title_type        = p[0];
        e.num_angles        = p[1];
        e.num_chapters      = read_u16_be(p + 2);
        e.parental_mask     = read_u16_be(p + 4);
        e.vts_number        = p[6];
        e.vts_ttn           = p[7];
        e.vts_start_sector  = read_u32_be(p + 8);

        e.is_one_sequential_pgc      = ((e.title_type >> 6) & 0x01) == 0;
        e.jlc_presence               = (e.title_type >> 2) & 0x0F;
        e.uop_ptt_play_or_search     = ((e.title_type >> 1) & 0x01) != 0;
        e.uop_time_play_or_search    = ((e.title_type >> 0) & 0x01) != 0;

        // title-level Uops: only bits 0 and 1 are defined here
        for (int u = 0; u < 25; u++) e.title_uops.inhibited[u] = false;
        e.title_uops.inhibited[0] = ((e.title_type >> 0) & 0x01) != 0;
        e.title_uops.inhibited[1] = ((e.title_type >> 1) & 0x01) != 0;
    }
    log("TT_SRPT: parsed " + std::to_string(n) + " titles");
    return true;
}

bool DVD_Parser::parse_c_adt(uint32_t base_lba, uint32_t c_adt_relative_lba, C_ADT& out) {
    out = C_ADT{};
    uint32_t base = base_lba + c_adt_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_vobs = read_u16_be(&buf[0]);
    out.end_address = read_u32_be(&buf[4]);

    if (out.end_address == 0) {
        log("C_ADT: end_address=0 (empty table)");
        return true;
    }
    uint32_t entries_bytes = out.end_address + 1 - 8;
    if (entries_bytes % 12 != 0) log("WARN: C_ADT end_address implies non-multiple-of-12");
    uint32_t n = entries_bytes / 12;
    if (n > 8192) {
        log("ERROR: C_ADT entries count too large (" + std::to_string(n) + ") — likely corrupted end_address=0x" +
            std::to_string(out.end_address) + ", skipping");
        return false;
    }
    if (n == 0) { log("C_ADT: 0 entries"); return true; }

    if (!read_table_bytes(base, 0, 8 + n * 12, buf)) return false;
    out.entries.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* p = &buf[8 + i * 12];
        out.entries[i].vob_idn              = read_u16_be(p + 0);
        out.entries[i].cell_idn             = p[2];
        out.entries[i].reserved             = p[3];
        out.entries[i].start_sector_in_vob  = read_u32_be(p + 4);
        out.entries[i].end_sector_in_vob    = read_u32_be(p + 8);
    }
    log("C_ADT: parsed " + std::to_string(n) + " cells");
    return true;
}

bool DVD_Parser::parse_vobu_admap(uint32_t base_lba, uint32_t admap_relative_lba, VOBU_ADMAP& out) {
    out = VOBU_ADMAP{};
    uint32_t base = base_lba + admap_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.end_address = read_u32_be(&buf[0]);
    uint32_t entries_bytes = out.end_address + 1 - 4;
    if (entries_bytes % 4 != 0) log("WARN: VOBU_ADMAP end_address implies non-multiple-of-4");
    uint32_t n = entries_bytes / 4;
    if (n > 1048576) {
        log("ERROR: VOBU_ADMAP entries count too large (" + std::to_string(n) + ") — likely corrupted end_address=0x" +
            std::to_string(out.end_address) + ", skipping");
        return false;
    }
    if (n == 0) { log("VOBU_ADMAP: 0 entries"); return true; }

    if (!read_table_bytes(base, 0, 4 + n * 4, buf)) return false;
    out.vobu_offsets.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        out.vobu_offsets[i] = read_u32_be(&buf[4 + i * 4]);
    }
    log("VOBU_ADMAP: parsed " + std::to_string(n) + " VOBU offsets");
    return true;
}

bool DVD_Parser::parse_vmgm_pgci_ut(uint32_t pgci_ut_relative_lba, PGCI_UT& out) {
    out = PGCI_UT{};
    uint32_t base = vmgi_base_lba + pgci_ut_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_language_units = read_u16_be(&buf[0]);
    out.end_address = read_u32_be(&buf[4]);

    uint32_t n = out.number_of_language_units;
    if (n > 256) {
        log("ERROR: VMGM_PGCI_UT language unit count too large (" + std::to_string(n) + ") — skipping");
        return false;
    }
    if (n == 0) { log("VMGM_PGCI_UT: 0 language units"); return true; }
    if (!read_table_bytes(base, 0, 8 + n * 8, buf)) return false;

    out.lus.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* p = &buf[8 + i * 8];
        PGCI_LU& lu = out.lus[i];
        lu.lang_code      = read_u16_be(p + 0);
        lu.lang_ext       = p[2];
        lu.menu_existence = p[3];
        lu.lu_offset      = read_u32_be(p + 4);

        std::vector<uint8_t> lubuf;
        if (!read_table_bytes(base, lu.lu_offset, 8, lubuf)) return false;
        lu.number_of_pgcs = read_u16_be(&lubuf[0]);
        lu.end_address    = read_u32_be(&lubuf[4]);

        uint32_t npgc = lu.number_of_pgcs;
        if (npgc > 4096) {
            log("ERROR: PGCI_UT LU " + std::to_string(i + 1) + " has too many PGCs (" + std::to_string(npgc) + ") — skipping LU");
            continue;
        }
        if (npgc == 0) continue;

        if (!read_table_bytes(base, lu.lu_offset, 8 + npgc * 8, lubuf)) return false;
        lu.pgcs.resize(npgc);
        for (uint32_t j = 0; j < npgc; j++) {
            const uint8_t* q = &lubuf[8 + j * 8];
            PGCI_LU_PGC_Entry& pe = lu.pgcs[j];
            pe.pgc_category = read_u32_be(q + 0);
            pe.pgc_offset   = read_u32_be(q + 4);
            pe.is_entry_pgc = ((pe.pgc_category >> 24) & 0x01) != 0;
            pe.menu_type    = (pe.pgc_category >> 24) & 0x0F;
            pe.title_number = 0;
            pe.parental_mask = (uint16_t)(((pe.pgc_category >> 8) & 0xFF) << 8 | (pe.pgc_category & 0xFF));
        }
    }
    log("VMGM_PGCI_UT: parsed " + std::to_string(n) + " language units");
    return true;
}

bool DVD_Parser::parse_vmg_ptl_mait(uint32_t ptl_mait_relative_lba, VMG_PTL_MAIT& out) {
    out = VMG_PTL_MAIT{};
    uint32_t base = vmgi_base_lba + ptl_mait_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_countries  = read_u16_be(&buf[0]);
    out.number_of_title_sets = read_u16_be(&buf[2]);
    out.end_address          = read_u32_be(&buf[4]);

    uint32_t n = out.number_of_countries;
    if (n > 256) {
        log("ERROR: VMG_PTL_MAIT country count too large (" + std::to_string(n) + ") — skipping");
        return false;
    }
    if (n == 0) { log("VMG_PTL_MAIT: 0 countries"); return true; }
    if (!read_table_bytes(base, 0, 8 + n * 8, buf)) return false;

    out.entries.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* p = &buf[8 + i * 8];
        PTL_MAIT_Entry& e = out.entries[i];
        e.country_code        = read_u16_be(p + 0);
        e.ptl_mait_offset     = read_u32_be(p + 4);

        uint32_t nts1 = out.number_of_title_sets + 1;
        uint32_t masks_bytes = 8 * nts1 * 2;
        std::vector<uint8_t> mbuf;
        if (!read_table_bytes(base, e.ptl_mait_offset, masks_bytes, mbuf)) return false;

        e.masks_by_level.assign(8, std::vector<uint16_t>(nts1, 0));
        for (uint32_t level = 0; level < 8; level++) {
            for (uint32_t vts = 0; vts < nts1; vts++) {
                uint32_t off = (level * nts1 + vts) * 2;
                e.masks_by_level[level][vts] = read_u16_be(&mbuf[off]);
            }
        }
    }
    log("VMG_PTL_MAIT: parsed " + std::to_string(n) + " countries, Nts=" +
    std::to_string(out.number_of_title_sets));
    return true;
}

bool DVD_Parser::parse_vmg_vts_atrt(uint32_t atrt_relative_lba, VMG_VTS_ATRT& out) {
    out = VMG_VTS_ATRT{};
    uint32_t base = vmgi_base_lba + atrt_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_title_sets = read_u16_be(&buf[0]);
    out.end_address = read_u32_be(&buf[4]);

    uint32_t n = out.number_of_title_sets;
    if (n > 256) {
        log("ERROR: VMG_VTS_ATRT title set count too large (" + std::to_string(n) + ") — skipping");
        return false;
    }
    if (n == 0) { log("VMG_VTS_ATRT: 0 title sets"); return true; }
    if (!read_table_bytes(base, 0, 8 + n * 4, buf)) return false;

    out.vts_atrt_offsets.resize(n);
    out.title_sets.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        out.vts_atrt_offsets[i] = read_u32_be(&buf[8 + i * 4]);
        uint32_t off = out.vts_atrt_offsets[i];

        std::vector<uint8_t> vbuf;
        if (!read_table_bytes(base, off, 8, vbuf)) return false;
        VTS_ATRT& v = out.title_sets[i];
        v.end_address = read_u32_be(&vbuf[0]);
        v.vts_cat     = read_u32_be(&vbuf[4]);

        uint32_t copy_len = v.end_address - 7;
        if (copy_len > 0) {
            std::vector<uint8_t> abuf;
            if (!read_table_bytes(base, off + 8, copy_len, abuf)) return false;
            v.attributes = std::move(abuf);
        }
    }
    log("VMG_VTS_ATRT: parsed " + std::to_string(n) + " title sets");
    return true;
}

// ============================================================================
// VTS tables
// ============================================================================

bool DVD_Parser::parse_vts_ptt_srpt(uint32_t ptt_srpt_relative_lba, VTS_PTT_SRPT& out) {
    out = VTS_PTT_SRPT{};
    uint32_t base = vts_base_lba + ptt_srpt_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_titles = read_u16_be(&buf[0]);
    out.end_address      = read_u32_be(&buf[4]);

    uint32_t n = out.number_of_titles;
    if (n > 4096) {
        log("ERROR: VTS_PTT_SRPT titles count too large (" + std::to_string(n) + ") — skipping");
        return false;
    }
    if (n == 0) { log("VTS_PTT_SRPT: 0 titles"); return true; }
    if (!read_table_bytes(base, 0, 8 + n * 4, buf)) return false;

    out.ptt_offsets.resize(n);
    out.titles.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        out.ptt_offsets[i] = read_u32_be(&buf[8 + i * 4]);
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t start = out.ptt_offsets[i];
        uint32_t stop  = (i + 1 < n) ? out.ptt_offsets[i + 1] : (out.end_address + 1);
        if (stop <= start) {
            log("WARN: VTS_PTT_SRPT title " + std::to_string(i + 1) + " has empty range");
            continue;
        }
        uint32_t bytes = stop - start;
        if (bytes % 4 != 0) log("WARN: VTS_PTT_SRPT title " + std::to_string(i + 1) + " range not multiple of 4");
        uint32_t count = bytes / 4;
        std::vector<uint8_t> tbuf;
        if (!read_table_bytes(base, start, count * 4, tbuf)) return false;

        out.titles[i].entries.resize(count);
        for (uint32_t k = 0; k < count; k++) {
            out.titles[i].entries[k].pgcn = read_u16_be(&tbuf[k * 4 + 0]);
            out.titles[i].entries[k].pgn  = read_u16_be(&tbuf[k * 4 + 2]);
        }
    }
    log("VTS_PTT_SRPT: parsed " + std::to_string(n) + " titles");
    return true;
}

bool DVD_Parser::parse_vts_pgci(uint32_t vts_pgci_relative_lba, VTS_PGCI& out) {
    out = VTS_PGCI{};
    uint32_t base = vts_base_lba + vts_pgci_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_pgcs = read_u16_be(&buf[0]);
    out.end_address    = read_u32_be(&buf[4]);

    uint32_t n = out.number_of_pgcs;
    if (n > 4096) {
        log("ERROR: VTS_PGCI PGC count too large (" + std::to_string(n) + ") — skipping");
        return false;
    }
    if (n == 0) { log("VTS_PGCI: 0 PGCs"); return true; }
    if (!read_table_bytes(base, 0, 8 + n * 8, buf)) return false;

    out.entries.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* p = &buf[8 + i * 8];
        VTS_PGCI_Entry& e = out.entries[i];
        e.pgc_category  = read_u32_be(p + 0);
        e.pgc_offset    = read_u32_be(p + 4);
        e.is_entry_pgc  = ((e.pgc_category >> 24) & 0x01) != 0;
        e.title_number  = (e.pgc_category >> 24) & 0x7F;
        e.parental_mask = (uint16_t)(((e.pgc_category >> 8) & 0xFF) << 8 | (e.pgc_category & 0xFF));
    }
    log("VTS_PGCI: parsed " + std::to_string(n) + " PGC entries");
    return true;
}

bool DVD_Parser::parse_vtsm_pgci_ut(uint32_t vtsm_pgci_ut_relative_lba, PGCI_UT& out) {
    out = PGCI_UT{};
    uint32_t base = vts_base_lba + vtsm_pgci_ut_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_language_units = read_u16_be(&buf[0]);
    out.end_address              = read_u32_be(&buf[4]);

    uint32_t n = out.number_of_language_units;
    if (n > 256) {
        log("ERROR: VTSM_PGCI_UT language unit count too large (" + std::to_string(n) + ") — skipping");
        return false;
    }
    if (n == 0) { log("VTSM_PGCI_UT: 0 language units"); return true; }
    if (!read_table_bytes(base, 0, 8 + n * 8, buf)) return false;

    out.lus.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* p = &buf[8 + i * 8];
        PGCI_LU& lu = out.lus[i];
        lu.lang_code      = read_u16_be(p + 0);
        lu.lang_ext       = p[2];
        lu.menu_existence = p[3];
        lu.lu_offset      = read_u32_be(p + 4);

        std::vector<uint8_t> lubuf;
        if (!read_table_bytes(base, lu.lu_offset, 8, lubuf)) return false;
        lu.number_of_pgcs = read_u16_be(&lubuf[0]);
        lu.end_address    = read_u32_be(&lubuf[4]);

        uint32_t npgc = lu.number_of_pgcs;
        if (npgc > 4096) {
            log("ERROR: PGCI_UT LU " + std::to_string(i + 1) + " has too many PGCs (" + std::to_string(npgc) + ") — skipping LU");
            continue;
        }
        if (npgc == 0) continue;

        if (!read_table_bytes(base, lu.lu_offset, 8 + npgc * 8, lubuf)) return false;
        lu.pgcs.resize(npgc);
        for (uint32_t j = 0; j < npgc; j++) {
            const uint8_t* q = &lubuf[8 + j * 8];
            PGCI_LU_PGC_Entry& pe = lu.pgcs[j];
            pe.pgc_category = read_u32_be(q + 0);
            pe.pgc_offset   = read_u32_be(q + 4);
            pe.is_entry_pgc = ((pe.pgc_category >> 24) & 0x01) != 0;
            pe.menu_type    = (pe.pgc_category >> 24) & 0x0F;
            pe.title_number = 0;
            pe.parental_mask = (uint16_t)(((pe.pgc_category >> 8) & 0xFF) << 8 | (pe.pgc_category & 0xFF));
        }
    }
    log("VTSM_PGCI_UT: parsed " + std::to_string(n) + " language units");
    return true;
}

bool DVD_Parser::parse_vts_tmapti(uint32_t tmapti_relative_lba, VTS_TMAPTI& out) {
    out = VTS_TMAPTI{};
    uint32_t base = vts_base_lba + tmapti_relative_lba;
    std::vector<uint8_t> buf;

    if (!read_table_bytes(base, 0, 8, buf)) return false;
    out.number_of_pgcs = read_u16_be(&buf[0]);
    out.end_address    = read_u32_be(&buf[4]);

    uint32_t n = out.number_of_pgcs;
    if (n > 4096) {
        log("ERROR: VTS_TMAPTI PGC count too large (" + std::to_string(n) + ") — skipping");
        return false;
    }
    if (n == 0) { log("VTS_TMAPTI: 0 PGCs"); return true; }
    if (!read_table_bytes(base, 0, 8 + n * 4, buf)) return false;

    out.tmap_offsets.resize(n);
    out.maps.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        out.tmap_offsets[i] = read_u32_be(&buf[8 + i * 4]);
        uint32_t off = out.tmap_offsets[i];

        std::vector<uint8_t> tbuf;
        if (!read_table_bytes(base, off, 4, tbuf)) return false;
        VTS_TMAP& m = out.maps[i];
        m.time_unit_seconds = tbuf[0];
        m.number_of_entries = read_u16_be(&tbuf[2]);

        uint32_t ne = m.number_of_entries;
        if (ne == 0) continue;
        if (ne > 2048) {
            log("ERROR: VTS_TMAP number_of_entries > 2048 (" + std::to_string(ne) + ") — skipping this map");
            continue;
        }

        std::vector<uint8_t> ebuf;
        if (!read_table_bytes(base, off + 4, ne * 4, ebuf)) return false;
        m.raw_entries.resize(ne);
        for (uint32_t k = 0; k < ne; k++) {
            m.raw_entries[k] = read_u32_be(&ebuf[k * 4]);
        }
    }
    log("VTS_TMAPTI: parsed " + std::to_string(n) + " time maps");
    return true;
}

// ============================================================================
// PGC body (Program Chain)
// ============================================================================

void decode_bcd_time(uint32_t raw, uint8_t& hh, uint8_t& mm, uint8_t& ss, uint8_t& ff, uint8_t& fps) {
    uint8_t b0 = (raw >> 24) & 0xFF;
    uint8_t b1 = (raw >> 16) & 0xFF;
    uint8_t b2 = (raw >>  8) & 0xFF;
    uint8_t b3 = (raw >>  0) & 0xFF;
    auto bcd_to_u8 = [](uint8_t v) -> uint8_t {
        return (uint8_t)(((v >> 4) & 0x0F) * 10 + (v & 0x0F));
    };
    hh = bcd_to_u8(b0);
    mm = bcd_to_u8(b1);
    ss = bcd_to_u8(b2);
    // frame: bits 7-6 indicate fps; bits 5-0 are BCD frame number
    uint8_t fr = b3 & 0x3F;
    ff = bcd_to_u8(fr);
    uint8_t fps_bits = (b3 >> 6) & 0x03;
    fps = (fps_bits == 0x03) ? 30 : (fps_bits == 0x01 ? 25 : 0); // 0 = illegal
}

std::string PGC::playback_time_str() const {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u:%02u @ %u fps",
                  (unsigned)playback_hh, (unsigned)playback_mm,
                  (unsigned)playback_ss, (unsigned)playback_ff,
                  (unsigned)playback_fps);
    return std::string(buf);
}

bool DVD_Parser::parse_pgc_body(uint32_t base_lba, uint32_t pgc_byte_offset, PGC& out) {
    out = PGC{};

    // Read PGC header (0x0000..0x00EB = 236 bytes)
    std::vector<uint8_t> hdr;
    if (!read_table_bytes(base_lba, pgc_byte_offset, 0x00EC, hdr)) return false;

    out.number_of_programs = hdr[0x0002];
    out.number_of_cells    = hdr[0x0003];

    // Sanity: spec max is 99 programs and 255 cells (per 1-byte fields, but practical
    // limits are 99 programs / 255 cells; reject absurd values to avoid huge resize).
    if (out.number_of_programs > 99 || out.number_of_cells > 255) {
        log("ERROR: parse_pgc_body: implausible counts (P=" + std::to_string(out.number_of_programs) +
            ", C=" + std::to_string(out.number_of_cells) + ") at byte offset " +
            std::to_string(pgc_byte_offset) + " — aborting this PGC");
        return false;
    }
    out.playback_time_raw  = read_u32_be(&hdr[0x0004]);
    decode_bcd_time(out.playback_time_raw, out.playback_hh, out.playback_mm,
                    out.playback_ss, out.playback_ff, out.playback_fps);
    out.prohibited_user_ops = read_u32_be(&hdr[0x0008]);
    decode_uops(out.prohibited_user_ops, out.pgc_uops);

    std::memcpy(out.audio_stream_control, &hdr[0x000C], 8 * 2);
    std::memcpy(out.subpicture_stream_control, &hdr[0x001C], 32 * 4);

    out.next_pgcn          = read_u16_be(&hdr[0x009C]);
    out.prev_pgcn          = read_u16_be(&hdr[0x009E]);
    out.goup_pgcn          = read_u16_be(&hdr[0x00A0]);
    out.pg_playback_mode   = hdr[0x00A2];
    out.pgc_still_time     = hdr[0x00A3];
    std::memcpy(out.clut, &hdr[0x00A4], 16 * 4);

    out.offset_to_commands      = read_u16_be(&hdr[0x00E4]);
    out.offset_to_program_map   = read_u16_be(&hdr[0x00E6]);
    out.offset_to_cell_playback = read_u16_be(&hdr[0x00E8]);
    out.offset_to_cell_position = read_u16_be(&hdr[0x00EA]);

    // --- Command table ---
    {
        std::vector<uint8_t> ct;
        if (!read_table_bytes(base_lba, pgc_byte_offset + out.offset_to_commands, 8, ct)) return false;
        Command_Table& t = out.command_table;
        t.number_of_pre_commands  = read_u16_be(&ct[0x0000]);
        t.number_of_post_commands = read_u16_be(&ct[0x0002]);
        t.number_of_cell_commands = read_u16_be(&ct[0x0004]);
        t.end_address             = read_u16_be(&ct[0x0006]);

        uint32_t total = (uint32_t)t.number_of_pre_commands + t.number_of_post_commands + t.number_of_cell_commands;
        if (total > 128) {
            log("WARN: PGC command table has " + std::to_string(total) + " commands (>128 spec max)");
        }
        // Hard reject absurd command counts — otherwise we would read GBs of data
        if (t.number_of_pre_commands > 128 || t.number_of_post_commands > 128 || t.number_of_cell_commands > 128) {
            log("ERROR: parse_pgc_body: implausible command counts, skipping command table");
            t.pre_commands.clear();
            t.post_commands.clear();
            t.cell_commands.clear();
        } else if (total > 0) {
            std::vector<uint8_t> cmds;
            if (!read_table_bytes(base_lba, pgc_byte_offset + out.offset_to_commands + 8, total * 8, cmds)) return false;
            uint32_t idx = 0;
            t.pre_commands.resize(t.number_of_pre_commands);
            for (uint32_t i = 0; i < t.number_of_pre_commands; i++, idx++) {
                std::memcpy(t.pre_commands[i].raw, &cmds[idx * 8], 8);
            }
            t.post_commands.resize(t.number_of_post_commands);
            for (uint32_t i = 0; i < t.number_of_post_commands; i++, idx++) {
                std::memcpy(t.post_commands[i].raw, &cmds[idx * 8], 8);
            }
            t.cell_commands.resize(t.number_of_cell_commands);
            for (uint32_t i = 0; i < t.number_of_cell_commands; i++, idx++) {
                std::memcpy(t.cell_commands[i].raw, &cmds[idx * 8], 8);
            }
        }
    }

    // --- Program map: 1 byte per program, but padded to word boundary per spec ---
    // "one per program, pad to word boundary with zero" — so each entry is 1 byte,
    // and the whole table is padded to even length. So effectively 1 byte per program.
    if (out.number_of_programs > 0) {
        std::vector<uint8_t> pm;
        if (!read_table_bytes(base_lba, pgc_byte_offset + out.offset_to_program_map,
                              out.number_of_programs, pm)) return false;
        out.program_map.resize(out.number_of_programs);
        for (uint32_t i = 0; i < out.number_of_programs; i++) {
            out.program_map[i].entry_cell_number = pm[i];
        }
    }

    // --- Cell playback info: 24 bytes per cell ---
    if (out.number_of_cells > 0) {
        // Sanity: offset_to_cell_playback should be within a reasonable range
        if (out.offset_to_cell_playback < 0x00EC || out.offset_to_cell_playback > 0x2000) {
            log("ERROR: parse_pgc_body: implausible offset_to_cell_playback (" +
                std::to_string(out.offset_to_cell_playback) + "), skipping cells");
            out.number_of_cells = 0;
        }
    }
    if (out.number_of_cells > 0) {
        std::vector<uint8_t> cb;
        if (!read_table_bytes(base_lba, pgc_byte_offset + out.offset_to_cell_playback,
                              out.number_of_cells * 24, cb)) return false;
        out.cells_playback.resize(out.number_of_cells);
        for (uint32_t i = 0; i < out.number_of_cells; i++) {
            const uint8_t* p = &cb[i * 24];
            Cell_Playback_Info& c = out.cells_playback[i];
            c.cell_category = read_u32_be(p + 0x0000);

            uint8_t b0 = p[0], b1 = p[1], b2 = p[2], b3 = p[3];
            c.cell_type             = (b0 >> 6) & 0x03;
            c.block_type            = (b0 >> 4) & 0x03;
            c.seamless_multiplex    = (b0 >> 3) & 0x01;
            c.interleaved           = (b0 >> 2) & 0x01;
            c.scr_discontinuity     = (b0 >> 1) & 0x01;
            c.seamless_angle_linked = (b0 >> 0) & 0x01;
            c.vobu_still_mode       = (b1 >> 6) & 0x01;
            c.restricted            = (b1 >> 5) & 0x01;
            c.application_cell_type = b1 & 0x1F;
            c.cell_still_time       = b2;
            c.cell_command_number   = b3;

            c.cell_playback_time = read_u32_be(p + 0x0004);
            decode_bcd_time(c.cell_playback_time, c.cell_playback_hh, c.cell_playback_mm,
                            c.cell_playback_ss, c.cell_playback_ff, c.cell_playback_fps);

            c.first_vobu_start_sector = read_u32_be(p + 0x0008);
            c.first_ilvu_end_sector   = read_u32_be(p + 0x000C);
            c.last_vobu_start_sector  = read_u32_be(p + 0x0010);
            c.last_vobu_end_sector    = read_u32_be(p + 0x0014);
        }
    }

    // --- Cell position info: 4 bytes per cell ---
    if (out.number_of_cells > 0) {
        std::vector<uint8_t> cp;
        if (!read_table_bytes(base_lba, pgc_byte_offset + out.offset_to_cell_position,
                              out.number_of_cells * 4, cp)) return false;
        out.cells_position.resize(out.number_of_cells);
        for (uint32_t i = 0; i < out.number_of_cells; i++) {
            const uint8_t* p = &cp[i * 4];
            out.cells_position[i].vob_id   = read_u16_be(p + 0);
            out.cells_position[i].reserved = p[2];
            out.cells_position[i].cell_id  = p[3];
        }
    }
    return true;
}

// ============================================================================
// Uops decoding
// ============================================================================

const char* uop_name(int n) {
    switch (n) {
        case 0:  return "Time play or search";
        case 1:  return "PTT play or search";
        case 2:  return "Title play";
        case 3:  return "Stop";
        case 4:  return "GoUp";
        case 5:  return "Time or PTT search";
        case 6:  return "TopPG or PrevPG search";
        case 7:  return "NextPG search";
        case 8:  return "Forward scan";
        case 9:  return "Backward scan";
        case 10: return "Menu call - Title";
        case 11: return "Menu call - Root";
        case 12: return "Menu call - Subpicture";
        case 13: return "Menu call - Audio";
        case 14: return "Menu call - Angle";
        case 15: return "Menu call - PTT";
        case 16: return "Resume";
        case 17: return "Button select or activate";
        case 18: return "Still off";
        case 19: return "Pause on";
        case 20: return "Audio stream change";
        case 21: return "Subpicture stream change";
        case 22: return "Angle change";
        case 23: return "Karaoke audio mix change";
        case 24: return "Video presentation mode change";
        default: return "Unknown / reserved";
    }
}

void decode_uops(uint32_t raw, Uops& out) {
    for (int i = 0; i < 25; i++) {
        out.inhibited[i] = ((raw >> i) & 1u) != 0;
    }
}
