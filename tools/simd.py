"""Emit the SSE2 operand forms in the pinned PFLib build as portable C11."""
from capstone import x86

# Each spelling maps to the lane type, number of lanes written, and operator.
BINARY = {
    "addsd": ("f64", 1, "+"),
    "subsd": ("f64", 1, "-"),
    "mulsd": ("f64", 1, "*"),
    "divsd": ("f64", 1, "/"),
    "addpd": ("f64", 2, "+"),
    "subpd": ("f64", 2, "-"),
    "mulpd": ("f64", 2, "*"),
    "andpd": ("u64", 2, "&"),
    "orpd": ("u64", 2, "|"),
    "xorpd": ("u64", 2, "^"),
    "pand": ("u64", 2, "&"),
    "pxor": ("u64", 2, "^"),
    "paddq": ("u64", 2, "+"),
    "psubq": ("u64", 2, "-"),
    "psubd": ("u32", 4, "-"),
}


def register(op):
    if op.type != x86.X86_OP_REG or not x86.X86_REG_XMM0 <= op.reg <= x86.X86_REG_XMM7:
        raise ValueError("expected XMM register")
    return f"ctx->xmm[{op.reg - x86.X86_REG_XMM0}]"


# --- MMX / XMM addressing -------------------------------------------------

def _is_mm(op):
    return op.type == x86.X86_OP_REG and x86.X86_REG_MM0 <= op.reg <= x86.X86_REG_MM7


def _is_xmm(op):
    return op.type == x86.X86_OP_REG and x86.X86_REG_XMM0 <= op.reg <= x86.X86_REG_XMM7


def _reg_bytes(op):
    return 8 if _is_mm(op) else 16


_GPR32 = {
    x86.X86_REG_EAX: "eax", x86.X86_REG_EBX: "ebx", x86.X86_REG_ECX: "ecx",
    x86.X86_REG_EDX: "edx", x86.X86_REG_ESI: "esi", x86.X86_REG_EDI: "edi",
    x86.X86_REG_EBP: "ebp", x86.X86_REG_ESP: "esp",
}


def _addr(lifter, op):
    if _is_mm(op):
        return f"&ctx->mm[{op.reg - x86.X86_REG_MM0}]"
    if _is_xmm(op):
        return f"&ctx->xmm[{op.reg - x86.X86_REG_XMM0}]"
    if op.type == x86.X86_OP_REG and op.reg in _GPR32:
        return f"&ctx->{_GPR32[op.reg]}"
    if op.type == x86.X86_OP_MEM:
        return f"(ctx->mem + {lifter.mem_ea(op)})"
    raise ValueError(f"unsupported SIMD operand type {op.type}")


def _width(dst, src):
    if _is_mm(dst) or _is_mm(src):
        return 8
    if _is_xmm(dst) or _is_xmm(src):
        return 16
    return 8


_PACKED_BIN = {
    "pand": "simd_pand", "pandn": "simd_pandn", "por": "simd_por", "pxor": "simd_pxor",
    "paddb": "simd_paddb", "paddw": "simd_paddw", "paddd": "simd_paddd", "paddq": "simd_paddq",
    "psubb": "simd_psubb", "psubw": "simd_psubw", "psubd": "simd_psubd", "psubq": "simd_psubq",
    "pmullw": "simd_pmullw", "pmulhw": "simd_pmulhw", "pmaddwd": "simd_pmaddwd",
    "pcmpeqb": "simd_pcmpeqb", "pcmpgtw": "simd_pcmpgtw",
    "packssdw": "simd_packssdw", "packuswb": "simd_packuswb",
    "addps": "simd_addps", "mulps": "simd_mulps",
    "pfadd": "simd_pfadd", "pfmul": "simd_pfmul",
}

_UNPACK = {
    "punpcklbw": (1, 0), "punpcklwd": (2, 0), "punpckldq": (4, 0),
    "punpckhbw": (1, 1), "punpckhwd": (2, 1), "punpckhdq": (4, 1),
}

_SHIFTS = {
    "psllw": "simd_psllw", "pslld": "simd_pslld", "psllq": "simd_psllq",
    "psrlw": "simd_psrlw", "psrld": "simd_psrld", "psrlq": "simd_psrlq",
    "psraw": "simd_psraw", "psrad": "simd_psrad",
}

_MOVES = {
    "movd": "simd_movd", "movq": "simd_movq", "movss": "simd_movss",
    "movups": "simd_movups", "movlps": "simd_movlps", "movhps": "simd_movhps",
}


def emit(lifter, insn):
    mnemonic = insn.mnemonic
    ops = insn.operands

    if mnemonic.startswith("prefetch"):
        return "/* prefetch */"
    if mnemonic in ("emms", "femms", "pause"):
        return f"/* {mnemonic} */"
    if mnemonic in ("sfence", "lfence", "mfence"):
        return "__sync_synchronize();"
    if not ops:
        raise ValueError(f"SIMD instruction with no operands: {mnemonic}")

    dst = ops[0]

    if mnemonic in ("stmxcsr", "ldmxcsr"):
        if mnemonic == "stmxcsr":
            return lifter.write_op(dst, "ctx->mxcsr", 4)
        return f"ctx->mxcsr = {lifter.read_op(dst, 4)};"

    if mnemonic in _MOVES:
        src = ops[1]
        dw = _reg_bytes(dst) if (_is_mm(dst) or _is_xmm(dst)) else dst.size
        return f"{_MOVES[mnemonic]}({_addr(lifter, dst)}, {_addr(lifter, src)}, {dw});"

    if mnemonic in _UNPACK:
        lane, high = _UNPACK[mnemonic]
        w = _width(dst, ops[1])
        return f"simd_unpack({_addr(lifter, dst)}, {_addr(lifter, ops[1])}, {w}, {lane}, {high});"

    if mnemonic in _SHIFTS:
        src = ops[1]
        w = _width(dst, dst)
        if src.type == x86.X86_OP_IMM:
            cnt = str(src.imm)
        else:
            cnt = f"simd_shift_count({_addr(lifter, src)})"
        return f"{_SHIFTS[mnemonic]}({_addr(lifter, dst)}, {cnt}, {w});"

    if mnemonic in _PACKED_BIN:
        src = ops[1]
        w = _width(dst, src)
        return f"{_PACKED_BIN[mnemonic]}({_addr(lifter, dst)}, {_addr(lifter, src)}, {w});"

    if mnemonic == "shufps":
        return (f"simd_shufps({_addr(lifter, dst)}, {_addr(lifter, ops[1])}, {ops[2].imm});")

    if len(ops) < 2:
        raise ValueError(f"SIMD instruction with {len(ops)} operand(s): {mnemonic}")
    if mnemonic == "stmxcsr":
        return lifter.write_op(dst, "ctx->mxcsr", 4)
    if mnemonic == "ldmxcsr":
        return f"ctx->mxcsr = {lifter.read_op(dst, 4)};"
    src = ops[1]
    if mnemonic == "movd":
        if dst.type == x86.X86_OP_REG and dst.reg >= x86.X86_REG_XMM0:
            return f"{register(dst)} = (Xmm){{.u32 = {{ {lifter.read_op(src, 4)} }} }};"
        return lifter.write_op(dst, register(src) + ".u32[0]", 4)
    if mnemonic == "pextrw":
        return lifter.write_op(dst, f"{register(src)}.u16[{ops[2].imm & 7}]", 4)
    if mnemonic == "pmovmskb":
        return lifter.write_op(dst, f"xmm_byte_mask({register(src)})", 4)
    if mnemonic in ("cvtsd2si", "cvttsd2si"):
        if src.type == x86.X86_OP_MEM:
            val_f64 = f"mem_rd_f64(ctx->mem, {lifter.mem_ea(src)})"
        else:
            val_f64 = f"{register(src)}.f64[0]"
        if mnemonic == "cvttsd2si":
            return lifter.write_op(dst, f"xmm_trunc_to_i32({val_f64})", 4)
        return lifter.write_op(dst, f"xmm_to_i32(ctx, {val_f64})", 4)
    if mnemonic in ("movq", "movlpd") and dst.type == x86.X86_OP_MEM:
        return lifter.write_op(dst, register(src) + ".u64[0]", 8)
    if mnemonic in ("movdqa", "movapd") and dst.type == x86.X86_OP_MEM:
        return f"xmm_store(ctx->mem, {lifter.mem_ea(dst)}, {register(src)}, 16);"

    target = register(dst)
    if mnemonic == "cvtsi2sd":
        return f"{target}.f64[0] = (double)(int32_t)({lifter.read_op(src, 4)});"
    if mnemonic == "pinsrw":
        return f"{target}.u16[{ops[2].imm & 7}] = (uint16_t)({lifter.read_op(src, 4)});"
    if mnemonic in ("psllq", "psrlq"):
        shift = "<<" if mnemonic == "psllq" else ">>"
        count = str(src.imm) if src.type == x86.X86_OP_IMM else register(src) + ".u64[0]"
        return (f"{{ uint64_t n = {count}; for (int i = 0; i < 2; ++i) "
                f"{target}.u64[i] = n < 64 ? {target}.u64[i] {shift} n : 0; }}")

    if src.type == x86.X86_OP_MEM:
        if src.size not in (8, 16):
            raise ValueError("unsupported vector memory width")
        source = f"xmm_load(ctx->mem, {lifter.mem_ea(src)}, {src.size})"
    else:
        source = register(src)
    if mnemonic in ("movapd", "movdqa"):
        return f"{target} = {source};"
    if mnemonic == "movq":
        return f"{target} = (Xmm){{.u64 = {{ {source}.u64[0], 0 }} }};"
    if mnemonic in ("movsd", "movlpd"):
        return f"{target}.u64[0] = {source}.u64[0];"
    if mnemonic == "unpcklpd":
        return f"{target}.u64[1] = {source}.u64[0];"
    if mnemonic in ("ucomisd", "comisd"):
        return f"fpu_cmpi(ctx, {target}.f64[0], {source}.f64[0]);"

    # Snapshot before the first write, including for in-place lane shuffles.
    if mnemonic in BINARY:
        lane, count, operator = BINARY[mnemonic]
        body = f"for (int i = 0; i < {count}; ++i) {target}.{lane}[i] {operator}= v.{lane}[i];"
    elif mnemonic in ("andnpd", "pandn"):
        body = f"for (int i = 0; i < 2; ++i) {target}.u64[i] = (~{target}.u64[i]) & v.u64[i];"
    elif mnemonic == "unpckhpd":
        body = f"{target}.u64[0] = {target}.u64[1]; {target}.u64[1] = v.u64[1];"
    elif mnemonic == "shufpd":
        imm = ops[2].imm
        body = (f"uint64_t _lo = {target}.u64[{imm & 1}]; "
                f"uint64_t _hi = v.u64[{(imm >> 1) & 1}]; "
                f"{target}.u64[0] = _lo; {target}.u64[1] = _hi;")
    elif mnemonic == "sqrtsd":
        body = f"{target}.f64[0] = xmm_sqrt_f64(v.f64[0]);"
    elif mnemonic == "cmpeqsd":
        body = f"{target}.u64[0] = ({target}.f64[0] == v.f64[0]) ? UINT64_MAX : 0;"
    elif mnemonic == "cmpltsd":
        body = f"{target}.u64[0] = ({target}.f64[0] < v.f64[0]) ? UINT64_MAX : 0;"
    elif mnemonic in ("cmpltpd", "cmpnlepd", "cmpneqpd"):
        if mnemonic == "cmpltpd":
            cond = f"{target}.f64[i] < v.f64[i]"
        elif mnemonic == "cmpnlepd":
            cond = f"!({target}.f64[i] <= v.f64[i])"
        else:
            cond = f"{target}.f64[i] != v.f64[i]"
        body = f"for (int i = 0; i < 2; ++i) {target}.u64[i] = ({cond}) ? UINT64_MAX : 0;"
    elif mnemonic == "cvtdq2pd":
        body = f"for (int i = 0; i < 2; ++i) {target}.f64[i] = (double)v.i32[i];"
    elif mnemonic == "pshufd":
        body = f"for (int i = 0; i < 4; ++i) {target}.u32[i] = v.u32[({ops[2].imm} >> (2 * i)) & 3];"
    elif mnemonic == "pmaxsw":
        body = f"for (int i = 0; i < 8; ++i) if (v.i16[i] > {target}.i16[i]) {target}.i16[i] = v.i16[i];"
    elif mnemonic == "pcmpeqd":
        body = f"for (int i = 0; i < 4; ++i) {target}.u32[i] = {target}.u32[i] == v.u32[i] ? UINT32_MAX : 0;"
    else:
        raise ValueError(f"unsupported vector instruction {mnemonic}")
    return f"{{ Xmm v = {source}; {body} }}"
