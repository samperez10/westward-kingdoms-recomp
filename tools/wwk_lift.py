#!/usr/bin/env python3
"""Westward Kingdoms (Sandlot Games, Torque, DSO v36) static lifter driver.

Lifts the retail unpacked PE32 (`Westward_Kingdoms.exe`) directly into C11
translation units via `tools/lift.py`.

Seeding policy (Gate 1):
  required  - Real OEP (0x007477E6), TLS callbacks, boundary-checked MSVC RTTI
              vtables in .rdata, and HLE helper targets
  optional  - UTF-16LE-filtered boundary-checked function-pointer tables across
              non-executable sections + 16-byte 0xCC/0x90-preceded entries in .text
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import pefile
from capstone import CS_ARCH_X86, CS_MODE_32, Cs
from lift import lift_module

EXPECTED_SHA256 = "98fd3cdb9fff47818855782e8a4f55e29d6524cebf2965647a731952b0b4be2e"
DEFAULT_TUS = 20

# Verified directly in Westward_Kingdoms.exe:
#   0x007409cf: cmp ecx, dword ptr [0x008f9ad8]; jne 0x7409d9; repz ret
WWK_INLINE_COOKIE_VA = 0x007409CF
WWK_COOKIE_GLOBAL_VA = 0x008F9AD8

API_NAME_RE = re.compile(r"^(?:gl|wgl|glu|al|alc|alut)[A-Z][A-Za-z0-9_]{2,}$")

DYNAMIC_PROBES = {
    "mciSendStringA", "mciSendCommandA", "mciGetErrorStringA", "mciGetDeviceID",
    "auxGetDevs", "auxGetNumDevs", "auxGetVolume", "auxSetVolume",
    "mixerOpen", "mixerClose", "mixerGetNumDevs", "mixerSetControlDetails",
    "waveOutOpen", "waveOutClose", "waveOutWrite", "waveOutReset",
    "timeSetEvent", "timeKillEvent", "timeGetDevCaps",
    "GetVolumeInformationA", "GetFileAttributesA", "GetFileAttributesW",
    "GetDriveTypeA", "GetLogicalDrives", "SetVolumeLabelA",
    "ShellExecuteA", "ShellExecuteW", "SHGetFolderPathA", "SHGetSpecialFolderLocation",
    "SHGetPathFromIDListA", "SHGetPathFromIDListW",
    "CoCreateInstance", "CoInitialize", "CoUninitialize", "OleInitialize",
    "CoTaskMemFree", "SysAllocString", "SysFreeString", "VariantClear",
    "DirectInput8Create", "DirectDrawCreate", "DirectSoundCreate",
    "GetSystemMetrics", "GetVersion", "GetVersionExA", "GlobalMemoryStatus",
    "GetDiskFreeSpaceA", "CreateFontA", "CreateFontIndirectA",
    "wglCreateContext", "wglMakeCurrent", "wglSwapBuffers", "wglGetProcAddress",
    "wglDeleteContext", "SwapBuffers", "mciGetErrorStringW",
    "CorExitProcess", "GetActiveWindow", "GetLastActivePopup",
    "GetProcessWindowStation", "GetUserObjectInformationA", "MessageBoxW",
    "EncodePointer", "DecodePointer", "FlsAlloc", "FlsGetValue", "FlsSetValue", "FlsFree",
}

_GOOD_START_MNEMS = {
    "push", "mov", "sub", "lea", "xor", "cmp", "test", "fld", "movzx", "movsx",
    "jmp", "call", "ret", "retn", "and", "or", "inc", "dec", "add", "fldz",
    "fld1", "fild", "nop",
}
_BAD_BODY_MNEMS = {
    "int3", "hlt", "in", "out", "insb", "outsb", "iret", "iretd", "cli", "sti",
    "arpl", "bound", "aam", "aad", "daa", "das", "aaa", "aas", "into", "les",
    "lds", "salc", "icebp", "ud2",
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def snapshot(out_dir: Path) -> dict[Path, tuple[int, int, str]]:
    seen: dict[Path, tuple[int, int, str]] = {}
    if out_dir.is_dir():
        for f in out_dir.rglob("*"):
            if f.is_file():
                st = f.stat()
                seen[f] = (st.st_mtime_ns, st.st_size, sha256_file(f))
    return seen


def restore_unchanged(before: dict[Path, tuple[int, int, str]]) -> int:
    import os
    kept = 0
    for path, (mtime_ns, size, digest) in before.items():
        if not path.is_file():
            continue
        if path.stat().st_size != size or sha256_file(path) != digest:
            continue
        os.utime(path, ns=(mtime_ns, mtime_ns))
        kept += 1
    return kept


def _exec_ranges(pe: pefile.PE) -> list[tuple[int, int]]:
    base = pe.OPTIONAL_HEADER.ImageBase
    out = []
    for s in pe.sections:
        name = s.Name.rstrip(b"\x00")
        if (s.Characteristics & 0x20000020) or name.startswith(b".text"):
            out.append((base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize))
    return out


def _is_valid_fn_boundary(va: int, text_lo: int, text_data: bytes) -> bool:
    if not text_data or not (text_lo <= va < text_lo + len(text_data)):
        return True
    off = va - text_lo
    if off == 0:
        return True
    prev = text_data[off - 1]
    if prev in (0xCC, 0x90, 0xC3):
        return True
    if off >= 3 and text_data[off - 3] == 0xC2 and text_data[off - 1] == 0x00:
        return True
    if text_data[off : off + 3] == b"\x55\x8b\xec" or text_data[off : off + 2] == b"\xff\x25":
        return True
    return False


def _is_utf16le_at(buf: bytes, off: int, val: int) -> bool:
    if ((val >> 8) & 0xFF) != 0 or ((val >> 24) & 0xFF) != 0:
        return False
    c0, c1 = val & 0xFF, (val >> 16) & 0xFF
    def _w(c: int) -> bool:
        return (0x20 <= c <= 0x7E) or c in (0, 9, 10, 13)
    if not (_w(c0) and _w(c1)):
        return False
    if off >= 2 and buf[off - 1] == 0 and _w(buf[off - 2]):
        return True
    if off + 6 <= len(buf) and buf[off + 5] == 0 and _w(buf[off + 4]):
        return True
    return False


def collect_rtti_vtable_targets(pe: pefile.PE) -> set[int]:
    """Function pointers inside MSVC RTTI vtables (TypeDescriptor -> COL -> entries)."""
    base = pe.OPTIONAL_HEADER.ImageBase
    exec_ranges = _exec_ranges(pe)
    text = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".text"), None)
    text_lo = base + text.VirtualAddress if text else 0
    text_data = text.get_data()[: text.Misc_VirtualSize] if text else b""

    def is_exec(va: int) -> bool:
        return any(lo <= va < hi for lo, hi in exec_ranges)

    rdata = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".rdata"), None)
    data = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".data"), None)
    if not rdata or not data:
        return set()

    r_va = base + rdata.VirtualAddress
    r_buf = rdata.get_data()[: rdata.Misc_VirtualSize]
    d_va = base + data.VirtualAddress
    d_buf = data.get_data()[: data.Misc_VirtualSize]

    td_vas = {
        d_va + off - 8
        for off in range(0, max(0, len(d_buf) - 8))
        if d_buf[off : off + 4] in (b".?AV", b".?AU")
    }

    col_vas: set[int] = set()
    for off in range(0, max(0, len(r_buf) - 20), 4):
        try:
            sig, offset, _cd, p_td, _p_cd = struct.unpack_from("<IIIII", r_buf, off)
        except struct.error:
            break
        if sig == 0 and offset < 0x1000 and p_td in td_vas:
            col_vas.add(r_va + off)

    targets: set[int] = set()
    for off in range(0, max(0, len(r_buf) - 8), 4):
        if struct.unpack_from("<I", r_buf, off)[0] in col_vas:
            p = off + 4
            while p <= len(r_buf) - 4:
                fn = struct.unpack_from("<I", r_buf, p)[0]
                if not is_exec(fn) or _is_utf16le_at(r_buf, p, fn) or not _is_valid_fn_boundary(fn, text_lo, text_data):
                    break
                targets.add(fn)
                p += 4
    return targets


def collect_pointer_tables(pe: pefile.PE, min_run: int = 3, max_entries: int = 30000) -> set[int]:
    """Runs of absolute code pointers across all non-executable sections,
    strictly rejecting UTF-16LE strings and mid-instruction false positives."""
    base = pe.OPTIONAL_HEADER.ImageBase
    exec_ranges = _exec_ranges(pe)
    text = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".text"), None)
    text_lo = base + text.VirtualAddress if text else 0
    text_data = text.get_data()[: text.Misc_VirtualSize] if text else b""

    def is_exec(va: int) -> bool:
        return any(lo <= va < hi for lo, hi in exec_ranges)

    def is_utf16le_run(raw: bytes) -> bool:
        odd = raw[1::2]
        even = raw[0::2]
        if not odd:
            return False
        zero_odd = sum(1 for b in odd if b == 0)
        ascii_even = sum(1 for b in even if (0x20 <= b <= 0x7E) or b in (0, 9, 10, 13))
        return (zero_odd / len(odd) >= 0.85) and (ascii_even / len(even) >= 0.85)

    def is_valid_fn_boundary(va: int) -> bool:
        if not text_data or not (text_lo <= va < text_lo + len(text_data)):
            return True
        off = va - text_lo
        if off == 0:
            return True
        prev = text_data[off - 1]
        if prev in (0xCC, 0x90, 0xC3):
            return True
        if off >= 3 and text_data[off - 3] == 0xC2 and text_data[off - 1] == 0x00:
            return True
        if text_data[off : off + 3] == b"\x55\x8b\xec" or text_data[off : off + 2] == b"\xff\x25":
            return True
        return False

    found: set[int] = set()
    for s in pe.sections:
        name = s.Name.rstrip(b"\x00")
        if (s.Characteristics & 0x20000000) or name == b".rsrc":
            continue
        need = min_run if name in (b".rdata", b".data") else 1
        buf = s.get_data()[: s.Misc_VirtualSize]
        run: list[tuple[int, int]] = []

        def flush_run() -> None:
            if len(run) < need:
                return
            raw = buf[run[0][0] : run[-1][0] + 4]
            if is_utf16le_run(raw):
                return
            for _roff, v in run:
                if is_valid_fn_boundary(v):
                    found.add(v)

        for off in range(0, max(0, len(buf) - 4), 4):
            val = struct.unpack_from("<I", buf, off)[0]
            if is_exec(val):
                run.append((off, val))
                continue
            flush_run()
            if len(found) > max_entries:
                return found
            run = []
        flush_run()
    return found


def collect_tls_callbacks(pe: pefile.PE) -> set[int]:
    out: set[int] = set()
    try:
        tls = pe.DIRECTORY_ENTRY_TLS.struct
    except Exception:
        return out
    va = tls.AddressOfCallBacks - pe.OPTIONAL_HEADER.ImageBase
    try:
        off = pe.get_offset_from_rva(va)
    except Exception:
        return out
    data = pe.__data__
    for i in range(0, 64 * 4, 4):
        p = off + i
        if p + 4 > len(data):
            break
        cb = struct.unpack_from("<I", data, p)[0]
        if cb == 0:
            break
        out.add(cb)
    return out


def collect_aligned_entries(pe: pefile.PE) -> set[int]:
    """16-byte 0xCC/0x90-preceded candidate entries in .text (optional seeds)."""
    base = pe.OPTIONAL_HEADER.ImageBase
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    text = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".text"), None)
    if not text:
        return set()
    text_lo = base + text.VirtualAddress
    data = text.get_data()[: text.Misc_VirtualSize]
    out: set[int] = set()
    for off in range(16, max(0, len(data) - 16), 16):
        if not (data[off - 1] == 0xCC or data[off - 2 : off] == b"\x90\x90"):
            continue
        if data[off] in (0xCC, 0x00, 0x90, 0x64, 0x65):
            continue
        va = text_lo + off
        insns = list(md.disasm(data[off : off + 64], va))
        if not insns or insns[0].mnemonic not in _GOOD_START_MNEMS:
            continue
        ok = True
        for ins in insns[:12]:
            if ins.mnemonic in _BAD_BODY_MNEMS:
                ok = False
                break
            if ins.mnemonic in ("ret", "retn", "jmp"):
                break
        if ok:
            out.add(va)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("exe", type=Path, help="Retail Westward_Kingdoms.exe (unpacked)")
    ap.add_argument("-o", "--out", type=Path, required=True, help="Output directory (e.g. generated)")
    ap.add_argument("--retail-dir", type=Path, default=None,
                    help="Retail directory containing opengl2d3d.dll (defaults to exe parent)")
    ap.add_argument("--tus", type=int, default=DEFAULT_TUS)
    ap.add_argument("--expect-sha256", default=EXPECTED_SHA256)
    ap.add_argument("--allow-other-input", action="store_true")
    ap.add_argument("--skip-cc-sweep", action="store_true")
    ap.add_argument("--no-pointer-tables", action="store_true")
    args = ap.parse_args()

    got = sha256_file(args.exe)
    if got != args.expect_sha256:
        print(f"[wwk_lift] input sha256 {got}", file=sys.stderr)
        print(f"[wwk_lift] expected     {args.expect_sha256}", file=sys.stderr)
        if not args.allow_other_input:
            print("[wwk_lift] refusing to lift a different build "
                  "(pass --allow-other-input to override)", file=sys.stderr)
            return 2

    pe = pefile.PE(str(args.exe))
    base = pe.OPTIONAL_HEADER.ImageBase
    oep = base + pe.OPTIONAL_HEADER.AddressOfEntryPoint
    exec_ranges = _exec_ranges(pe)

    def in_code(va: int) -> bool:
        return any(lo <= va < hi for lo, hi in exec_ranges)

    rtti = collect_rtti_vtable_targets(pe)
    ptr_tables = collect_pointer_tables(pe)
    tls = collect_tls_callbacks(pe)

    # Include verified helper targets referenced by HLEs so they are always declared/lifted
    hle_helpers = {0x007433A5, 0x007433BB, 0x0074344F, 0x00743551, 0x00743430, 0x00525E40}

    required = {v for v in ({oep} | rtti | tls | hle_helpers) if in_code(v)}
    optional = set() if args.no_pointer_tables else {v for v in ptr_tables if in_code(v)}
    cc = set() if args.skip_cc_sweep else collect_aligned_entries(pe)
    optional |= cc

    print(
        f"[wwk_lift] oep={oep:#010x} required={len(required)} "
        f"(rtti={len(rtti)} tls={len(tls)}) optional={len(optional)} "
        f"(ptr_tables={len(ptr_tables)} cc={len(cc)})",
        flush=True,
    )

    # Verified SEH-safe native HLE wrappers for Westward Kingdoms (disassembly-verified in Westward_Kingdoms.exe):
    wwk_hle_bodies: dict[int, str] = {
        0x007436A5: (  # __RTDynamicCast: SEH-safe universal RTTI cast
            "    uint32_t inptr = mem_rd32(ctx->mem, ctx->esp + 4u);\n"
            "    if (!inptr || !wwk_rtti_inptr_valid(ctx, inptr)) {\n"
            "        ctx->eax = 0u;\n"
            "        (void)pop32(ctx); return;\n"
            "    }\n"
            "    uint32_t vf_delta = mem_rd32(ctx->mem, ctx->esp + 8u);\n"
            "    uint32_t src_type = mem_rd32(ctx->mem, ctx->esp + 12u);\n"
            "    uint32_t dst_type = mem_rd32(ctx->mem, ctx->esp + 16u);\n"
            "    uint32_t is_ref   = mem_rd32(ctx->mem, ctx->esp + 20u);\n"
            "    uint32_t saved_esi = ctx->esi, saved_edi = ctx->edi, saved_ebx = ctx->ebx;\n"
            "    ctx->esi = inptr;\n"
            "    ctx->ecx = inptr;\n"
            "    push32(ctx, 0x007436cbu); sub_7433a5(ctx);\n"
            "    ctx->edi = ctx->eax;\n"
            "    ctx->eax = mem_rd32(ctx->mem, ctx->esi);\n"
            "    ctx->eax = mem_rd32(ctx->mem, ctx->eax - 4u);\n"
            "    ctx->esi = ctx->esi - vf_delta - ctx->edi;\n"
            "    ctx->ecx = mem_rd32(ctx->mem, ctx->eax + 0x10u);\n"
            "    ctx->ecx = mem_rd32(ctx->mem, ctx->ecx + 4u);\n"
            "    push32(ctx, dst_type);\n"
            "    if ((ctx->ecx & 1u) == 0u) {\n"
            "        push32(ctx, src_type);\n"
            "        push32(ctx, 0x007436edu); sub_7433bb(ctx);\n"
            "        ctx->esp += 8u;\n"
            "    } else {\n"
            "        push32(ctx, ctx->esi);\n"
            "        push32(ctx, src_type);\n"
            "        push32(ctx, ctx->edi);\n"
            "        if ((ctx->ecx & 2u) == 0u) {\n"
            "            push32(ctx, 0x00743700u); sub_74344f(ctx);\n"
            "        } else {\n"
            "            push32(ctx, 0x00743707u); sub_743551(ctx);\n"
            "        }\n"
            "        ctx->esp += 16u;\n"
            "    }\n"
            "    if (ctx->eax != 0u) {\n"
            "        ctx->eax += 8u;\n"
            "        push32(ctx, ctx->edi);\n"
            "        push32(ctx, 0x00743717u); sub_743430(ctx);\n"
            "        ctx->esp += 4u;\n"
            "        ctx->eax += ctx->edi;\n"
            "    } else if (is_ref != 0u) {\n"
            "        wwk_rtti_bad_cast(ctx);\n"
            "    }\n"
            "    ctx->esi = saved_esi; ctx->edi = saved_edi; ctx->ebx = saved_ebx;\n"
            "    (void)pop32(ctx); return;"
        ),
        0x0075A9F1: (  # CRT SEH pointer-readability probe (__stdcall 1 arg, ret 4)
            "    uint32_t ptr = mem_rd32(ctx->mem, ctx->esp + 4u);\n"
            "    ctx->eax = wwk_seh_probe_read32(ctx, ptr);\n"
            "    (void)pop32(ctx); ctx->esp += 4u; return;"
        ),
        0x00521A00: (  # SimObject::freeNotify (NULL-safe cdecl notify recycler)
            "    wwk_sim_free_notify(ctx, mem_rd32(ctx->mem, ctx->esp + 4u));\n"
            "    (void)pop32(ctx); return;"
        ),
        0x00521AF0: (  # SimObject::processDeleteNotifies (SEH-safe mirror of MSVC /EHa try/catch)
            "    wwk_sim_process_delete_notifies(ctx, recomp_dispatch);\n"
            "    (void)pop32(ctx); return;"
        ),
        0x00521BC0: (  # SimObject::clearAllNotifications (guards dangling targets & NULL back-links)
            "    wwk_sim_clear_all_notifications(ctx);\n"
            "    (void)pop32(ctx); return;"
        ),
        0x005238B0: (  # deleteDataBlocks (tail-pop loop immune to cascading deletions)
            "    wwk_sim_delete_datablocks(ctx, sub_525e40);\n"
            "    (void)pop32(ctx); return;"
        ),
    }

    before = snapshot(args.out / "exe")
    try:
        result = lift_module(
            pe,
            "exe",
            args.out / "exe",
            required,
            {},
            args.tus,
            prefix="wwk",
            static_setjmp_va=0,
            static_longjmp_va=0,
            hook_vas=None,
            fn_prefix="",
            optional_seeds=optional,
            securom_peepholes=False,
            allow_missing_seeds=True,
            hle_bodies=wwk_hle_bodies,
            inline_cookie_va=WWK_INLINE_COOKIE_VA,
            cookie_global_va=WWK_COOKIE_GLOBAL_VA,
            safe_vector_iter=True,
        )
    except RuntimeError as e:
        print(f"[wwk_lift] FAILED: {e}", file=sys.stderr)
        return 1

    kept = restore_unchanged(before)
    if kept:
        print(f"[wwk_lift] {kept} output file(s) unchanged, timestamps preserved", flush=True)

    header = [
        "#pragma once",
        f"#define WWK_EXE_IMAGE_BASE 0x{result['image_base']:08x}u",
        f"#define WWK_EXE_IMAGE_SIZE 0x{result['image_size']:08x}u",
        f"#define WWK_EXE_ENTRY {result['oep']}u",
    ]
    (args.out / "wwk_images.h").write_text("\n".join(header) + "\n")

    manifest_path = args.out / "exe" / "recomp_manifest.json"
    manifest = json.loads(manifest_path.read_text())
    manifest.update(
        {
            "input_file": args.exe.name,
            "input_size": args.exe.stat().st_size,
            "input_sha256": got,
            "tool": "tools/wwk_lift.py",
            "tool_sha256": sha256_file(Path(__file__)),
            "lifter_sha256": sha256_file(TOOLS_DIR / "lift.py"),
            "securom_peepholes": False,
            "inline_cookie_va": f"0x{WWK_INLINE_COOKIE_VA:08x}",
            "cookie_global_va": f"0x{WWK_COOKIE_GLOBAL_VA:08x}",
            "seeds": {
                "required": len(required),
                "rtti": len(rtti),
                "tls": len(tls),
                "optional": len(optional),
                "pointer_tables": len(ptr_tables),
                "cc": len(cc),
            },
        }
    )
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")

    # Build runtime export name table for fake PE module images (wwk_modules.c)
    raw_exe = args.exe.read_bytes()
    names: set[str] = set()
    for entry in pe.DIRECTORY_ENTRY_IMPORT:
        for imp in entry.imports:
            if imp.name:
                names.add(imp.name.decode("latin1"))
    for m in re.finditer(rb"[\x20-\x7e]{4,}", raw_exe):
        text = m.group(0).decode("latin1")
        if API_NAME_RE.match(text):
            names.add(text)

    retail_dir = args.retail_dir or args.exe.parent
    gl_wrapper = retail_dir / "opengl2d3d.dll"
    if gl_wrapper.is_file():
        try:
            for e in pefile.PE(str(gl_wrapper)).DIRECTORY_ENTRY_EXPORT.symbols:
                if e.name:
                    names.add(e.name.decode("latin1"))
        except Exception as exc:
            print(f"[wwk_lift] wrapper exports unavailable: {exc}", file=sys.stderr)
    else:
        print(f"[wwk_lift] WARNING: opengl2d3d.dll not found in {retail_dir} (pass --retail-dir)", file=sys.stderr)

    names.update(DYNAMIC_PROBES)
    ident_re = re.compile(rb"[A-Za-z_][A-Za-z0-9_]{2,63}")
    for hit in re.finditer(rb"\.dll", raw_exe, re.I):
        lo = max(0, hit.start() - 1024)
        for m in ident_re.finditer(raw_exe[lo : hit.start() + 1024]):
            text = m.group(0).decode("latin1")
            if 3 <= len(text) <= 48 and not text.lower().endswith("dll"):
                names.add(text)

    ordered = sorted(names)
    lines = [
        "#pragma once",
        "/* Generated by tools/wwk_lift.py. Names exported by the runtime",
        " * module images; see runtime/wwk_modules.c. */",
        f"static const unsigned k_wwk_export_name_count = {len(ordered)};",
        "static const char* const k_wwk_export_names[] = {",
    ]
    for n in ordered:
        lines.append(f'    "{n}",')
    lines.append("};")
    (args.out / "exe" / "wwk_export_names.h").write_text("\n".join(lines) + "\n")
    print(f"[wwk_lift] export names: {len(ordered)}", flush=True)

    # GL stdcall arity table from shipped opengl2d3d.dll
    arity: dict[str, int] = {}
    if gl_wrapper.is_file():
        try:
            gpe = pefile.PE(str(gl_wrapper))
            for e in gpe.DIRECTORY_ENTRY_EXPORT.symbols:
                if not e.name:
                    continue
                m = re.fullmatch(r"_([A-Za-z0-9_]+)@(\d+)", e.name.decode("latin1"))
                if m:
                    arity[m.group(1)] = int(m.group(2)) // 4
        except Exception as exc:
            print(f"[wwk_lift] gl arity unavailable: {exc}", file=sys.stderr)

    alines = [
        "#pragma once",
        "/* Generated by tools/wwk_lift.py from the shipped opengl2d3d.dll",
        " * stdcall decorations. Sorted by name; bsearch in wwk_gl.c. */",
        "typedef struct { const char* name; unsigned char nargs; } WWKGlArity;",
        "static const WWKGlArity k_wwk_gl_arity[] = {",
    ]
    if arity:
        for nm in sorted(arity):
            alines.append(f'    {{ "{nm}", {arity[nm]} }},')
    else:
        alines.append('    { "", 0 }, /* placeholder: no opengl2d3d.dll found */')
    alines.append("};")
    (args.out / "exe" / "wwk_gl_arity.h").write_text("\n".join(alines) + "\n")
    print(f"[wwk_lift] gl arity entries: {len(arity)}", flush=True)

    print(
        f"[wwk_lift] LIFT OK funcs={result['functions']} insns={result['emitted_instructions']} "
        f"tus={result['tus']} simd={sum(result['simd_emitted'].values())} "
        f"unhandled={sum(result['unhandled_mnemonics'].values())} "
        f"image_bin={result['image_bin_bytes']:,}B",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
