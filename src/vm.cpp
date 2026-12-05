#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "vm.h"

// ============================================================================
// VM execution helpers
// ============================================================================

static void vm_apply_set(DVD_VM& vm, const DVD_Command& cmd) {
    if (cmd.set_op == SetOp::NONE) return;

    if (cmd.set_op == SetOp::SWP) {
        if (cmd.set_is_direct) return; // swap requires a register source
        uint16_t a = vm.get_register(cmd.set_dest_is_sprm, cmd.set_dest_reg);
        uint16_t b = vm.get_register(cmd.set_src_is_sprm, cmd.set_src_reg);
        vm.set_register(cmd.set_dest_is_sprm, cmd.set_dest_reg, b);
        vm.set_register(cmd.set_src_is_sprm, cmd.set_src_reg, a);
        return;
    }

    uint16_t src = cmd.set_is_direct
                       ? cmd.set_src_const
                       : vm.get_register(cmd.set_src_is_sprm, cmd.set_src_reg);
    uint16_t dst = vm.get_register(cmd.set_dest_is_sprm, cmd.set_dest_reg);
    uint16_t v;

    switch (cmd.set_op) {
        case SetOp::MOV: v = src; break;
        case SetOp::ADD: v = (uint16_t)(dst + src); break;
        case SetOp::SUB: v = (uint16_t)(dst - src); break;
        case SetOp::MUL: v = (uint16_t)(dst * src); break;
        case SetOp::DIV: if (src == 0) return; v = (uint16_t)(dst / src); break;
        case SetOp::MOD: if (src == 0) return; v = (uint16_t)(dst % src); break;
        case SetOp::RND: v = (uint16_t)(std::rand() % ((int)src + 1)); break;
        case SetOp::AND: v = (uint16_t)(dst & src); break;
        case SetOp::OR:  v = (uint16_t)(dst | src); break;
        case SetOp::XOR: v = (uint16_t)(dst ^ src); break;
        default: return;
    }
    vm.set_register(cmd.set_dest_is_sprm, cmd.set_dest_reg, v);
}

static void vm_apply_link(DVD_VM& vm, const DVD_Command& cmd, VM_ExecResult& r) {
    if (cmd.link_target == LinkTarget::NONE) return;

    r.action = VM_Action::Link;
    r.link_target = cmd.link_target;
    r.param1 = cmd.jump_param1;

    // "HH" is 4*button; SPRM 8 = button*1024 = HH*256. Values below 4 keep SPRM 8.
    uint8_t hh = cmd.link_highlight;
    bool has_highlight = true;
    switch (cmd.link_target) {
        case LinkTarget::LinkPGCN:
            has_highlight = false;
            break;
        case LinkTarget::LinkPTTN:
            hh = (uint8_t)(cmd.link_highlight >> 2); // H is byte 6 bits 7..2
            break;
        default:
            break;
    }
    if (has_highlight && hh >= 4) {
        vm.SPRM[8] = (uint16_t)((uint16_t)hh << 8);
        r.highlight = hh;
    }
}

static bool vm_is_call_target(JumpTarget t) {
    return t == JumpTarget::CallSS_FP ||
           t == JumpTarget::CallSS_VMGM_menu ||
           t == JumpTarget::CallSS_VTSM ||
           t == JumpTarget::CallSS_VMGM_pgc;
}

DVD_VM::DVD_VM() {
    reset();
}

void DVD_VM::reset() {
    for (int i = 0; i < 16; i++) { GPRM[i] = 0; gprm_counter_mode[i] = false; }
    for (int i = 0; i < 24; i++) SPRM[i] = 0;

    current_domain = DVD_Domain::FirstPlay;
    program_counter = 0;
    is_running = false;

    init_system_registers();
}

void DVD_VM::init_system_registers() {
    SPRM[1] = 0;     // audio channel
    SPRM[2] = 62;    // subpicture: none
    SPRM[13] = 0x01; // parental control level
    SPRM[20] = 1;    // region code
}

bool subpicture_display_enabled(uint16_t spstn) {
    uint16_t stream = spstn & 0x3F;
    if (stream == 63) return true;  // forced
    if (stream == 62) return false; // none
    return (spstn & 0x40) != 0;     // bit6: display flag
}

uint16_t DVD_VM::get_register(bool is_sprm, uint16_t num) const {
    if (is_sprm) return num < 24 ? SPRM[num] : 0;
    return num < 16 ? GPRM[num] : 0;
}

void DVD_VM::set_register(bool is_sprm, uint16_t num, uint16_t value) {
    if (is_sprm) {
        if (num < 24) SPRM[num] = value;
    } else {
        if (num < 16) GPRM[num] = value;
    }
}

uint16_t DVD_VM::get_register_raw(uint8_t raw_code) const {
    if (raw_code <= 0x0F) return GPRM[raw_code];
    if (raw_code >= 0x80 && raw_code <= 0x97) return SPRM[raw_code - 0x80];
    return 0;
}

bool DVD_VM::evaluate_condition(const DVD_Command& cmd) const {
    if (!cmd.has_condition) return true;

    uint16_t x = get_register_raw(cmd.compare_reg_x);
    uint16_t y = cmd.compare_is_register ? get_register_raw(cmd.compare_reg_y)
                                         : cmd.compare_const;
    switch (cmd.compare_op) {
        case CompareOp::BC: return (x & y) != 0;
        case CompareOp::EQ: return x == y;
        case CompareOp::NE: return x != y;
        case CompareOp::GE: return x >= y;
        case CompareOp::GT: return x > y;
        case CompareOp::LE: return x <= y;
        case CompareOp::LT: return x < y;
        default:            return true;
    }
}

VM_ExecResult DVD_VM::execute_instruction(const uint8_t* instr_8_bytes) {
    VM_ExecResult r;
    DVD_Command cmd;
    if (!decode_command(instr_8_bytes, cmd)) {
        r.valid = false;
        r.mnemonic = cmd.mnemonic;
        return r;
    }
    r.valid = true;
    r.mnemonic = cmd.mnemonic;

    // ---- Class 0x00: GOTO / BREAK / SetTmpPML ----
    if (cmd.is_goto) {
        r.condition_met = evaluate_condition(cmd);
        if (r.condition_met) {
            r.executed = true;
            r.action = VM_Action::GotoLine;
            r.goto_line = cmd.goto_line;
        }
        return r;
    }
    if (cmd.is_break) {
        r.condition_met = evaluate_condition(cmd);
        if (r.condition_met) {
            r.executed = true;
            r.action = VM_Action::Break;
        }
        return r;
    }
    if (cmd.is_set_tmp_pml) {
        r.condition_met = evaluate_condition(cmd);
        if (r.condition_met) {
            r.executed = true;
            r.action = VM_Action::SetTmpPML;
            r.goto_line = cmd.tmp_pml_line;
            r.pml_level = cmd.tmp_pml_level;
            SPRM[13] = cmd.tmp_pml_level;
        }
        return r;
    }
    if (cmd.mnemonic == "NOP") {
        r.action = VM_Action::Nop;
        return r;
    }

    // ---- Set-class with an embedded link (0x80-0xDF) has class-specific order ----
    if (cmd.set_op != SetOp::NONE && cmd.link_target != LinkTarget::NONE) {
        if (cmd.set_and_compare_share_register) {
            // SetCLnk: set unconditionally, then compare, then link when true.
            vm_apply_set(*this, cmd);
            r.condition_met = evaluate_condition(cmd);
            r.executed = true;
            if (r.condition_met) vm_apply_link(*this, cmd, r);
            return r;
        }
        if (cmd.link_is_unconditional) {
            // CSetLnk: compare first, set when true, link always.
            r.condition_met = evaluate_condition(cmd);
            if (r.condition_met) vm_apply_set(*this, cmd);
            r.executed = true;
            vm_apply_link(*this, cmd, r);
            return r;
        }
        // CSetCLnk (and plain Set + link): compare first, then set and link.
        r.condition_met = evaluate_condition(cmd);
        if (r.condition_met) {
            vm_apply_set(*this, cmd);
            vm_apply_link(*this, cmd, r);
            r.executed = true;
        }
        return r;
    }

    // ---- Plain Set (no link) ----
    if (cmd.set_op != SetOp::NONE) {
        r.condition_met = evaluate_condition(cmd);
        if (r.condition_met) {
            vm_apply_set(*this, cmd);
            r.executed = true;
        }
        return r;
    }

    // ---- Class 0x40-0x5F: SetSTN / SetNVTMR / SetGPRMMD / SetAMXMD / SetHL_BTNN ----
    if (cmd.is_set_stn || cmd.is_set_nvtmr || cmd.is_set_gprmmd ||
        cmd.is_set_amxmd || cmd.is_set_hl_btn) {
        r.condition_met = evaluate_condition(cmd);
        if (!r.condition_met) return r;

        if (cmd.is_set_stn) {
            if (cmd.set_stn_has_audio) {
                uint16_t v = cmd.set_stn_is_indirect
                                 ? get_register(false, cmd.set_stn_audio)
                                 : cmd.set_stn_audio;
                SPRM[1] = v;
            }
            if (cmd.set_stn_has_subp) {
                uint16_t v = cmd.set_stn_is_indirect
                                 ? get_register(false, cmd.set_stn_subp)
                                 : cmd.set_stn_subp;
                SPRM[2] = v;
            }
            if (cmd.set_stn_has_angle) {
                uint16_t v = cmd.set_stn_is_indirect
                                 ? get_register(false, cmd.set_stn_angle)
                                 : cmd.set_stn_angle;
                SPRM[3] = v;
            }
        } else if (cmd.is_set_nvtmr) {
            uint16_t t = cmd.set_nvtmr_is_indirect
                             ? get_register(false, (uint16_t)(cmd.set_nvtmr_time & 0x0F))
                             : cmd.set_nvtmr_time;
            SPRM[9] = t;
            SPRM[10] = cmd.set_nvtmr_pgcn;
        } else if (cmd.is_set_gprmmd) {
            uint16_t v = cmd.set_gprmmd_is_indirect
                             ? get_register(false, cmd.set_gprmmd_src_reg)
                             : cmd.set_gprmmd_src_const;
            if (cmd.set_gprmmd_dest < 16) {
                GPRM[cmd.set_gprmmd_dest] = v;
                gprm_counter_mode[cmd.set_gprmmd_dest] = cmd.set_gprmmd_counter_mode;
            }
        } else if (cmd.is_set_amxmd) {
            SPRM[11] = cmd.set_amxmd_is_indirect
                           ? get_register(false, cmd.set_amxmd_src_reg)
                           : cmd.set_amxmd_src_const;
        } else if (cmd.is_set_hl_btn) {
            SPRM[8] = cmd.set_hl_btn_is_indirect
                          ? get_register(false, cmd.set_hl_btn_src_reg)
                          : cmd.set_hl_btn_src_const;
        }

        r.executed = true;
        if (cmd.link_target != LinkTarget::NONE) vm_apply_link(*this, cmd, r);
        return r;
    }

    // ---- Class 0x20: Link* ----
    if (cmd.link_target != LinkTarget::NONE) {
        r.condition_met = evaluate_condition(cmd);
        if (r.condition_met) {
            vm_apply_link(*this, cmd, r);
            r.executed = true;
        }
        return r;
    }

    // ---- Class 0x30: Jump / Call / Exit ----
    if (cmd.jump_target != JumpTarget::NONE) {
        r.condition_met = evaluate_condition(cmd);
        if (!r.condition_met) return r;

        r.executed = true;
        r.jump_target = cmd.jump_target;
        r.param1 = cmd.jump_param1;
        r.param2 = cmd.jump_param2;
        r.param3 = cmd.jump_param3;
        if (cmd.jump_target == JumpTarget::Exit) {
            r.action = VM_Action::Exit;
            is_running = false;
        } else if (vm_is_call_target(cmd.jump_target)) {
            r.action = VM_Action::Call;
        } else {
            r.action = VM_Action::Jump;
        }
        return r;
    }

    return r;
}

VM_ExecResult DVD_VM::execute_list(const std::vector<PGC_Command>& commands,
                                   size_t start_line) {
    VM_ExecResult last;
    size_t i = start_line;
    size_t guard = 0;

    while (i < commands.size() && guard++ < 100000) {
        last = execute_instruction(commands[i].raw);
        if (!last.valid) { ++i; continue; }

        if (last.action == VM_Action::GotoLine || last.action == VM_Action::SetTmpPML) {
            // DVD line numbers are 1-based within the command group.
            size_t target = (last.goto_line > 0) ? (size_t)(last.goto_line - 1) : 0;
            if (target < commands.size()) { i = target; continue; }
            break;
        }
        if (last.action == VM_Action::Break) break;
        if (last.action == VM_Action::Link &&
            last.link_target != LinkTarget::LinkNoLink) break;
        if (last.action == VM_Action::Jump || last.action == VM_Action::Call ||
            last.action == VM_Action::Exit) break;
        ++i;
    }
    return last;
}

void DVD_VM::reset_sprm_defaults() {
    for (int i = 0; i < 24; i++) SPRM[i] = 0;
    SPRM[2]  = 62;
    SPRM[3]  = 1;
    SPRM[4]  = 1;
    SPRM[5]  = 1;
    SPRM[6]  = 1;
    SPRM[7]  = 1;
    SPRM[13] = 0xFFFF;
    SPRM[14] = 1;
    SPRM[20] = 1;
}

bool DVD_VM::load_sprm_config(const std::string& path) {
    reset_sprm_defaults();
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned idx = 0, val = 0;
        if (std::sscanf(line, "SPRM%u=%u", &idx, &val) == 2 && idx < 24) {
            SPRM[idx] = (uint16_t)val;
        }
    }
    std::fclose(f);
    return true;
}

bool DVD_VM::save_sprm_config(const std::string& path) const {
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return false;
    for (int i = 0; i < 24; i++) {
        std::fprintf(f, "SPRM%d=%u\n", i, (unsigned)SPRM[i]);
    }
    std::fclose(f);
    return true;
}




// ============================================================================
// DVD-Video command decoding (best-effort; full semantics come later)
// ============================================================================

const char* compare_op_name(CompareOp op) {
    switch (op) {
        case CompareOp::BC: return "BC"; case CompareOp::EQ: return "EQ";
        case CompareOp::NE: return "NE"; case CompareOp::GE: return "GE";
        case CompareOp::GT: return "GT"; case CompareOp::LE: return "LE";
        case CompareOp::LT: return "LT"; default: return "??";
    }
}
const char* set_op_name(SetOp op) {
    switch (op) {
        case SetOp::MOV: return "=";
        case SetOp::SWP: return "<->";
        case SetOp::ADD: return "+=";
        case SetOp::SUB: return "-=";
        case SetOp::MUL: return "*=";
        case SetOp::DIV: return "/=";
        case SetOp::MOD: return "%=";
        case SetOp::RND: return "?=";
        case SetOp::AND: return "&=";
        case SetOp::OR:  return "|=";
        case SetOp::XOR: return "^=";
        default: return "??";
    }
}
const char* link_target_name(LinkTarget t) {
    switch (t) {
        case LinkTarget::LinkNoLink: return "LinkNoLink";
        case LinkTarget::LinkTopCell: return "LinkTopCell";
        case LinkTarget::LinkNextCell: return "LinkNextCell";
        case LinkTarget::LinkPrevCell: return "LinkPrevCell";
        case LinkTarget::LinkTopPG: return "LinkTopPG";
        case LinkTarget::LinkNextPG: return "LinkNextPG";
        case LinkTarget::LinkPrevPG: return "LinkPrevPG";
        case LinkTarget::LinkTopPGC: return "LinkTopPGC";
        case LinkTarget::LinkNextPGC: return "LinkNextPGC";
        case LinkTarget::LinkPrevPGC: return "LinkPrevPGC";
        case LinkTarget::LinkGoUpPGC: return "LinkGoUpPGC";
        case LinkTarget::LinkTailPGC: return "LinkTailPGC";
        case LinkTarget::RSM: return "RSM";
        case LinkTarget::LinkPGCN: return "LinkPGCN";
        case LinkTarget::LinkPTTN: return "LinkPTTN";
        case LinkTarget::LinkPGN: return "LinkPGN";
        case LinkTarget::LinkCN: return "LinkCN";
        default: return "??";
    }
}
const char* jump_target_name(JumpTarget t) {
    switch (t) {
        case JumpTarget::Exit: return "Exit";
        case JumpTarget::JumpTT: return "JumpTT";
        case JumpTarget::JumpVTS_TT: return "JumpVTS_TT";
        case JumpTarget::JumpVTS_PTT: return "JumpVTS_PTT";
        case JumpTarget::JumpSS_FP: return "JumpSS_FP";
        case JumpTarget::JumpSS_VMGM_menu: return "JumpSS_VMGM_menu";
        case JumpTarget::JumpSS_VTSM: return "JumpSS_VTSM";
        case JumpTarget::JumpSS_VMGM_pgc: return "JumpSS_VMGM_pgc";
        case JumpTarget::CallSS_FP: return "CallSS_FP";
        case JumpTarget::CallSS_VMGM_menu: return "CallSS_VMGM_menu";
        case JumpTarget::CallSS_VTSM: return "CallSS_VTSM";
        case JumpTarget::CallSS_VMGM_pgc: return "CallSS_VMGM_pgc";
        default: return "??";
    }
}


static const char* menu_type_name(uint8_t k, bool is_vmg) {
    if (is_vmg) {
        if (k == 2) return "title";
        return "?";
    }
    switch (k) {
        case 3: return "root";
        case 4: return "subpicture";
        case 5: return "audio";
        case 6: return "angle";
        case 7: return "PTT";
        default: return "?";
    }
}

static bool decode_compare(uint8_t m, DVD_Command& out) {
    out.has_condition = false;
    out.compare_op = CompareOp::NONE;
    if (m == 0 || m == 8) return true;
    out.has_condition = true;
    switch (m) {
        case 1: out.compare_op = CompareOp::BC; out.compare_is_register = true;  break;
        case 2: out.compare_op = CompareOp::EQ; out.compare_is_register = true;  break;
        case 3: out.compare_op = CompareOp::NE; out.compare_is_register = true;  break;
        case 4: out.compare_op = CompareOp::GE; out.compare_is_register = true;  break;
        case 5: out.compare_op = CompareOp::GT; out.compare_is_register = true;  break;
        case 6: out.compare_op = CompareOp::LE; out.compare_is_register = true;  break;
        case 7: out.compare_op = CompareOp::LT; out.compare_is_register = true;  break;
        case 9: out.compare_op = CompareOp::BC; out.compare_is_register = false; break;
        case 0xA: out.compare_op = CompareOp::EQ; out.compare_is_register = false; break;
        case 0xB: out.compare_op = CompareOp::NE; out.compare_is_register = false; break;
        case 0xC: out.compare_op = CompareOp::GE; out.compare_is_register = false; break;
        case 0xD: out.compare_op = CompareOp::GT; out.compare_is_register = false; break;
        case 0xE: out.compare_op = CompareOp::LE; out.compare_is_register = false; break;
        case 0xF: out.compare_op = CompareOp::LT; out.compare_is_register = false; break;
        default: return false;
    }
    return true;
}

static bool decode_link(uint8_t k, uint8_t ll, uint16_t nnnn, DVD_Command& out) {
    out.link_target = LinkTarget::NONE;
    if (k == 0) return true;
    if (k == 1) {
        switch (ll) {
            case 0x00: out.link_target = LinkTarget::LinkNoLink; break;
            case 0x01: out.link_target = LinkTarget::LinkTopCell; break;
            case 0x02: out.link_target = LinkTarget::LinkNextCell; break;
            case 0x03: out.link_target = LinkTarget::LinkPrevCell; break;
            case 0x05: out.link_target = LinkTarget::LinkTopPG; break;
            case 0x06: out.link_target = LinkTarget::LinkNextPG; break;
            case 0x07: out.link_target = LinkTarget::LinkPrevPG; break;
            case 0x09: out.link_target = LinkTarget::LinkTopPGC; break;
            case 0x0A: out.link_target = LinkTarget::LinkNextPGC; break;
            case 0x0B: out.link_target = LinkTarget::LinkPrevPGC; break;
            case 0x0C: out.link_target = LinkTarget::LinkGoUpPGC; break;
            case 0x0D: out.link_target = LinkTarget::LinkTailPGC; break;
            case 0x10: out.link_target = LinkTarget::RSM; break;
            default: return false;
        }
        return true;
    }
    if (k == 4) { out.link_target = LinkTarget::LinkPGCN; out.jump_param1 = nnnn; return true; }
    if (k == 5) { // HTTT: H = byte6 high 6 bits, T = byte6 low 2 bits + byte7
        out.link_target = LinkTarget::LinkPTTN;
        out.jump_param1 = (uint16_t)(nnnn & 0x03FF);
        return true;
    }
    if (k == 6) { out.link_target = LinkTarget::LinkPGN;  out.jump_param1 = ll; return true; }
    if (k == 7) { out.link_target = LinkTarget::LinkCN;   out.jump_param1 = ll; return true; }
    return false;
}
// ============================================================================
// DVD-Video command decoding
// ============================================================================



static void fmt_num(char* dst, size_t dstsz, uint16_t v, bool disable_hex) {
    if (disable_hex) std::snprintf(dst, dstsz, "%u", (unsigned)v);
    else             std::snprintf(dst, dstsz, "0x%04X", (unsigned)v);
}

static void reg_name_raw(uint8_t raw, char* dst, size_t dstsz) {
    if (raw <= 0x0F) { std::snprintf(dst, dstsz, "GPRM%u", (unsigned)raw); return; }
    if (raw >= 0x80 && raw <= 0x97) { std::snprintf(dst, dstsz, "SPRM%u", (unsigned)(raw - 0x80)); return; }
    std::snprintf(dst, dstsz, "R[0x%02X]", (unsigned)raw);
}

static void format_condition(const DVD_Command& c, char* dst, size_t dstsz, bool disable_hex) {
    if (!c.has_condition) { dst[0] = '\0'; return; }
    const char* opname = "";
    switch (c.compare_op) {
        case CompareOp::BC: opname = "&";  break;
        case CompareOp::EQ: opname = "=="; break;
        case CompareOp::NE: opname = "!="; break;
        case CompareOp::GE: opname = ">="; break;
        case CompareOp::GT: opname = ">";  break;
        case CompareOp::LE: opname = "<="; break;
        case CompareOp::LT: opname = "<";  break;
        default: break;
    }
    char rx[16]; reg_name_raw(c.compare_reg_x, rx, sizeof(rx));
    if (c.compare_is_register) {
        char ry[16]; reg_name_raw(c.compare_reg_y, ry, sizeof(ry));
        std::snprintf(dst, dstsz, "if (%s %s %s) ", rx, opname, ry);
    } else {
        char kstr[16]; fmt_num(kstr, sizeof(kstr), c.compare_const, disable_hex);
        std::snprintf(dst, dstsz, "if (%s %s %s) ", rx, opname, kstr);
    }
}

static void format_link(const DVD_Command& c, char* dst, size_t dstsz) {
    switch (c.link_target) {
        case LinkTarget::LinkPGCN:
            std::snprintf(dst, dstsz, "Link PGC %u", (unsigned)c.jump_param1); break;
        case LinkTarget::LinkPTTN:
            std::snprintf(dst, dstsz, "Link PTTN 0x%04X", (unsigned)c.jump_param1); break;
        case LinkTarget::LinkPGN:
            std::snprintf(dst, dstsz, "Link PGN %u", (unsigned)c.jump_param1); break;
        case LinkTarget::LinkCN:
            std::snprintf(dst, dstsz, "Link CN %u", (unsigned)c.jump_param1); break;
        case LinkTarget::LinkGoUpPGC:
            std::snprintf(dst, dstsz, "Link GoUpPGC"); break;
        case LinkTarget::LinkTailPGC:
            std::snprintf(dst, dstsz, "Link TailPGC"); break;
        default:
            std::snprintf(dst, dstsz, "%s", link_target_name(c.link_target)); break;
    }
}

bool decode_command(const uint8_t raw[8], DVD_Command& out, bool disable_hex) {
    out = DVD_Command{};
    std::memcpy(out.raw, raw, 8);

    uint8_t b0 = raw[0], b1 = raw[1], b2 = raw[2], b3 = raw[3];
    uint8_t b4 = raw[4], b5 = raw[5], b6 = raw[6], b7 = raw[7];
    char buf[256];

    // Helper: full register decode (GPRM 0..15 = 0x00..0x0F, SPRM 0..23 = 0x80..0x97)
    auto decode_register = [](uint8_t r, bool& is_sprm, uint16_t& num) {
        if (r <= 0x0F) { is_sprm = false; num = r; return true; }
        if (r >= 0x80 && r <= 0x97) { is_sprm = true;  num = r - 0x80; return true; }
        return false;
    };
    auto reg_name = [](bool is_sprm, uint16_t num, char* dst, size_t dstsz) {
        std::snprintf(dst, dstsz, "%s%u", is_sprm ? "SPRM" : "GPRM", (unsigned)num);
    };

    // ============================================================
    // Class 0x00: NOP / GOTO / BREAK / SetTmpPML
    // ============================================================
    if (b0 == 0x00) {
        if (b1 == 0x00) { out.mnemonic = "NOP"; return true; }

        // Extract M (high nibble) and opcode (low nibble) for BREAK / SetTmpPML / GOTO
        uint8_t m = (b1 >> 4) & 0x0F;
        uint8_t op = b1 & 0x0F;

        if (op == 0x02) { // BREAK (conditional or unconditional)
            out.is_break = true;
            if (m == 0 || m == 8) {
                out.mnemonic = "BREAK"; return true;
            }
            if (!decode_compare(m, out)) {
                std::snprintf(buf, sizeof(buf), "?? (BREAK bad M=%u)", (unsigned)m);
                out.mnemonic = buf; return false;
            }
            out.compare_reg_x = b3;
            if (out.compare_is_register) out.compare_reg_y = b5;
            else out.compare_const = (uint16_t)((b4 << 8) | b5);
            char cond[128] = ""; format_condition(out, cond, sizeof(cond), disable_hex);
            std::snprintf(buf, sizeof(buf), "%sBREAK", cond);
            out.mnemonic = buf; return true;
        }
        if (op == 0x03) { // SetTmpPML (conditional or unconditional)
            out.is_set_tmp_pml = true;
            out.tmp_pml_level = b6 & 0x0F;
            out.tmp_pml_line = b7;
            if (m != 0 && m != 8) {
                if (!decode_compare(m, out)) {
                    std::snprintf(buf, sizeof(buf), "?? (SetTmpPML bad M=%u)", (unsigned)m);
                    out.mnemonic = buf; return false;
                }
                out.compare_reg_x = b3;
                if (out.compare_is_register) out.compare_reg_y = b5;
                else out.compare_const = (uint16_t)((b4 << 8) | b5);
                char cond[128] = ""; format_condition(out, cond, sizeof(cond), disable_hex);
                std::snprintf(buf, sizeof(buf), "%sSetTmpPML level %u, line %u",
                              cond, (unsigned)out.tmp_pml_level, (unsigned)out.tmp_pml_line);
                out.mnemonic = buf; return true;
            }
            std::snprintf(buf, sizeof(buf), "SetTmpPML level %u, line %u",
                          (unsigned)out.tmp_pml_level, (unsigned)out.tmp_pml_line);
            out.mnemonic = buf; return true;
        }
        if (op == 0x01) {
            out.is_goto = true;
            out.goto_line = b7;
            if (m == 0 || m == 8) {
                std::snprintf(buf, sizeof(buf), "goto line %u", (unsigned)b7);
                out.mnemonic = buf; return true;
            }
            if (!decode_compare(m, out)) {
                std::snprintf(buf, sizeof(buf), "?? (GOTO bad M=%u)", (unsigned)m);
                out.mnemonic = buf; return false;
            }
            out.compare_reg_x = b3;
            if (out.compare_is_register) out.compare_reg_y = b5;
            else out.compare_const = (uint16_t)((b4 << 8) | b5);
            // Build "if (Rn OP K) goto line N"
            const char* opname = "";
            switch (out.compare_op) {
                case CompareOp::BC: opname = "&";  break;
                case CompareOp::EQ: opname = "=="; break;
                case CompareOp::NE: opname = "!="; break;
                case CompareOp::GE: opname = ">="; break;
                case CompareOp::GT: opname = ">";  break;
                case CompareOp::LE: opname = "<="; break;
                case CompareOp::LT: opname = "<";  break;
                default: break;
            }
            char rx[16]; reg_name_raw(out.compare_reg_x, rx, sizeof(rx));
            if (out.compare_is_register) {
                char ry[16]; reg_name_raw(out.compare_reg_y, ry, sizeof(ry));
                std::snprintf(buf, sizeof(buf), "if (%s %s %s) goto line %u", rx, opname, ry, (unsigned)b7);
            } else {
                char kstr[16]; fmt_num(kstr, sizeof(kstr), out.compare_const, disable_hex);
                std::snprintf(buf, sizeof(buf), "if (%s %s %s) goto line %u", rx, opname, kstr, (unsigned)b7);
            }
            out.mnemonic = buf; return true;
        }
        std::snprintf(buf, sizeof(buf), "?? (class 0x00 opcode 0x%02X)", (unsigned)b1);
        out.mnemonic = buf; return false;
    }

    // ============================================================
    // Class 0x20: Link*
    // ============================================================
    if (b0 == 0x20) {
        uint8_t m = (b1 >> 4) & 0x0F;
        if (!decode_compare(m, out)) {
            std::snprintf(buf, sizeof(buf), "?? (link bad M=%u)", (unsigned)m);
            out.mnemonic = buf; return false;
        }
        out.compare_reg_x = b3;
        if (out.compare_is_register) out.compare_reg_y = b5;
        else out.compare_const = (uint16_t)((b4 << 8) | b5);
        uint8_t k = b1 & 0x0F;   // K is in low nibble
        uint16_t nnnn = (uint16_t)((b6 << 8) | b7);
        if (!decode_link(k, b7, nnnn, out)) {
            std::snprintf(buf, sizeof(buf), "?? (link K=%u LL=%u)", (unsigned)k, (unsigned)b7);
            out.mnemonic = buf; return false;
        }
        out.link_highlight = b6;
        // Build "if (...) Link ..." using helpers
        char cond[128] = ""; format_condition(out, cond, sizeof(cond), disable_hex);
        char lk[64]; format_link(out, lk, sizeof(lk));
        std::snprintf(buf, sizeof(buf), "%s%s", cond, lk);
        out.mnemonic = buf; return true;
    }

    // ============================================================
    // Class 0x30: Jump/Call
    // ============================================================
    if (b0 == 0x30) {
        uint8_t op = b1 & 0x0F;
        uint8_t m = (b1 >> 4) & 0x0F;
        if (!decode_compare(m, out)) {
            std::snprintf(buf, sizeof(buf), "?? (jump bad M=%u)", (unsigned)m);
            out.mnemonic = buf; return false;
        }
        if (out.has_condition) {
            out.compare_reg_x = b6;
            if (out.compare_is_register) out.compare_reg_y = b7;
            else out.compare_const = (uint16_t)((b6 << 8) | b7);
        }
        switch (op) {
            case 1: out.jump_target = JumpTarget::Exit; break;
            case 2: out.jump_target = JumpTarget::JumpTT; out.jump_param1 = b5; break;
            case 3: out.jump_target = JumpTarget::JumpVTS_TT; out.jump_param1 = b5; break;
            case 5: out.jump_target = JumpTarget::JumpVTS_PTT; out.jump_param1 = b5; out.jump_param2 = (uint16_t)((b2 << 8) | b3); break;
            case 6:
                if (b5 == 0x00) out.jump_target = JumpTarget::JumpSS_FP;
                else if ((b5 & 0xC0) == 0x40) { out.jump_target = JumpTarget::JumpSS_VMGM_menu; out.jump_param1 = b5 & 0x0F; }
                else if ((b5 & 0xC0) == 0x80) { out.jump_target = JumpTarget::JumpSS_VTSM; out.jump_param1 = b5 & 0x0F; out.jump_param2 = b4; out.jump_param3 = b3; }
                else if (b5 == 0xC0) { out.jump_target = JumpTarget::JumpSS_VMGM_pgc; out.jump_param1 = (uint16_t)((b2 << 8) | b3); }
                else { std::snprintf(buf, sizeof(buf), "?? (JumpSS b5=0x%02X)", (unsigned)b5); out.mnemonic = buf; return false; }
                break;
            case 8:
                if (b5 == 0x00) { out.jump_target = JumpTarget::CallSS_FP; out.jump_param1 = b4; }
                else if ((b5 & 0xC0) == 0x40) { out.jump_target = JumpTarget::CallSS_VMGM_menu; out.jump_param1 = b5 & 0x0F; out.jump_param2 = b4; }
                else if ((b5 & 0xC0) == 0x80) { out.jump_target = JumpTarget::CallSS_VTSM; out.jump_param1 = b5 & 0x0F; out.jump_param2 = b4; }
                else if (b5 == 0xC0) { out.jump_target = JumpTarget::CallSS_VMGM_pgc; out.jump_param1 = (uint16_t)((b2 << 8) | b3); out.jump_param2 = b4; }
                else { std::snprintf(buf, sizeof(buf), "?? (CallSS b5=0x%02X)", (unsigned)b5); out.mnemonic = buf; return false; }
                break;
            default:
                std::snprintf(buf, sizeof(buf), "?? (class 0x30 opcode 0x%02X)", (unsigned)op);
                out.mnemonic = buf; return false;
        }
        char cond[128] = ""; format_condition(out, cond, sizeof(cond), disable_hex);
        char body[256] = "";
        switch (out.jump_target) {
            case JumpTarget::Exit:
                std::snprintf(body, sizeof(body), "Exit"); break;
            case JumpTarget::JumpTT:
                std::snprintf(body, sizeof(body), "Jump VMG Title %u", (unsigned)out.jump_param1); break;
            case JumpTarget::JumpVTS_TT:
                std::snprintf(body, sizeof(body), "Jump VTS title %u", (unsigned)out.jump_param1); break;
            case JumpTarget::JumpVTS_PTT:
                std::snprintf(body, sizeof(body), "Jump VTS title %u chapter %u",
                              (unsigned)out.jump_param1, (unsigned)out.jump_param2); break;
            case JumpTarget::JumpSS_FP:
                std::snprintf(body, sizeof(body), "Jump First Play"); break;
            case JumpTarget::JumpSS_VMGM_menu:
                std::snprintf(body, sizeof(body), "Jump VMG %s menu",
                              menu_type_name((uint8_t)out.jump_param1, true)); break;
            case JumpTarget::JumpSS_VTSM:
                std::snprintf(body, sizeof(body), "Jump VTS %u menu: %s (title %u)",
                              (unsigned)out.jump_param2,
                              menu_type_name((uint8_t)out.jump_param1, false),
                              (unsigned)out.jump_param3); break;
            case JumpTarget::JumpSS_VMGM_pgc:
                std::snprintf(body, sizeof(body), "Jump VMG PGC %u", (unsigned)out.jump_param1); break;
            case JumpTarget::CallSS_FP:
                std::snprintf(body, sizeof(body), "Call First Play (resume cell %u)",
                              (unsigned)out.jump_param1); break;
            case JumpTarget::CallSS_VMGM_menu:
                std::snprintf(body, sizeof(body), "Call VMG %s menu (resume cell %u)",
                              menu_type_name((uint8_t)out.jump_param1, true),
                              (unsigned)out.jump_param2); break;
            case JumpTarget::CallSS_VTSM:
                std::snprintf(body, sizeof(body), "Call VTS menu: %s (resume cell %u)",
                              menu_type_name((uint8_t)out.jump_param1, false),
                              (unsigned)out.jump_param2); break;
            case JumpTarget::CallSS_VMGM_pgc:
                std::snprintf(body, sizeof(body), "Call VMG PGC %u (resume cell %u)",
                              (unsigned)out.jump_param1, (unsigned)out.jump_param2); break;
            default:
                std::snprintf(body, sizeof(body), "%s", jump_target_name(out.jump_target)); break;
        }
        std::snprintf(buf, sizeof(buf), "%s%s", cond, body);
        out.mnemonic = buf; return true;
    }

    // ============================================================
    // Class 0x40-0x5F: SetSTN / SetNVTMR / SetGPRMMD / SetAMXMD / SetHL_BTNN
    // ============================================================
    if (b0 >= 0x40 && b0 <= 0x5F) {
        uint8_t op = b0 & 0x0F;
        bool direct = (b0 & 0x10) != 0;

        // Shared condition (M, byte 1 high nibble) and optional link (K, low nibble).
        uint8_t m = (b1 >> 4) & 0x0F;
        uint8_t k = b1 & 0x0F;
        if (!decode_compare(m, out)) {
            std::snprintf(buf, sizeof(buf), "?? (set-class bad M=%u)", (unsigned)m);
            out.mnemonic = buf; return false;
        }
        if (out.has_condition) {
            out.compare_reg_x = b6;
            if (out.compare_is_register) out.compare_reg_y = b7;
            else out.compare_const = (uint16_t)((b6 << 8) | b7);
        }
        if (k != 0) {
            uint16_t nnnn = (uint16_t)((b6 << 8) | b7);
            if (!decode_link(k, b7, nnnn, out)) {
                std::snprintf(buf, sizeof(buf), "?? (set-class bad K=%u LL=0x%02X)",
                              (unsigned)k, (unsigned)b7);
                out.mnemonic = buf; return false;
            }
            out.link_highlight = b6;
        }

        switch (op) {
            case 0x1: { // SetSTN (0x41 indirect / 0x51 direct)
                // 41 00 00 SS PP NN 00 00   indirect (values in GPRMs)
                // 51 00 00 SS PP NN 00 00   direct (values inline)
                out.is_set_stn = true;
                out.set_stn_is_indirect = !direct;
                out.set_stn_has_audio = (b3 & 0x80) != 0;
                out.set_stn_has_subp  = (b4 & 0x80) != 0;
                out.set_stn_has_angle = (b5 & 0x80) != 0;
                out.set_stn_audio = b3 & 0x7F;
                out.set_stn_subp  = b4 & 0x7F;
                out.set_stn_angle = b5 & 0x7F;
                std::snprintf(buf, sizeof(buf), "SetSTN audio=%s%u subp=%s%u angle=%s%u",
                              out.set_stn_is_indirect ? "GPRM" : "",
                              (unsigned)out.set_stn_audio,
                              out.set_stn_is_indirect ? "GPRM" : "",
                              (unsigned)out.set_stn_subp,
                              out.set_stn_is_indirect ? "GPRM" : "",
                              (unsigned)out.set_stn_angle);
                out.mnemonic = buf; return true;
            }
            case 0x2: { // SetNVTMR (0x42 indirect / 0x52 direct)
                // 42 00 00 0T PP PP 00 00   indirect: T = GPRM for time, PPPP = PGCN
                // 52 00 TT TT PP PP 00 00   direct:   TTTT = time, PPPP = PGCN
                out.is_set_nvtmr = true;
                out.set_nvtmr_is_indirect = !direct;
                if (direct) {
                    out.set_nvtmr_time = (uint16_t)((b2 << 8) | b3);
                } else {
                    out.set_nvtmr_time = b3 & 0x0F; // GPRM index
                }
                out.set_nvtmr_pgcn = (uint16_t)((b4 << 8) | b5);
                std::snprintf(buf, sizeof(buf), "SetNVTMR time=%s%u pgcn=%u",
                              direct ? "" : "GPRM",
                              (unsigned)out.set_nvtmr_time,
                              (unsigned)out.set_nvtmr_pgcn);
                out.mnemonic = buf; return true;
            }
            case 0x3: { // SetGPRMMD (0x43 indirect / 0x53 direct)
                // 43 00 00 0S 00 RR 00 00   indirect: S = GPRM source, RR: low nibble = dest, bit7 = mode
                // 53 00 SS SS 00 RR 00 00   direct:   SSSS = value, RR: low nibble = dest, bit7 = mode
                out.is_set_gprmmd = true;
                out.set_gprmmd_is_indirect = !direct;
                out.set_gprmmd_counter_mode = (b5 & 0x80) != 0;
                out.set_gprmmd_dest = b5 & 0x0F;
                if (direct) out.set_gprmmd_src_const = (uint16_t)((b2 << 8) | b3);
                else        out.set_gprmmd_src_reg   = b3 & 0x0F;
                {
                    char vstr[16];
                    if (direct) fmt_num(vstr, sizeof(vstr), out.set_gprmmd_src_const, disable_hex);
                    else std::snprintf(vstr, sizeof(vstr), "GPRM%u", (unsigned)out.set_gprmmd_src_reg);
                    std::snprintf(buf, sizeof(buf), "SetGPRMMD GPRM%u = %s [%s]",
                                  (unsigned)out.set_gprmmd_dest, vstr,
                                  out.set_gprmmd_counter_mode ? "counter" : "register");
                }
                out.mnemonic = buf; return true;
            }
            case 0x4: { // SetAMXMD (0x44 indirect / 0x54 direct)
                out.is_set_amxmd = true;
                out.set_amxmd_is_indirect = !direct;
                if (direct) out.set_amxmd_src_const = (uint16_t)((b4 << 8) | b5);
                else        out.set_amxmd_src_reg   = b5 & 0x0F;
                {
                    char vstr[16];
                    if (direct) fmt_num(vstr, sizeof(vstr), out.set_amxmd_src_const, disable_hex);
                    else std::snprintf(vstr, sizeof(vstr), "GPRM%u", (unsigned)out.set_amxmd_src_reg);
                    std::snprintf(buf, sizeof(buf), "SetAMXMD SPRM11 = %s", vstr);
                }
                out.mnemonic = buf; return true;
            }
            case 0x6: { // SetHL_BTNN (0x46 indirect / 0x56 direct)
                out.is_set_hl_btn = true;
                out.set_hl_btn_is_indirect = !direct;
                if (direct) out.set_hl_btn_src_const = (uint16_t)((b4 << 8) | b5);
                else        out.set_hl_btn_src_reg   = b5 & 0x0F;
                {
                    char vstr[16];
                    if (direct) fmt_num(vstr, sizeof(vstr), out.set_hl_btn_src_const, disable_hex);
                    else std::snprintf(vstr, sizeof(vstr), "GPRM%u", (unsigned)out.set_hl_btn_src_reg);
                    std::snprintf(buf, sizeof(buf), "SetHL_BTNN SPRM8 = %s", vstr);
                }
                out.mnemonic = buf; return true;
            }
            default: {
                std::snprintf(buf, sizeof(buf), "Set-class 0x%02X (not decoded)", (unsigned)b0);
                out.mnemonic = buf; return false;
            }
        }
    }

    // ============================================================
    // Class 0x60-0x7F: Set (with optional link)
    // ============================================================
    if (b0 >= 0x60 && b0 <= 0x7F) {
        bool direct = (b0 & 0x10) != 0;
        uint8_t j = b0 & 0x0F;
        if (j < 1 || j > 0x0B) {
            std::snprintf(buf, sizeof(buf), "?? (Set J=0x%X)", (unsigned)j);
            out.mnemonic = buf; return false;
        }
        out.set_op = (SetOp)j;
        out.set_is_direct = direct;

        uint8_t m = (b1 >> 4) & 0x0F;
        if (!decode_compare(m, out)) {
            std::snprintf(buf, sizeof(buf), "?? (Set bad M=%u)", (unsigned)m);
            out.mnemonic = buf; return false;
        }
        if (out.has_condition) {
            // Set layout: 6J M0 XX RR 00 SS 00 YY / ... KK KK
            // Compare register X is byte 2, register Y is byte 7, constant is bytes 6&7.
            out.compare_reg_x = b2;
            if (out.compare_is_register) out.compare_reg_y = b7;
            else out.compare_const = (uint16_t)((b6 << 8) | b7);
        }

        // Destination register (b3): 0x00-0x0F = GPRM, 0x80-0x97 = SPRM
        if (!decode_register(b3, out.set_dest_is_sprm, out.set_dest_reg)) {
            std::snprintf(buf, sizeof(buf), "?? (Set bad dest reg 0x%02X)", (unsigned)b3);
            out.mnemonic = buf; return false;
        }

        if (direct) {
            out.set_src_const = (uint16_t)((b4 << 8) | b5);
        } else {
            bool src_is_sprm = false;
            uint16_t src_num = 0;
            if (!decode_register(b5, src_is_sprm, src_num)) {
                std::snprintf(buf, sizeof(buf), "?? (Set bad src reg 0x%02X)", (unsigned)b5);
                out.mnemonic = buf; return false;
            }
            out.set_src_is_sprm = src_is_sprm;
            out.set_src_reg = (uint8_t)src_num;
        }

        // Optional link: K in low nibble of b1
        uint8_t k = b1 & 0x0F;
        if (k != 0) {
            uint16_t nnnn = (uint16_t)((b6 << 8) | b7);
            if (decode_link(k, b7, nnnn, out)) {
                char cond[128] = ""; format_condition(out, cond, sizeof(cond), disable_hex);
                char dest_str[16], src_str[16];
                reg_name(out.set_dest_is_sprm, out.set_dest_reg, dest_str, sizeof(dest_str));
                if (direct) fmt_num(src_str, sizeof(src_str), out.set_src_const, disable_hex);
                else reg_name(out.set_src_is_sprm, out.set_src_reg, src_str, sizeof(src_str));
                char lk[64]; format_link(out, lk, sizeof(lk));
                std::snprintf(buf, sizeof(buf), "%sSet %s %s %s -> %s",
                              cond, dest_str, set_op_name(out.set_op), src_str, lk);
                out.mnemonic = buf; return true;
            }
        }

        char cond[128] = ""; format_condition(out, cond, sizeof(cond), disable_hex);
        char dest_str[16], src_str[16];
        reg_name(out.set_dest_is_sprm, out.set_dest_reg, dest_str, sizeof(dest_str));
        if (direct) {
            fmt_num(src_str, sizeof(src_str), out.set_src_const, disable_hex);
        } else {
            reg_name(out.set_src_is_sprm, out.set_src_reg, src_str, sizeof(src_str));
        }
        std::snprintf(buf, sizeof(buf), "%sSet %s %s %s",
                      cond, dest_str, set_op_name(out.set_op), src_str);
        out.mnemonic = buf; return true;
    }

    // ============================================================
    // Class 0x80-0xDF: SetCLnk / CSetCLnk / CSetLnk
    // ============================================================
    if (b0 >= 0x80 && b0 <= 0xDF) {
        uint8_t hi_nibble = (b0 >> 4) & 0x0F;
        uint8_t j = b0 & 0x0F;
        if (j > 0x0B) {
            std::snprintf(buf, sizeof(buf), "?? (set-link J=0x%X)", (unsigned)j);
            out.mnemonic = buf; return false;
        }
        out.set_op = (SetOp)j;

        bool direct = (hi_nibble == 0x9 || hi_nibble == 0xB || hi_nibble == 0xD);
        out.set_is_direct = direct;

        uint8_t m = (b1 >> 4) & 0x0F;
        uint8_t r = b1 & 0x0F;
        out.set_and_compare_share_register = (hi_nibble == 0x8 || hi_nibble == 0x9);
        out.set_and_compare_register = r;

        if (!decode_compare(m, out)) {
            std::snprintf(buf, sizeof(buf), "?? (set-link bad M=%u)", (unsigned)m);
            out.mnemonic = buf; return false;
        }

        uint16_t src_const = 0;
        uint8_t  src_reg = 0;
        uint8_t  cmp_x = 0, cmp_y = 0;

        if (hi_nibble == 0x8) {          // SetCLnk indirect
            src_reg = b3 & 0x0F;
            cmp_x = r; cmp_y = b5;
        } else if (hi_nibble == 0x9) {   // SetCLnk direct
            src_const = (uint16_t)((b2 << 8) | b3);
            cmp_x = r; cmp_y = b5;
        } else if (hi_nibble == 0xA) {   // CSetCLnk indirect
            src_reg = b2 & 0x0F;
            cmp_x = b3; cmp_y = b5;
        } else if (hi_nibble == 0xB) {   // CSetCLnk direct
            src_const = (uint16_t)((b2 << 8) | b3);
            cmp_x = b4; cmp_y = b5;
        } else if (hi_nibble == 0xC) {   // CSetLnk indirect
            src_reg = b2 & 0x0F;
            cmp_x = b3; cmp_y = b5;
        } else {                         // 0xD — CSetLnk direct
            src_const = (uint16_t)((b2 << 8) | b3);
            cmp_x = b4; cmp_y = b5;
        }

        if (direct) out.set_src_const = src_const;
        else { out.set_src_reg = src_reg; out.set_src_is_sprm = false; }
        out.set_dest_reg = r;
        out.set_dest_is_sprm = false;

        if (out.has_condition) {
            out.compare_reg_x = cmp_x;
            if (out.compare_is_register) {
                out.compare_reg_y = cmp_y;
            } else {
                // Indirect/direct set-link constant lives in bytes 4&5.
                out.compare_const = (uint16_t)((b4 << 8) | b5);
            }
        }

        uint16_t nnnn = (uint16_t)((b6 << 8) | b7);
        if (!decode_link(1, b7, nnnn, out)) {
            std::snprintf(buf, sizeof(buf), "?? (set-link LL=0x%02X)", (unsigned)b7);
            out.mnemonic = buf; return false;
        }
        out.link_highlight = b6;
        out.link_is_unconditional = (hi_nibble == 0xC || hi_nibble == 0xD);

        char cond[128] = ""; format_condition(out, cond, sizeof(cond), disable_hex);
        char dest[16]; reg_name_raw((uint8_t)out.set_dest_reg, dest, sizeof(dest));
        char src[16];
        if (direct) fmt_num(src, sizeof(src), out.set_src_const, disable_hex);
        else reg_name_raw((uint8_t)out.set_src_reg, src, sizeof(src));
        char lk[64]; format_link(out, lk, sizeof(lk));

        if (out.link_is_unconditional) {
            std::snprintf(buf, sizeof(buf), "%sSet %s %s %s; %s", cond, dest, set_op_name(out.set_op), src, lk);
        } else {
            std::snprintf(buf, sizeof(buf), "%sSet %s %s %s -> %s", cond, dest, set_op_name(out.set_op), src, lk);
        }
        out.mnemonic = buf; return true;
    }

    std::snprintf(buf, sizeof(buf), "?? (unknown class 0x%02X)", (unsigned)b0);
    out.mnemonic = buf; return false;
}
