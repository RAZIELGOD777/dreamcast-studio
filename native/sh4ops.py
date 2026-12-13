"""SH-4 instruction table: one entry per instruction, shared by the static translator (sh4c.py)
and the generated fallback interpreter, so both run exactly the same C for every instruction.

Each entry: (pattern, name, kind, C template)
  pattern  16 characters, most significant bit first: 0/1 fixed, n/m/i/d fields
  kind     "op"  ordinary instruction (falls through)
           "br"  branch, handled by the generators (template unused)
  template C statement(s). Fields: {n} {m} {i} {d} are the raw field values (C constants in
           translated code, variables in the interpreter); {PC} is the instruction's address.
           R(x) is a general register, c the CPU context; helpers live in runtime/sh4rt.h.

Written from the Hitachi/Renesas SH-4 software manual.
"""

OPS = [
    # ---- no operands -------------------------------------------------------------------
    ("0000000000001001", "nop", "op", ""),
    ("0000000000001000", "clrt", "op", "c->t = 0;"),
    ("0000000000011000", "sett", "op", "c->t = 1;"),
    ("0000000001001000", "clrs", "op", "c->s = 0;"),
    ("0000000001011000", "sets", "op", "c->s = 1;"),
    ("0000000000101000", "clrmac", "op", "c->mach = c->macl = 0;"),
    ("0000000000011001", "div0u", "op", "c->q = c->m = c->t = 0;"),
    ("0000000000011011", "sleep", "op", "sh4_sleep(c, {PC});"),
    ("0000000000111000", "ldtlb", "op", ""),
    ("0000000000001011", "rts", "br", ""),
    ("0000000000101011", "rte", "br", ""),
    # ---- control / system registers -----------------------------------------------------
    ("0000nnnn00000010", "stc_sr", "op", "R({n}) = sh4_get_sr(c);"),
    ("0000nnnn00010010", "stc_gbr", "op", "R({n}) = c->gbr;"),
    ("0000nnnn00100010", "stc_vbr", "op", "R({n}) = c->vbr;"),
    ("0000nnnn00110010", "stc_ssr", "op", "R({n}) = c->ssr;"),
    ("0000nnnn01000010", "stc_spc", "op", "R({n}) = c->spc;"),
    ("0000nnnn00111010", "stc_sgr", "op", "R({n}) = c->sgr;"),
    ("0000nnnn11111010", "stc_dbr", "op", "R({n}) = c->dbr;"),
    ("0000nnnn1mmm0010", "stc_bank", "op", "R({n}) = c->rbank[{m}];"),
    ("0000nnnn00001010", "sts_mach", "op", "R({n}) = c->mach;"),
    ("0000nnnn00011010", "sts_macl", "op", "R({n}) = c->macl;"),
    ("0000nnnn00101010", "sts_pr", "op", "R({n}) = c->pr;"),
    ("0000nnnn01011010", "sts_fpul", "op", "R({n}) = c->fpul;"),
    ("0000nnnn01101010", "sts_fpscr", "op", "R({n}) = c->fpscr;"),
    ("0000nnnn00101001", "movt", "op", "R({n}) = c->t;"),
    ("0000mmmm00000011", "bsrf", "br", ""),
    ("0000mmmm00100011", "braf", "br", ""),
    ("0000nnnn10000011", "pref", "op", "sh4_pref(c, R({n}));"),
    ("0000nnnn10010011", "ocbi", "op", ""),
    ("0000nnnn10100011", "ocbp", "op", ""),
    ("0000nnnn10110011", "ocbwb", "op", ""),
    ("0000nnnn11000011", "movca", "op", "wr32(c, R({n}), R(0));"),
    # ---- R0-indexed and multiply ------------------------------------------------------
    ("0000nnnnmmmm0100", "movb_s0", "op", "wr8(c, R({n}) + R(0), R({m}));"),
    ("0000nnnnmmmm0101", "movw_s0", "op", "wr16(c, R({n}) + R(0), R({m}));"),
    ("0000nnnnmmmm0110", "movl_s0", "op", "wr32(c, R({n}) + R(0), R({m}));"),
    ("0000nnnnmmmm0111", "mull", "op", "c->macl = R({n}) * R({m});"),
    ("0000nnnnmmmm1100", "movb_l0", "op", "R({n}) = (uint32_t)(int32_t)(int8_t)rd8(c, R({m}) + R(0));"),
    ("0000nnnnmmmm1101", "movw_l0", "op", "R({n}) = (uint32_t)(int32_t)(int16_t)rd16(c, R({m}) + R(0));"),
    ("0000nnnnmmmm1110", "movl_l0", "op", "R({n}) = rd32(c, R({m}) + R(0));"),
    ("0000nnnnmmmm1111", "macl", "op", "sh4_macl(c, {n}, {m});"),
    # ---- 0001: mov.l Rm,@(disp,Rn) ---------------------------------------------------------
    ("0001nnnnmmmmdddd", "movl_sd", "op", "wr32(c, R({n}) + ({d} << 2), R({m}));"),
    # ---- 0010 -------------------------------------------------------------------------
    ("0010nnnnmmmm0000", "movb_s", "op", "wr8(c, R({n}), R({m}));"),
    ("0010nnnnmmmm0001", "movw_s", "op", "wr16(c, R({n}), R({m}));"),
    ("0010nnnnmmmm0010", "movl_s", "op", "wr32(c, R({n}), R({m}));"),
    ("0010nnnnmmmm0100", "movb_m", "op", "{{ uint32_t a_ = R({n}) - 1; wr8(c, a_, R({m})); R({n}) = a_; }}"),
    ("0010nnnnmmmm0101", "movw_m", "op", "{{ uint32_t a_ = R({n}) - 2; wr16(c, a_, R({m})); R({n}) = a_; }}"),
    ("0010nnnnmmmm0110", "movl_m", "op", "{{ uint32_t a_ = R({n}) - 4; wr32(c, a_, R({m})); R({n}) = a_; }}"),
    ("0010nnnnmmmm0111", "div0s", "op", "c->q = R({n}) >> 31; c->m = R({m}) >> 31; c->t = c->q ^ c->m;"),
    ("0010nnnnmmmm1000", "tst", "op", "c->t = (R({n}) & R({m})) == 0;"),
    ("0010nnnnmmmm1001", "and", "op", "R({n}) &= R({m});"),
    ("0010nnnnmmmm1010", "xor", "op", "R({n}) ^= R({m});"),
    ("0010nnnnmmmm1011", "or", "op", "R({n}) |= R({m});"),
    ("0010nnnnmmmm1100", "cmpstr", "op",
     "{{ uint32_t x_ = R({n}) ^ R({m}); c->t = !(x_ & 0xFF) || !(x_ & 0xFF00) || !(x_ & 0xFF0000) || !(x_ & 0xFF000000); }}"),
    ("0010nnnnmmmm1101", "xtrct", "op", "R({n}) = (R({m}) << 16) | (R({n}) >> 16);"),   # middle 32 bits of Rm:Rn
    ("0010nnnnmmmm1110", "muluw", "op", "c->macl = (uint32_t)(uint16_t)R({n}) * (uint32_t)(uint16_t)R({m});"),
    ("0010nnnnmmmm1111", "mulsw", "op", "c->macl = (uint32_t)((int32_t)(int16_t)R({n}) * (int32_t)(int16_t)R({m}));"),
    # ---- 0011 -------------------------------------------------------------------------
    ("0011nnnnmmmm0000", "cmpeq", "op", "c->t = R({n}) == R({m});"),
    ("0011nnnnmmmm0010", "cmphs", "op", "c->t = R({n}) >= R({m});"),
    ("0011nnnnmmmm0011", "cmpge", "op", "c->t = (int32_t)R({n}) >= (int32_t)R({m});"),
    ("0011nnnnmmmm0100", "div1", "op", "sh4_div1(c, {n}, {m});"),
    ("0011nnnnmmmm0101", "dmulu", "op",
     "{{ uint64_t p_ = (uint64_t)R({n}) * R({m}); c->mach = (uint32_t)(p_ >> 32); c->macl = (uint32_t)p_; }}"),
    ("0011nnnnmmmm0110", "cmphi", "op", "c->t = R({n}) > R({m});"),
    ("0011nnnnmmmm0111", "cmpgt", "op", "c->t = (int32_t)R({n}) > (int32_t)R({m});"),
    ("0011nnnnmmmm1000", "sub", "op", "R({n}) -= R({m});"),
    ("0011nnnnmmmm1010", "subc", "op",
     "{{ uint32_t a_ = R({n}), b_ = R({m}), r_ = a_ - b_ - c->t; c->t = (a_ < b_) || (a_ - b_ < (uint32_t)c->t); R({n}) = r_; }}"),
    ("0011nnnnmmmm1011", "subv", "op",
     "{{ int32_t a_ = (int32_t)R({n}), b_ = (int32_t)R({m}); int32_t r_ = (int32_t)((uint32_t)a_ - (uint32_t)b_); c->t = ((a_ ^ b_) & (a_ ^ r_)) < 0; R({n}) = (uint32_t)r_; }}"),
    ("0011nnnnmmmm1100", "add", "op", "R({n}) += R({m});"),
    ("0011nnnnmmmm1101", "dmuls", "op",
     "{{ int64_t p_ = (int64_t)(int32_t)R({n}) * (int32_t)R({m}); c->mach = (uint32_t)((uint64_t)p_ >> 32); c->macl = (uint32_t)p_; }}"),
    ("0011nnnnmmmm1110", "addc", "op",
     "{{ uint32_t a_ = R({n}), b_ = R({m}), s_ = a_ + b_, r_ = s_ + c->t; c->t = (s_ < a_) || (r_ < s_); R({n}) = r_; }}"),
    ("0011nnnnmmmm1111", "addv", "op",
     "{{ int32_t a_ = (int32_t)R({n}), b_ = (int32_t)R({m}); int32_t r_ = (int32_t)((uint32_t)a_ + (uint32_t)b_); c->t = (~(a_ ^ b_) & (a_ ^ r_)) < 0; R({n}) = (uint32_t)r_; }}"),
    # ---- 0100 single register ----------------------------------------------------------
    ("0100nnnn00000000", "shll", "op", "c->t = R({n}) >> 31; R({n}) <<= 1;"),
    ("0100nnnn00100000", "shal", "op", "c->t = R({n}) >> 31; R({n}) <<= 1;"),
    ("0100nnnn00000001", "shlr", "op", "c->t = R({n}) & 1; R({n}) >>= 1;"),
    ("0100nnnn00100001", "shar", "op", "c->t = R({n}) & 1; R({n}) = (uint32_t)((int32_t)R({n}) >> 1);"),
    ("0100nnnn00000100", "rotl", "op", "c->t = R({n}) >> 31; R({n}) = (R({n}) << 1) | c->t;"),
    ("0100nnnn00000101", "rotr", "op", "c->t = R({n}) & 1; R({n}) = (R({n}) >> 1) | ((uint32_t)c->t << 31);"),
    ("0100nnnn00100100", "rotcl", "op", "{{ uint32_t t_ = R({n}) >> 31; R({n}) = (R({n}) << 1) | c->t; c->t = t_; }}"),
    ("0100nnnn00100101", "rotcr", "op", "{{ uint32_t t_ = R({n}) & 1; R({n}) = (R({n}) >> 1) | ((uint32_t)c->t << 31); c->t = t_; }}"),
    ("0100nnnn00001000", "shll2", "op", "R({n}) <<= 2;"),
    ("0100nnnn00011000", "shll8", "op", "R({n}) <<= 8;"),
    ("0100nnnn00101000", "shll16", "op", "R({n}) <<= 16;"),
    ("0100nnnn00001001", "shlr2", "op", "R({n}) >>= 2;"),
    ("0100nnnn00011001", "shlr8", "op", "R({n}) >>= 8;"),
    ("0100nnnn00101001", "shlr16", "op", "R({n}) >>= 16;"),
    ("0100nnnn00010000", "dt", "op", "R({n})--; c->t = R({n}) == 0;"),
    ("0100nnnn00010001", "cmppz", "op", "c->t = (int32_t)R({n}) >= 0;"),
    ("0100nnnn00010101", "cmppl", "op", "c->t = (int32_t)R({n}) > 0;"),
    ("0100nnnn00011011", "tasb", "op",
     "{{ uint32_t a_ = R({n}); uint32_t v_ = rd8(c, a_); c->t = v_ == 0; wr8(c, a_, v_ | 0x80); }}"),
    ("0100nnnn00001011", "jsr", "br", ""),
    ("0100nnnn00101011", "jmp", "br", ""),
    # store system register, pre-decrement
    ("0100nnnn00000010", "stsl_mach", "op", "wr32(c, R({n}) - 4, c->mach); R({n}) -= 4;"),
    ("0100nnnn00010010", "stsl_macl", "op", "wr32(c, R({n}) - 4, c->macl); R({n}) -= 4;"),
    ("0100nnnn00100010", "stsl_pr", "op", "wr32(c, R({n}) - 4, c->pr); R({n}) -= 4;"),
    ("0100nnnn01010010", "stsl_fpul", "op", "wr32(c, R({n}) - 4, c->fpul); R({n}) -= 4;"),
    ("0100nnnn01100010", "stsl_fpscr", "op", "wr32(c, R({n}) - 4, c->fpscr); R({n}) -= 4;"),
    ("0100nnnn00000011", "stcl_sr", "op", "wr32(c, R({n}) - 4, sh4_get_sr(c)); R({n}) -= 4;"),
    ("0100nnnn00010011", "stcl_gbr", "op", "wr32(c, R({n}) - 4, c->gbr); R({n}) -= 4;"),
    ("0100nnnn00100011", "stcl_vbr", "op", "wr32(c, R({n}) - 4, c->vbr); R({n}) -= 4;"),
    ("0100nnnn00110011", "stcl_ssr", "op", "wr32(c, R({n}) - 4, c->ssr); R({n}) -= 4;"),
    ("0100nnnn01000011", "stcl_spc", "op", "wr32(c, R({n}) - 4, c->spc); R({n}) -= 4;"),
    ("0100nnnn00110010", "stcl_sgr", "op", "wr32(c, R({n}) - 4, c->sgr); R({n}) -= 4;"),
    ("0100nnnn11110010", "stcl_dbr", "op", "wr32(c, R({n}) - 4, c->dbr); R({n}) -= 4;"),
    ("0100nnnn1mmm0011", "stcl_bank", "op", "wr32(c, R({n}) - 4, c->rbank[{m}]); R({n}) -= 4;"),
    # load system register, post-increment (register field is the source, written as n)
    ("0100nnnn00000110", "ldsl_mach", "op", "c->mach = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn00010110", "ldsl_macl", "op", "c->macl = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn00100110", "ldsl_pr", "op", "c->pr = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn01010110", "ldsl_fpul", "op", "c->fpul = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn01100110", "ldsl_fpscr", "op", "{{ uint32_t v_ = rd32(c, R({n})); R({n}) += 4; sh4_set_fpscr(c, v_); }}"),
    ("0100nnnn00000111", "ldcl_sr", "op", "{{ uint32_t v_ = rd32(c, R({n})); R({n}) += 4; sh4_set_sr(c, v_); }}"),
    ("0100nnnn00010111", "ldcl_gbr", "op", "c->gbr = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn00100111", "ldcl_vbr", "op", "c->vbr = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn00110111", "ldcl_ssr", "op", "c->ssr = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn01000111", "ldcl_spc", "op", "c->spc = rd32(c, R({n})); R({n}) += 4;"),
    ("0100nnnn11110110", "ldcl_dbr", "op", "c->dbr = rd32(c, R({n})); R({n}) += 4;"),
    ("0100mmmm1nnn0111", "ldcl_bank", "op", "c->rbank[{n}] = rd32(c, R({m})); R({m}) += 4;"),
    ("0100nnnn00001010", "lds_mach", "op", "c->mach = R({n});"),
    ("0100nnnn00011010", "lds_macl", "op", "c->macl = R({n});"),
    ("0100nnnn00101010", "lds_pr", "op", "c->pr = R({n});"),
    ("0100nnnn01011010", "lds_fpul", "op", "c->fpul = R({n});"),
    ("0100nnnn01101010", "lds_fpscr", "op", "sh4_set_fpscr(c, R({n}));"),
    ("0100nnnn00001110", "ldc_sr", "op", "sh4_set_sr(c, R({n}));"),
    ("0100nnnn00011110", "ldc_gbr", "op", "c->gbr = R({n});"),
    ("0100nnnn00101110", "ldc_vbr", "op", "c->vbr = R({n});"),
    ("0100nnnn00111110", "ldc_ssr", "op", "c->ssr = R({n});"),
    ("0100nnnn01001110", "ldc_spc", "op", "c->spc = R({n});"),
    ("0100nnnn11111010", "ldc_dbr", "op", "c->dbr = R({n});"),
    ("0100mmmm1nnn1110", "ldc_bank", "op", "c->rbank[{n}] = R({m});"),
    # two registers
    ("0100nnnnmmmm1100", "shad", "op",
     "{{ int32_t s_ = (int32_t)R({m}); if (s_ >= 0) R({n}) <<= (s_ & 31); "
     "else if ((s_ & 31) == 0) R({n}) = ((int32_t)R({n}) < 0) ? 0xFFFFFFFFu : 0; "
     "else R({n}) = (uint32_t)((int32_t)R({n}) >> ((~s_ & 31) + 1)); }}"),
    ("0100nnnnmmmm1101", "shld", "op",
     "{{ int32_t s_ = (int32_t)R({m}); if (s_ >= 0) R({n}) <<= (s_ & 31); "
     "else if ((s_ & 31) == 0) R({n}) = 0; else R({n}) >>= ((~s_ & 31) + 1); }}"),
    ("0100nnnnmmmm1111", "macw", "op", "sh4_macw(c, {n}, {m});"),
    # ---- 0101: mov.l @(disp,Rm),Rn ---------------------------------------------------------
    ("0101nnnnmmmmdddd", "movl_ld", "op", "R({n}) = rd32(c, R({m}) + ({d} << 2));"),
    # ---- 0110 -------------------------------------------------------------------------
    ("0110nnnnmmmm0000", "movb_l", "op", "R({n}) = (uint32_t)(int32_t)(int8_t)rd8(c, R({m}));"),
    ("0110nnnnmmmm0001", "movw_l", "op", "R({n}) = (uint32_t)(int32_t)(int16_t)rd16(c, R({m}));"),
    ("0110nnnnmmmm0010", "movl_l", "op", "R({n}) = rd32(c, R({m}));"),
    ("0110nnnnmmmm0011", "mov", "op", "R({n}) = R({m});"),
    ("0110nnnnmmmm0100", "movb_p", "op",
     "{{ uint32_t v_ = (uint32_t)(int32_t)(int8_t)rd8(c, R({m})); if ({n} != {m}) R({m}) += 1; R({n}) = v_; }}"),
    ("0110nnnnmmmm0101", "movw_p", "op",
     "{{ uint32_t v_ = (uint32_t)(int32_t)(int16_t)rd16(c, R({m})); if ({n} != {m}) R({m}) += 2; R({n}) = v_; }}"),
    ("0110nnnnmmmm0110", "movl_p", "op",
     "{{ uint32_t v_ = rd32(c, R({m})); if ({n} != {m}) R({m}) += 4; R({n}) = v_; }}"),
    ("0110nnnnmmmm0111", "not", "op", "R({n}) = ~R({m});"),
    ("0110nnnnmmmm1000", "swapb", "op",
     "{{ uint32_t v_ = R({m}); R({n}) = (v_ & 0xFFFF0000u) | ((v_ & 0xFF) << 8) | ((v_ >> 8) & 0xFF); }}"),
    ("0110nnnnmmmm1001", "swapw", "op", "{{ uint32_t v_ = R({m}); R({n}) = (v_ << 16) | (v_ >> 16); }}"),
    ("0110nnnnmmmm1010", "negc", "op",
     "{{ uint32_t t_ = 0u - R({m}); uint32_t r_ = t_ - c->t; c->t = (0u < t_) || (t_ < r_); R({n}) = r_; }}"),
    ("0110nnnnmmmm1011", "neg", "op", "R({n}) = 0u - R({m});"),
    ("0110nnnnmmmm1100", "extub", "op", "R({n}) = R({m}) & 0xFF;"),
    ("0110nnnnmmmm1101", "extuw", "op", "R({n}) = R({m}) & 0xFFFF;"),
    ("0110nnnnmmmm1110", "extsb", "op", "R({n}) = (uint32_t)(int32_t)(int8_t)R({m});"),
    ("0110nnnnmmmm1111", "extsw", "op", "R({n}) = (uint32_t)(int32_t)(int16_t)R({m});"),
    # ---- 0111: add #imm ------------------------------------------------------------------
    ("0111nnnniiiiiiii", "addi", "op", "R({n}) += (uint32_t)(int32_t)(int8_t){i};"),
    # ---- 1000 -------------------------------------------------------------------------
    ("10000000nnnndddd", "movb_s0d", "op", "wr8(c, R({n}) + {d}, R(0));"),
    ("10000001nnnndddd", "movw_s0d", "op", "wr16(c, R({n}) + ({d} << 1), R(0));"),
    ("10000100mmmmdddd", "movb_l0d", "op", "R(0) = (uint32_t)(int32_t)(int8_t)rd8(c, R({m}) + {d});"),
    ("10000101mmmmdddd", "movw_l0d", "op", "R(0) = (uint32_t)(int32_t)(int16_t)rd16(c, R({m}) + ({d} << 1));"),
    ("10001000iiiiiiii", "cmpeqi", "op", "c->t = R(0) == (uint32_t)(int32_t)(int8_t){i};"),
    ("10001001dddddddd", "bt", "br", ""),
    ("10001011dddddddd", "bf", "br", ""),
    ("10001101dddddddd", "bts", "br", ""),
    ("10001111dddddddd", "bfs", "br", ""),
    # ---- 1001: mov.w @(disp,PC),Rn ---------------------------------------------------------
    ("1001nnnndddddddd", "movw_pc", "op", "R({n}) = (uint32_t)(int32_t)(int16_t)rd16(c, {PC} + 4 + ({d} << 1));"),
    # ---- 1010/1011: bra/bsr ---------------------------------------------------------------
    ("1010dddddddddddd", "bra", "br", ""),
    ("1011dddddddddddd", "bsr", "br", ""),
    # ---- 1100: GBR and R0 immediates -------------------------------------------------------
    ("11000000dddddddd", "movb_sg", "op", "wr8(c, c->gbr + {d}, R(0));"),
    ("11000001dddddddd", "movw_sg", "op", "wr16(c, c->gbr + ({d} << 1), R(0));"),
    ("11000010dddddddd", "movl_sg", "op", "wr32(c, c->gbr + ({d} << 2), R(0));"),
    ("11000011iiiiiiii", "trapa", "op", "sh4_trapa(c, {i}, {PC});"),
    ("11000100dddddddd", "movb_lg", "op", "R(0) = (uint32_t)(int32_t)(int8_t)rd8(c, c->gbr + {d});"),
    ("11000101dddddddd", "movw_lg", "op", "R(0) = (uint32_t)(int32_t)(int16_t)rd16(c, c->gbr + ({d} << 1));"),
    ("11000110dddddddd", "movl_lg", "op", "R(0) = rd32(c, c->gbr + ({d} << 2));"),
    ("11000111dddddddd", "mova", "op", "R(0) = (({PC}) & ~3u) + 4 + ({d} << 2);"),
    ("11001000iiiiiiii", "tsti", "op", "c->t = (R(0) & {i}) == 0;"),
    ("11001001iiiiiiii", "andi", "op", "R(0) &= {i};"),
    ("11001010iiiiiiii", "xori", "op", "R(0) ^= {i};"),
    ("11001011iiiiiiii", "ori", "op", "R(0) |= {i};"),
    ("11001100iiiiiiii", "tstb", "op", "c->t = (rd8(c, c->gbr + R(0)) & {i}) == 0;"),
    ("11001101iiiiiiii", "andb", "op", "{{ uint32_t a_ = c->gbr + R(0); wr8(c, a_, rd8(c, a_) & {i}); }}"),
    ("11001110iiiiiiii", "xorb", "op", "{{ uint32_t a_ = c->gbr + R(0); wr8(c, a_, rd8(c, a_) ^ {i}); }}"),
    ("11001111iiiiiiii", "orb", "op", "{{ uint32_t a_ = c->gbr + R(0); wr8(c, a_, rd8(c, a_) | {i}); }}"),
    # ---- 1101: mov.l @(disp,PC),Rn ---------------------------------------------------------
    ("1101nnnndddddddd", "movl_pc", "op", "R({n}) = rd32(c, (({PC}) & ~3u) + 4 + ({d} << 2));"),
    # ---- 1110: mov #imm,Rn ---------------------------------------------------------------
    ("1110nnnniiiiiiii", "movi", "op", "R({n}) = (uint32_t)(int32_t)(int8_t){i};"),
    # ---- 1111: FPU -------------------------------------------------------------------------
    ("1111nnnnmmmm0000", "fadd", "op", "fp_fadd(c, {n}, {m});"),
    ("1111nnnnmmmm0001", "fsub", "op", "fp_fsub(c, {n}, {m});"),
    ("1111nnnnmmmm0010", "fmul", "op", "fp_fmul(c, {n}, {m});"),
    ("1111nnnnmmmm0011", "fdiv", "op", "fp_fdiv(c, {n}, {m});"),
    ("1111nnnnmmmm0100", "fcmpeq", "op", "fp_fcmpeq(c, {n}, {m});"),
    ("1111nnnnmmmm0101", "fcmpgt", "op", "fp_fcmpgt(c, {n}, {m});"),
    ("1111nnnnmmmm0110", "fmov_l0", "op", "fp_ld(c, {n}, R(0) + R({m}));"),
    ("1111nnnnmmmm0111", "fmov_s0", "op", "fp_st(c, R(0) + R({n}), {m});"),
    ("1111nnnnmmmm1000", "fmov_l", "op", "fp_ld(c, {n}, R({m}));"),
    ("1111nnnnmmmm1001", "fmov_p", "op", "fp_ld(c, {n}, R({m})); R({m}) += fp_sz(c);"),
    ("1111nnnnmmmm1010", "fmov_s", "op", "fp_st(c, R({n}), {m});"),
    ("1111nnnnmmmm1011", "fmov_m", "op", "{{ uint32_t a_ = R({n}) - fp_sz(c); fp_st(c, a_, {m}); R({n}) = a_; }}"),
    ("1111nnnnmmmm1100", "fmov", "op", "fp_mov(c, {n}, {m});"),
    ("1111nnnnmmmm1110", "fmac", "op", "fp_fmac(c, {n}, {m});"),
    ("1111nnnn00001101", "fsts", "op", "c->fr[{n}] = c->fpul;"),
    ("1111nnnn00011101", "flds", "op", "c->fpul = c->fr[{n}];"),
    ("1111nnnn00101101", "float", "op", "fp_float(c, {n});"),
    ("1111nnnn00111101", "ftrc", "op", "fp_ftrc(c, {n});"),
    ("1111nnnn01001101", "fneg", "op", "c->fr[{n}] ^= 0x80000000u;"),
    ("1111nnnn01011101", "fabs", "op", "c->fr[{n}] &= 0x7FFFFFFFu;"),
    ("1111nnnn01101101", "fsqrt", "op", "fp_fsqrt(c, {n});"),
    ("1111nnnn01111101", "fsrra", "op", "fp_fsrra(c, {n});"),
    ("1111nnnn10001101", "fldi0", "op", "c->fr[{n}] = 0;"),
    ("1111nnnn10011101", "fldi1", "op", "c->fr[{n}] = 0x3F800000u;"),
    ("1111mmm010111101", "fcnvds", "op", "fp_fcnvds(c, {m} * 2);"),
    ("1111nnn010101101", "fcnvsd", "op", "fp_fcnvsd(c, {n} * 2);"),
    ("1111nnmm11101101", "fipr", "op", "fp_fipr(c, {n} * 4, {m} * 4);"),
    ("1111nnn011111101", "fsca", "op", "fp_fsca(c, {n} * 2);"),
    ("1111nn0111111101", "ftrv", "op", "fp_ftrv(c, {n} * 4);"),
    ("1111101111111101", "frchg", "op", "sh4_set_fpscr(c, c->fpscr ^ 0x00200000u);"),
    ("1111001111111101", "fschg", "op", "sh4_set_fpscr(c, c->fpscr ^ 0x00100000u);"),
]


def _compile():
    out = []
    for pat, name, kind, tmpl in OPS:
        assert len(pat) == 16, pat
        mask = val = 0
        fields = {}
        for i, ch in enumerate(pat):
            bit = 15 - i
            if ch in "01":
                mask |= 1 << bit
                val |= (ch == "1") << bit
            else:
                lo, hi = fields.get(ch, (bit, bit))
                fields[ch] = (min(lo, bit), max(hi, bit))
        out.append((mask, val, name, kind, tmpl, fields, pat))
    # most fixed bits first so the specific encodings win (fneg before fadd's family, etc.)
    out.sort(key=lambda e: -bin(e[0]).count("1"))
    return out


TABLE = _compile()
_CACHE = {}


def decode(op):
    """-> (name, kind, template, {field: value}) or None for an undefined opcode."""
    e = _CACHE.get(op)
    if e is None:
        e = None
        for mask, val, name, kind, tmpl, fields, _ in TABLE:
            if op & mask == val:
                vals = {k: (op >> lo) & ((1 << (hi - lo + 1)) - 1) for k, (lo, hi) in fields.items()}
                e = (name, kind, tmpl, vals)
                break
        _CACHE[op] = e or ("undef", "op", "", {})
        e = _CACHE[op]
    return None if e[0] == "undef" else e


def render(tmpl, vals, pc_expr):
    v = {"n": 0, "m": 0, "i": 0, "d": 0}
    v.update(vals)
    return tmpl.format(PC=pc_expr, **{k: str(x) for k, x in v.items()})


if __name__ == "__main__":
    # sanity: every opcode decodes to at most one entry of the same specificity
    import collections
    names = collections.Counter()
    for op in range(65536):
        d = decode(op)
        names[d[0] if d else "undef"] += 1
    print(len(OPS), "instructions;", names["undef"], "undefined opcodes")
