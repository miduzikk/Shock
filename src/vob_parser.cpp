#include "vob_parser.h"
#include "drive.h"
#include <cstring>
#include <cstdio>

VOB_Parser::VOB_Parser(DVD_Drive& drive) : drive(drive) {}

// Helpers for reading big-endian values
static uint16_t rd_u16_be(const uint8_t* b) { return (uint16_t)((b[0] << 8) | b[1]); }
[[maybe_unused]] static uint32_t rd_u32_be(const uint8_t* b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

// Extract the PTS from a PES packet located at `pos` inside a sector.
// Returns false when the packet has no PTS (e.g. continuation packets).
static bool read_pes_pts(const uint8_t* sec, int pos, uint32_t& out_pts) {
    if (pos + 14 > 2048) return false;
    if (!(sec[pos] == 0 && sec[pos+1] == 0 && sec[pos+2] == 0x01)) return false;
    uint8_t flags2 = sec[pos + 7];
    if (!(flags2 & 0x80)) return false; // PTS_DTS_flags has no PTS
    const uint8_t* p = sec + pos + 9;
    uint64_t v = ((uint64_t)(p[0] >> 1) & 0x07) << 30 |
                 ((uint64_t)p[1] << 22) |
                 ((uint64_t)(p[2] >> 1) << 15) |
                 ((uint64_t)p[3] << 7) |
                 ((uint64_t)(p[4] >> 1));
    out_pts = (uint32_t)v;
    return true;
}

// Find a PES start code (00 00 01 XX) within a pack, starting from `offset`.
// Returns offset of the start code, or -1 if not found.
[[maybe_unused]] static int find_pes_start(const uint8_t* buf, int start, int end) {
    for (int i = start; i + 3 < end; i++) {
        if (buf[i] == 0x00 && buf[i+1] == 0x00 && buf[i+2] == 0x01) {
            return i;
        }
    }
    return -1;
}

bool VOB_Parser::scan_range(const std::string& vob_name, uint32_t first_sector,
                            uint32_t last_sector, uint32_t start_lba, VOB_Stats& stats) {
    std::string path;
    std::ifstream file;
    if (drive.get_file_full_path(vob_name, path)) file.open(path, std::ios::binary);

    if (file.is_open()) {
        const uint32_t chunk_sectors = 256; // 512 KB per read
        std::vector<uint8_t> buf((size_t)chunk_sectors * 2048);
        file.seekg((std::streamoff)first_sector * 2048);
        uint32_t i = first_sector;
        while (i < last_sector) {
            uint32_t count = std::min<uint32_t>(chunk_sectors, last_sector - i);
            file.read((char*)buf.data(), (std::streamsize)count * 2048);
            std::streamsize got = file.gcount();
            uint32_t have = (uint32_t)(got / 2048);
            for (uint32_t k = 0; k < have; k++) {
                stats.total_packs++;
                classify_pack(start_lba + i + k, buf.data() + (size_t)k * 2048, stats);
            }
            i += have;
            if (have < count) break;
        }
        return true;
    }

    uint8_t sector[2048];
    for (uint32_t i = first_sector; i < last_sector; i++) {
        uint32_t lba = start_lba + i;
        if (!drive.read_sector(lba, sector)) return false;
        stats.total_packs++;
        classify_pack(lba, sector, stats);
    }
    return true;
}

bool VOB_Parser::parse_vob_range(const std::string& vob_name, uint32_t first_sector,
                                 uint32_t last_sector, VOB_Stats& out_stats,
                                 bool keep_spu_state) {
    if (!drive.is_inserted()) return false;
    uint32_t start_lba = drive.get_file_start_lba(vob_name);
    uint32_t n_sectors = drive.get_file_sector_count(vob_name);
    if (start_lba == 0xFFFFFFFF || n_sectors == 0) return false;
    if (last_sector > n_sectors) last_sector = n_sectors;
    if (first_sector >= last_sector) return true;

    if (!keep_spu_state)
        for (uint32_t& remaining : spu_remaining_) remaining = 0;
    return scan_range(vob_name, first_sector, last_sector, start_lba, out_stats);
}

bool VOB_Parser::parse_vob(const std::string& vob_name, VOB_Stats& out_stats) {
    out_stats = VOB_Stats{};
    for (uint32_t& remaining : spu_remaining_) remaining = 0;

    if (!drive.is_inserted()) {
        std::fprintf(stderr, "[VOB] drive not mounted\n");
        return false;
    }

    uint32_t start_lba = drive.get_file_start_lba(vob_name);
    uint32_t n_sectors = drive.get_file_sector_count(vob_name);
    if (start_lba == 0xFFFFFFFF || n_sectors == 0) {
        std::fprintf(stderr, "[VOB] file not found: %s\n", vob_name.c_str());
        return false;
    }

    std::fprintf(stderr, "[VOB] parsing %s: LBA %u..%u (%u sectors)\n",
                 vob_name.c_str(), start_lba, start_lba + n_sectors - 1, n_sectors);

    bool ok = scan_range(vob_name, 0, n_sectors, start_lba, out_stats);
    std::fprintf(stderr, "[VOB] done: %u packs total\n", out_stats.total_packs);
    return ok;
}

bool VOB_Parser::classify_pack(uint32_t lba, const uint8_t sector[2048], VOB_Stats& stats) {
    // A pack starts with 00 00 01 BA (MPEG-2 pack header). We expect that.
    if (!(sector[0] == 0x00 && sector[1] == 0x00 && sector[2] == 0x01 && sector[3] == 0xBA)) {
        stats.unknown_packs++;
        return true;
    }

    // Pack header is 14 bytes (MPEG-2). padding bits are in byte 13 bits 2..0.
    int pos = 14;
    int stuffing = sector[13] & 0x07;
    pos += stuffing;

    // System header (0xBB) — optional, usually present in NAV packs only.
    if (pos + 4 <= 2048 && sector[pos] == 0x00 && sector[pos+1] == 0x00
        && sector[pos+2] == 0x01 && sector[pos+3] == 0xBB) {
        int header_len = rd_u16_be(&sector[pos + 4]); // length after the length field
        pos += 6 + header_len;
    }

    // Now read PES packets until we hit padding, end-of-pack, or find a non-PES start.
    while (pos + 6 <= 2048) {
        if (!(sector[pos] == 0x00 && sector[pos+1] == 0x00 && sector[pos+2] == 0x01)) {
            // Not a PES start — could be padding zeros or stuffing.
            stats.unknown_packs++;
            return true;
        }
        uint8_t stream_id = sector[pos + 3];
        uint16_t pes_len = rd_u16_be(&sector[pos + 4]);
        int pes_end = pos + 6 + pes_len;
        if (pes_end > 2048) pes_end = 2048; // truncated; just guard

        if (stream_id == 0xBD) {
            // Private stream 1: first byte of payload is substream
            int sub_pos = pos + 6;
            // Skip MPEG-2 PES extension (3 bytes) + optional header data
            // For our classification we just need substream id, which is right after
            // the PES header data, but we can find it by scanning the first few bytes.
            // The PES packet in private streams starts with:
            //   00 00 01 BD <len> <flags1> <flags2> <hdr_data_len> <hdr_data...> <substream>
            // so substream is at pos + 6 + 3 + hdr_data_len.
            if (sub_pos + 3 < 2048) {
                uint8_t hdr_data_len = sector[sub_pos + 2];
                int substream_pos = sub_pos + 3 + hdr_data_len;
                if (substream_pos < 2048) {
                    uint8_t substream = sector[substream_pos];
                    if (substream >= 0x20 && substream <= 0x3F) {
                        int payload_off = substream_pos + 1;
                        int payload_len = pes_end - payload_off;
                        if (payload_len < 0) payload_len = 0;
                        uint32_t idx = (uint32_t)(substream - 0x20);
                        if (spu_remaining_[idx] > 0) {
                            // Continuation PES of the SPU being accumulated: its
                            // payload is raw SPU data, not a new SPU header.
                            if ((uint32_t)payload_len >= spu_remaining_[idx]) {
                                spu_remaining_[idx] = 0;
                            } else {
                                spu_remaining_[idx] -= (uint32_t)payload_len;
                            }
                        } else {
                            // Start of a new SPU: the first two payload bytes are SPDSZ.
                            uint16_t spdsz = 0;
                            if (payload_off + 2 <= 2048)
                                spdsz = rd_u16_be(&sector[payload_off]);
                            if (spdsz >= 4 && spdsz <= 53220) {
                                stats.subpicture_packs++;
                                VOB_Subpicture_Pack_Info info{};
                                info.lba = lba;
                                info.substream = substream;
                                info.pes_len = pes_len;
                                info.payload_offset = (uint32_t)payload_off;
                                info.has_pts = read_pes_pts(sector, pos, info.pts);
                                if (info.has_pts) stats.subpicture_has_pts = true;
                                stats.subpicture_pack_details.push_back(info);
                                spu_remaining_[idx] = (uint32_t)spdsz > (uint32_t)payload_len
                                    ? (uint32_t)spdsz - (uint32_t)payload_len : 0;
                            } else {
                                stats.unknown_packs++;
                            }
                        }
                    }
                    else if (substream >= 0x80 && substream <= 0x87) stats.audio_ac3_packs++;
                    else if (substream >= 0x88 && substream <= 0x8F) stats.audio_dts_packs++;
                    else if (substream >= 0xA0 && substream <= 0xA7) stats.audio_lpcm_packs++;
                    else stats.unknown_packs++;
                }
            }
        } else if (stream_id == 0xBF) {
            // Private stream 2: navigation (PCI/DSI)
            int sub_pos = pos + 6;
            if (sub_pos < 2048) {
                uint8_t substream = sector[sub_pos];
                if (substream == 0x00) {
                    // PCI
                    VOB_Nav_Pack_Info info{};
                    info.lba = lba;
                    info.pci_size = pes_len; // payload length after PES header
                    info.vobu_s_ptm = rd_u32_be(&sector[0x39]);
                    info.vobu_e_ptm = rd_u32_be(&sector[0x3D]);
                    stats.nav_pack_details.push_back(info);
                    // will count nav_packs once when both are found, but for simplicity:
                } else if (substream == 0x01) {
                    // DSI — attach to last nav info if it exists
                    if (!stats.nav_pack_details.empty()) {
                        stats.nav_pack_details.back().dsi_size = pes_len;
                    }
                }
            }
        } else if (stream_id == 0xBE) {
            stats.padding_packs++;
        } else if (stream_id >= 0xC0 && stream_id <= 0xDF) {
            stats.audio_mpeg_packs++;
        } else if (stream_id >= 0xE0 && stream_id <= 0xEF) {
            stats.video_packs++;
        } else {
            stats.unknown_packs++;
        }

        // Move to next PES
        pos = pes_end;
    }

    // Count this pack as a NAV pack if it had at least one PCI or DSI.
    if (!stats.nav_pack_details.empty() &&
        stats.nav_pack_details.back().lba == lba &&
        stats.nav_pack_details.back().pci_size > 0) {
        stats.nav_packs++;
    }

    return true;
}

// ============================================================================
// PCI/DSI parsing
// ============================================================================

// Simple BCD decoder for 4-byte hh:mm:ss:ff with fps in top 2 bits of last byte
static void decode_bcd_eltm(uint32_t raw, uint8_t& hh, uint8_t& mm, uint8_t& ss, uint8_t& ff, uint8_t& fps) {
    uint8_t b0 = (raw >> 24) & 0xFF;
    uint8_t b1 = (raw >> 16) & 0xFF;
    uint8_t b2 = (raw >> 8) & 0xFF;
    uint8_t b3 = raw & 0xFF;
    auto bcd = [](uint8_t v) -> uint8_t { return (uint8_t)(((v >> 4) & 0x0F) * 10 + (v & 0x0F)); };
    hh = bcd(b0);
    mm = bcd(b1);
    ss = bcd(b2);
    ff = bcd(b3 & 0x3F);
    uint8_t f = (b3 >> 6) & 0x03;
    fps = (f == 0x03) ? 30 : (f == 0x01 ? 25 : 0);
}

bool VOB_Parser::parse_nav_pack_at(uint32_t lba, VOB_PCI& out_pci, VOB_DSI& out_dsi) {
    uint8_t sector[2048];
    if (!drive.read_sector(lba, sector)) {
        std::fprintf(stderr, "[VOB] parse_nav_pack_at: read_sector failed at LBA %u\n", lba);
        return false;
    }

    out_pci = VOB_PCI{};
    out_dsi = VOB_DSI{};

    // --- PCI ---
    // PCI data starts at sector offset 0x2D = 45
    const uint8_t* pci = sector + 0x2D;
    // But before parsing, sanity check that pack header + system header + PCI header look right
    if (!(sector[0] == 0x00 && sector[1] == 0x00 && sector[2] == 0x01 && sector[3] == 0xBA)) {
        std::fprintf(stderr, "[VOB] parse_nav_pack_at: not a NAV pack at LBA %u\n", lba);
        return false;
    }

    // PCI_GI
    out_pci.nv_pck_lbn    = rd_u32_be(pci + 0x00);
    out_pci.vobu_cat      = rd_u16_be(pci + 0x04);
    out_pci.reserved1     = rd_u16_be(pci + 0x06);
    out_pci.vobu_uop_ctl  = rd_u32_be(pci + 0x08);
    out_pci.vobu_s_ptm    = rd_u32_be(pci + 0x0C);
    out_pci.vobu_e_ptm    = rd_u32_be(pci + 0x10);
    out_pci.vobu_se_e_ptm = rd_u32_be(pci + 0x14);
    out_pci.c_eltm_raw    = rd_u32_be(pci + 0x18);
    decode_bcd_eltm(out_pci.c_eltm_raw, out_pci.c_eltm_hh, out_pci.c_eltm_mm,
                    out_pci.c_eltm_ss, out_pci.c_eltm_ff, out_pci.c_eltm_fps);
    std::memcpy(out_pci.vobu_isrc, pci + 0x1C, 32);

    // NSML_AGLI
    out_pci.nsml_agl_c1_dsta = rd_u32_be(pci + 0x3C);
    out_pci.nsml_agl_c9_dsta = rd_u32_be(pci + 0x5C);

    // HLI_GI
    out_pci.hli_ss       = rd_u16_be(pci + 0x60);
    out_pci.hli_s_ptm    = rd_u32_be(pci + 0x62);
    out_pci.hli_e_ptm    = rd_u32_be(pci + 0x66);
    out_pci.btn_sl_e_ptm = rd_u32_be(pci + 0x6A);
    out_pci.btn_md       = rd_u16_be(pci + 0x6E);
    out_pci.btn_md_btngr_ns  = (pci[0x6E] >> 4) & 0x07;
    out_pci.btn_md_btngr1_ty = pci[0x6E] & 0x07;
    out_pci.btn_md_btngr2_ty = (pci[0x6F] >> 4) & 0x07;
    out_pci.btn_md_btngr3_ty = pci[0x6F] & 0x07;
    out_pci.btn_sn       = pci[0x70];
    out_pci.btn_ns       = pci[0x71];
    out_pci.nsl_btn_ns   = pci[0x72];
    out_pci.fosl_btnn    = pci[0x74];
    out_pci.foac_btnn    = pci[0x75];

    // SL_COLI
    std::memcpy(out_pci.sl_coli[0], pci + 0x76, 8);
    std::memcpy(out_pci.sl_coli[1], pci + 0x7E, 8);
    std::memcpy(out_pci.sl_coli[2], pci + 0x86, 8);

    // BTN_IT: btn_ns buttons × 18 bytes, starting at 0x8E
    for (int i = 0; i < out_pci.btn_ns && i < 36; i++) {
        VOB_PCI::Button btn{};
        const uint8_t* b = pci + 0x8E + i * 18;
        std::memcpy(btn.raw, b, 18);
        btn.btn_coln      = (b[0x00] >> 6) & 0x03;
        btn.start_x       = ((uint16_t)(b[0x00] & 0x3F) << 4) | ((b[0x01] >> 4) & 0x0F);
        btn.end_x         = ((uint16_t)(b[0x01] & 0x03) << 8) | b[0x02];
        btn.auto_action   = (b[0x03] >> 6) & 0x01;
        btn.start_y       = ((uint16_t)(b[0x03] & 0x3F) << 4) | ((b[0x04] >> 4) & 0x0F);
        btn.end_y         = ((uint16_t)(b[0x04] & 0x03) << 8) | b[0x05];
        btn.adj_up        = b[0x06] & 0x3F;
        btn.adj_down      = b[0x07] & 0x3F;
        btn.adj_left      = b[0x08] & 0x3F;
        btn.adj_right     = b[0x09] & 0x3F;
        std::memcpy(btn.command, b + 0x0A, 8);
        out_pci.buttons.push_back(btn);
    }

    // --- DSI ---
    // PES header for the DSI packet: 00 00 01 BF | length | substream id (0x01)
    // at sector offset 0x400, so DSI_GI begins at 0x407 (not 0x40E).
    const uint8_t* dsi = sector + 0x407;

    out_dsi.nv_pck_scr     = rd_u32_be(dsi + 0x00);
    out_dsi.nv_pck_lbn     = rd_u32_be(dsi + 0x04);
    out_dsi.vobu_ea        = rd_u32_be(dsi + 0x08);
    out_dsi.vobu_1stref_ea = rd_u32_be(dsi + 0x0C);
    out_dsi.vobu_2ndref_ea = rd_u32_be(dsi + 0x10);
    out_dsi.vobu_3rdref_ea = rd_u32_be(dsi + 0x14);
    out_dsi.vobu_vob_idn   = rd_u16_be(dsi + 0x18);
    out_dsi.reserved1      = dsi[0x1A];
    out_dsi.vobu_c_idn     = dsi[0x1B];
    out_dsi.c_eltm_raw     = rd_u32_be(dsi + 0x1C);
    decode_bcd_eltm(out_dsi.c_eltm_raw, out_dsi.c_eltm_hh, out_dsi.c_eltm_mm,
                    out_dsi.c_eltm_ss, out_dsi.c_eltm_ff, out_dsi.c_eltm_fps);

    out_dsi.ilvu           = rd_u16_be(dsi + 0x20);
    out_dsi.ilvu_ea        = rd_u32_be(dsi + 0x22);
    out_dsi.nxt_ilvu_sa    = rd_u32_be(dsi + 0x26);
    out_dsi.nxt_ilvu_sz    = rd_u16_be(dsi + 0x2A);
    out_dsi.vob_v_s_ptm    = rd_u32_be(dsi + 0x2C);
    out_dsi.vob_v_e_ptm    = rd_u32_be(dsi + 0x30);

    // SYNCI — sector offsets 0x599 (audio) and 0x5A9 (subpicture).
    // dsi points at sector 0x407, so these are dsi+0x192 and dsi+0x1A2.
    for (int i = 0; i < 8; i++)
        out_dsi.a_synca[i] = rd_u16_be(dsi + 0x192 + i * 2);
    for (int i = 0; i < 32; i++)
        out_dsi.sp_synca[i] = rd_u32_be(dsi + 0x1A2 + i * 4);

    return true;
}

// ============================================================================
// Subpicture PES scanning / extraction.
//
// A single SPU may span several PES packets (each in its own pack). Every PES
// payload of private stream 1 begins with the substream id byte, followed by a
// chunk of the SPU. The first chunk starts with the SPU header (SPDSZ), later
// chunks carry raw continuation bytes.
// ============================================================================
namespace {
struct Subpic_Chunk {
    int payload_off;   // offset in sector where SPU data starts
    int payload_len;   // number of SPU bytes in this pack
};

// Parse every PES packet of one pack and append matching subpicture chunks.
// want < 0 matches any subpicture substream (0x20..0x3F).
void collect_subpicture_chunks(const uint8_t* sector, int want,
                               std::vector<Subpic_Chunk>& out) {
    out.clear();
    if (!(sector[0] == 0x00 && sector[1] == 0x00 && sector[2] == 0x01 && sector[3] == 0xBA))
        return;

    int pos = 14 + (sector[13] & 0x07);
    if (pos + 4 <= 2048 && sector[pos] == 0x00 && sector[pos+1] == 0x00 &&
        sector[pos+2] == 0x01 && sector[pos+3] == 0xBB) {
        int hlen = (sector[pos+4] << 8) | sector[pos+5];
        pos += 6 + hlen;
    }

    while (pos + 9 <= 2048) {
        if (sector[pos] != 0x00 || sector[pos+1] != 0x00 || sector[pos+2] != 0x01)
            break;
        uint8_t stream_id = sector[pos+3];
        uint16_t pes_len = (uint16_t)((sector[pos+4] << 8) | sector[pos+5]);
        int pes_end = pos + 6 + pes_len;
        if (pes_end > 2048) pes_end = 2048;

        if (stream_id == 0xBD) {
            int p = pos + 6;
            if (p + 3 <= 2048) {
                uint8_t hdr_data_len = sector[p+2];
                int substream_pos = p + 3 + hdr_data_len;
                if (substream_pos + 1 <= 2048) {
                    uint8_t substream = sector[substream_pos];
                    if (substream >= 0x20 && substream <= 0x3F &&
                        (want < 0 || substream == (uint8_t)want)) {
                        int payload_off = substream_pos + 1;
                        int payload_len = pes_end - payload_off;
                        if (payload_len > 0)
                            out.push_back({payload_off, payload_len});
                    }
                }
            }
        }

        if (pes_end <= pos) break;
        pos = pes_end;
    }
}
} // namespace

bool VOB_Parser::extract_subpicture_spu(uint32_t lba, std::vector<uint8_t>& out_spu_payload) {
    out_spu_payload.clear();

    uint8_t sector[2048];
    if (!drive.read_sector(lba, sector)) return false;

    std::vector<Subpic_Chunk> chunks;
    collect_subpicture_chunks(sector, -1, chunks);
    if (chunks.empty()) {
        std::fprintf(stderr, "[VOB] extract_subpicture_spu: no SPU PES at LBA %u\n", lba);
        return false;
    }

    const Subpic_Chunk& first = chunks[0];
    uint8_t substream = sector[first.payload_off - 1];
    uint16_t spdsz = 0;
    if (first.payload_len >= 2)
        spdsz = (uint16_t)((sector[first.payload_off] << 8) | sector[first.payload_off + 1]);
    if (spdsz < 4 || spdsz > 53220) {
        std::fprintf(stderr, "[VOB] extract_subpicture_spu: invalid SPDSZ %u at LBA %u\n", spdsz, lba);
        return false;
    }

    out_spu_payload.reserve(spdsz);
    auto append_chunks = [&](const std::vector<Subpic_Chunk>& list) {
        for (const Subpic_Chunk& c : list) {
            if (sector[c.payload_off - 1] != substream) continue;
            int remaining = (int)spdsz - (int)out_spu_payload.size();
            if (remaining <= 0) return;
            int n = c.payload_len < remaining ? c.payload_len : remaining;
            out_spu_payload.insert(out_spu_payload.end(),
                                   sector + c.payload_off, sector + c.payload_off + n);
            if ((int)out_spu_payload.size() >= spdsz) return;
        }
    };

    // Bytes from the starting pack (may already contain the whole SPU).
    append_chunks(chunks);

    // Follow continuation packs. Subpicture PES packets for one SPU are stored
    // contiguously inside a VOBU, so a bounded forward scan is sufficient.
    uint32_t limit = lba + (uint32_t)(spdsz / 512) + 64;
    for (uint32_t cur = lba + 1; (int)out_spu_payload.size() < spdsz && cur <= limit; cur++) {
        if (!drive.read_sector(cur, sector)) break;
        collect_subpicture_chunks(sector, substream, chunks);
        append_chunks(chunks);
    }

    if ((int)out_spu_payload.size() < spdsz) {
        std::fprintf(stderr, "[VOB] extract_subpicture_spu: incomplete SPU at LBA %u (%zu/%u)\n",
                     lba, out_spu_payload.size(), spdsz);
        return false;
    }

    out_spu_payload.resize(spdsz);
    return true;
}
