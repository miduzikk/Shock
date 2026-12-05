#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "parser.h"

enum class DVD_Domain {
    FirstPlay,  // First Play Chain (FPC)
    VMGM,       // manager global menu
    VTSM,       // title set local menu
    VTST        // title set title (video)
};

// ============================================================================
// DVD-Video navigation commands
// ============================================================================

enum class CompareOp { BC, EQ, NE, GE, GT, LE, LT, NONE };
enum class SetOp { NONE, MOV, SWP, ADD, SUB, MUL, DIV, MOD, RND, AND, OR, XOR };
enum class LinkTarget {
    NONE,
    LinkNoLink, LinkTopCell, LinkNextCell, LinkPrevCell,
    LinkTopPG, LinkNextPG, LinkPrevPG,
    LinkTopPGC, LinkNextPGC, LinkPrevPGC, LinkGoUpPGC, LinkTailPGC,
    RSM,
    LinkPGCN, LinkPTTN, LinkPGN, LinkCN
};
enum class JumpTarget {
    NONE,
    Exit, JumpTT, JumpVTS_TT, JumpVTS_PTT,
    JumpSS_FP, JumpSS_VMGM_menu, JumpSS_VTSM, JumpSS_VMGM_pgc,
    CallSS_FP, CallSS_VMGM_menu, CallSS_VTSM, CallSS_VMGM_pgc
};

struct DVD_Command {
    uint8_t raw[8];
    std::string mnemonic;

    // Condition
    bool has_condition = false;
    CompareOp compare_op = CompareOp::NONE;
    bool compare_is_register = false;
    uint8_t compare_reg_x = 0;
    uint8_t compare_reg_y = 0;
    uint16_t compare_const = 0;

    // Jump/Call
    JumpTarget jump_target = JumpTarget::NONE;
    uint16_t jump_param1 = 0;
    uint16_t jump_param2 = 0;
    uint8_t  jump_param3 = 0;

    // Link
    LinkTarget link_target = LinkTarget::NONE;
    uint8_t link_highlight = 0;

    // Set
    SetOp set_op = SetOp::NONE;
    bool set_is_direct = false;
    bool set_dest_is_sprm = false;
    uint16_t set_dest_reg = 0;
    bool set_src_is_sprm = false;
    uint8_t set_src_reg = 0;
    uint16_t set_src_const = 0;

    // GOTO / BREAK / SetTmpPML
    bool is_goto = false;
    uint8_t goto_line = 0;
    bool is_break = false;
    bool is_set_tmp_pml = false;
    uint8_t tmp_pml_level = 0;
    uint8_t tmp_pml_line = 0;

    // SetSTN
    bool is_set_stn = false;
    bool set_stn_is_indirect = false;
    bool set_stn_has_audio = false;
    bool set_stn_has_subp = false;
    bool set_stn_has_angle = false;
    uint8_t set_stn_audio = 0;
    uint8_t set_stn_subp = 0;
    uint8_t set_stn_angle = 0;

    // SetNVTMR
    bool is_set_nvtmr = false;
    bool set_nvtmr_is_indirect = false;
    uint16_t set_nvtmr_time = 0;
    uint16_t set_nvtmr_pgcn = 0;

    // SetGPRMMD
    bool is_set_gprmmd = false;
    bool set_gprmmd_is_indirect = false;
    bool set_gprmmd_counter_mode = false;
    uint8_t set_gprmmd_dest = 0;
    uint8_t set_gprmmd_src_reg = 0;
    uint16_t set_gprmmd_src_const = 0;

    // SetAMXMD
    bool is_set_amxmd = false;
    bool set_amxmd_is_indirect = false;
    uint8_t set_amxmd_src_reg = 0;
    uint16_t set_amxmd_src_const = 0;

    // SetHL_BTNN
    bool is_set_hl_btn = false;
    bool set_hl_btn_is_indirect = false;
    uint8_t set_hl_btn_src_reg = 0;
    uint16_t set_hl_btn_src_const = 0;

    // SetCLnk / CSetCLnk / CSetLnk
    bool set_and_compare_share_register = false;
    uint8_t set_and_compare_register = 0;
    int  set_link_class = 0;
    bool link_is_unconditional = false;
};

enum class VM_Action {
    None,
    Nop,
    GotoLine,
    Break,
    Link,
    Jump,
    Call,
    Exit,
    SetTmpPML
};

// Outcome of executing a single navigation command.
struct VM_ExecResult {
    bool valid = false;          // command decoded
    bool condition_met = true;   // compare result (true when no compare)
    bool executed = false;       // action actually performed
    VM_Action action = VM_Action::None;

    uint8_t goto_line = 0;
    LinkTarget link_target = LinkTarget::NONE;
    JumpTarget jump_target = JumpTarget::NONE;
    uint16_t param1 = 0;
    uint16_t param2 = 0;
    uint8_t  param3 = 0;
    uint8_t  highlight = 0;
    uint8_t  pml_level = 0;
    std::string mnemonic;
};

class DVD_VM {
public:
    uint16_t GPRM[16];
    uint16_t SPRM[24];
    bool     gprm_counter_mode[16];

    DVD_Domain current_domain;
    uint32_t program_counter;
    bool is_running;

    DVD_VM();
    void reset();
    void init_system_registers();

    // Execute a single 8-byte navigation command.
    VM_ExecResult execute_instruction(const uint8_t* instr_8_bytes);

    // Execute a command group (pre/post/cell) starting at start_line.
    // Stops on BREAK, a navigation action, or an invalid command; follows GOTO.
    VM_ExecResult execute_list(const std::vector<PGC_Command>& commands,
                               size_t start_line = 0);

    // Register helpers (raw codes: 0x00-0x0F = GPRM, 0x80-0x97 = SPRM).
    uint16_t get_register(bool is_sprm, uint16_t num) const;
    void     set_register(bool is_sprm, uint16_t num, uint16_t value);
    uint16_t get_register_raw(uint8_t raw_code) const;

    bool evaluate_condition(const DVD_Command& cmd) const;

    bool load_sprm_config(const std::string& path);
    bool save_sprm_config(const std::string& path) const;
    void reset_sprm_defaults();
};

bool decode_command(const uint8_t raw[8], DVD_Command& out, bool disable_hex = false);
// SPRM2 (SPSTN): returns true when the subpicture stream should be rendered.
// bit6 of SPRM2 is the "display" flag; 62 = none, 63 = forced.
bool subpicture_display_enabled(uint16_t spstn);
const char* compare_op_name(CompareOp op);
const char* set_op_name(SetOp op);
const char* link_target_name(LinkTarget t);
const char* jump_target_name(JumpTarget t);
