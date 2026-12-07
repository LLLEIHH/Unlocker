#!/usr/bin/env python3
"""
Unlocker 发布产物强门禁校验脚本（零外部依赖，纯 Python 3）。

校验内容：
  1. PE32+ (x64) 结构、Windows GUI 子系统
  2. 导入表（默认校验静态 CRT：禁止依赖 vcruntime / msvcp / concrt / ucrtbase / api-ms-win-crt）
  3. 资源表：包含数字 ID 101 的 RT_GROUP_ICON 图标资源
  4. 资源表：RT_MANIFEST 包含 asInvoker 且不含 requireAdministrator
  5. CLI 冒烟（可选 --no-smoke 关闭）：
       - --version 返回 0 且包含版本号与协议号
       - --worker  无参数返回 2
       - /d --quiet --json C:\\Windows\\System32 返回 4 且输出合法 JSON（验证内置黑名单 CRC 有效）
"""
from __future__ import annotations

import argparse
import json
import os
import re
import struct
import subprocess
import sys
from typing import Dict, List, Optional, Tuple


IMAGE_FILE_MACHINE_AMD64 = 0x8664
IMAGE_NT_OPTIONAL_HDR64_MAGIC = 0x20B
IMAGE_SUBSYSTEM_WINDOWS_GUI = 2
RT_GROUP_ICON = 14
RT_VERSION = 16
RT_MANIFEST = 24

FORBIDDEN_DYNAMIC_CRT_PREFIXES = (
    "vcruntime",
    "msvcp",
    "msvcr",
    "concrt",
    "ucrtbase",
    "api-ms-win-crt-",
)


class PeError(RuntimeError):
    pass


class PeFile:
    def __init__(self, data: bytes) -> None:
        self.data = data
        if len(data) < 0x40 or data[:2] != b"MZ":
            raise PeError("不是合法的 PE 文件（缺少 MZ 头）")
        self.pe_off = struct.unpack_from("<I", data, 0x3C)[0]
        if self.pe_off + 24 > len(data) or data[self.pe_off : self.pe_off + 4] != b"PE\x00\x00":
            raise PeError("缺少 PE\\0\\0 签名")

        coff_off = self.pe_off + 4
        (
            self.machine,
            self.num_sections,
            _ts,
            _sym,
            _nsym,
            self.opt_size,
            _chars,
        ) = struct.unpack_from("<HHIIIHH", data, coff_off)

        opt_off = coff_off + 20
        self.opt_magic = struct.unpack_from("<H", data, opt_off)[0]
        if self.opt_magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC:
            raise PeError(f"期望 PE32+ (0x20B)，实际 0x{self.opt_magic:X}")

        self.subsystem = struct.unpack_from("<H", data, opt_off + 68)[0]
        self.num_rva_and_sizes = struct.unpack_from("<I", data, opt_off + 108)[0]
        dd_off = opt_off + 112
        self.data_dirs: List[Tuple[int, int]] = []
        for i in range(min(self.num_rva_and_sizes, 16)):
            rva, sz = struct.unpack_from("<II", data, dd_off + i * 8)
            self.data_dirs.append((rva, sz))

        sec_off = opt_off + self.opt_size
        self.sections: List[Tuple[int, int, int, int]] = []
        for i in range(self.num_sections):
            off = sec_off + i * 40
            vsize, va, rsize, roff = struct.unpack_from("<IIII", data, off + 8)
            self.sections.append((va, max(vsize, rsize), roff, rsize))

    def rva_to_off(self, rva: int) -> Optional[int]:
        for va, span, roff, rsize in self.sections:
            if va <= rva < va + span:
                delta = rva - va
                if delta < rsize:
                    return roff + delta
        return None

    def read_cstr(self, off: int) -> str:
        end = self.data.find(b"\x00", off)
        if end == -1:
            return ""
        return self.data[off:end].decode("ascii", errors="replace")

    def imported_dlls(self) -> List[str]:
        if len(self.data_dirs) <= 1:
            return []
        imp_rva, imp_size = self.data_dirs[1]
        if imp_rva == 0 or imp_size == 0:
            return []
        off = self.rva_to_off(imp_rva)
        if off is None:
            raise PeError("无法解析导入表 RVA")
        dlls: List[str] = []
        while off + 20 <= len(self.data):
            oft, ts, fwd, name_rva, ft = struct.unpack_from("<IIIII", self.data, off)
            if oft == 0 and ts == 0 and fwd == 0 and name_rva == 0 and ft == 0:
                break
            name_off = self.rva_to_off(name_rva)
            if name_off is not None:
                dlls.append(self.read_cstr(name_off))
            off += 20
        return dlls

    def resources(self) -> Dict[int, Dict[int, List[bytes]]]:
        """返回 {type_id: {name_id: [raw_bytes, ...]}}（只收集数字型 Type/Name 资源）。"""
        out: Dict[int, Dict[int, List[bytes]]] = {}
        if len(self.data_dirs) <= 2:
            return out
        res_rva, res_size = self.data_dirs[2]
        if res_rva == 0 or res_size == 0:
            return out
        base = self.rva_to_off(res_rva)
        if base is None:
            raise PeError("无法解析资源表 RVA")

        def iter_dir(dir_off: int) -> List[Tuple[int, bool, int]]:
            if dir_off + 16 > len(self.data):
                return []
            _, _, _, _, n_named, n_id = struct.unpack_from("<IIHHHH", self.data, dir_off)
            entries = []
            cur = dir_off + 16
            for idx in range(n_named + n_id):
                if cur + 8 > len(self.data):
                    break
                name_or_id, data_or_sub = struct.unpack_from("<II", self.data, cur)
                is_subdir = (data_or_sub & 0x80000000) != 0
                sub_off = data_or_sub & 0x7FFFFFFF
                is_named = idx < n_named or (name_or_id & 0x80000000) != 0
                entries.append((-1 if is_named else name_or_id, is_subdir, sub_off))
                cur += 8
            return entries

        for type_id, is_sub1, off1 in iter_dir(base):
            if type_id < 0 or not is_sub1:
                continue
            for name_id, is_sub2, off2 in iter_dir(base + off1):
                if name_id < 0 or not is_sub2:
                    continue
                for _lang_id, is_sub3, off3 in iter_dir(base + off2):
                    if is_sub3:
                        continue
                    data_entry_off = base + off3
                    if data_entry_off + 16 > len(self.data):
                        continue
                    d_rva, d_size, _cp, _res = struct.unpack_from("<IIII", self.data, data_entry_off)
                    d_off = self.rva_to_off(d_rva)
                    if d_off is not None and d_off + d_size <= len(self.data):
                        out.setdefault(type_id, {}).setdefault(name_id, []).append(
                            self.data[d_off : d_off + d_size]
                        )
        return out


def run_smoke(exe: str) -> List[str]:
    errors: List[str] = []

    p_ver = subprocess.run(
        [exe, "--version"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=15,
    )
    ver_out = (p_ver.stdout or "").strip()
    if p_ver.returncode != 0 or not re.search(r"Unlocker\s+v\d+\.\d+.*protocol\s+v\d+", ver_out):
        errors.append(f"--version 异常: rc={p_ver.returncode}, stdout={ver_out!r}")
    else:
        print(f"  [OK] --version -> {ver_out}")

    p_wrk = subprocess.run(
        [exe, "--worker"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=15,
    )
    if p_wrk.returncode != 2:
        errors.append(f"--worker 无参数期望退出码 2，实际 {p_wrk.returncode}")
    else:
        print("  [OK] --worker 无参数 -> exit 2")

    p_bl = subprocess.run(
        [exe, "/d", "--quiet", "--json", r"C:\Windows\System32"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=20,
    )
    bl_out = (p_bl.stdout or "").strip()
    if p_bl.returncode != 4:
        errors.append(f"黑名单冒烟期望退出码 4，实际 {p_bl.returncode}，stdout={bl_out!r}")
    else:
        try:
            obj = json.loads(bl_out)
            if obj.get("ok") is not False or obj.get("code") != 4:
                errors.append(f"黑名单 JSON 语义异常: {obj!r}")
            else:
                print(f"  [OK] 黑名单 /d --quiet --json -> exit 4, rule={obj.get('rule', '') or 'matched'}")
        except Exception as exc:
            errors.append(f"黑名单输出不是合法 JSON ({exc}): {bl_out!r}")

    return errors


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description="校验 Unlocker 发布产物 PE/静态 CRT/资源/CLI 冒烟")
    ap.add_argument("exe", help="待校验的 exe 路径")
    ap.add_argument("--allow-dynamic-crt", action="store_true", help="允许动态 VC++ 运行库（常规构建）")
    ap.add_argument("--no-smoke", action="store_true", help="跳过 CLI 冒烟执行")
    args = ap.parse_args()

    exe = os.path.abspath(args.exe)
    if not os.path.isfile(exe):
        print(f"[FAIL] 文件不存在: {exe}", file=sys.stderr)
        return 1

    print(f"=== Verify Release Binary: {exe} ===")
    with open(exe, "rb") as f:
        data = f.read()

    errors: List[str] = []
    try:
        pe = PeFile(data)
    except PeError as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        return 1

    if pe.machine != IMAGE_FILE_MACHINE_AMD64:
        errors.append(f"架构不是 x64 (0x{pe.machine:X})")
    else:
        print("  [OK] PE 架构: x64 (AMD64)")

    if pe.subsystem != IMAGE_SUBSYSTEM_WINDOWS_GUI:
        errors.append(f"子系统不是 WINDOWS_GUI (实际 {pe.subsystem})")
    else:
        print("  [OK] PE 子系统: WINDOWS_GUI")

    dlls = pe.imported_dlls()
    print(f"  [INFO] 导入 DLL ({len(dlls)}): {', '.join(dlls)}")
    if not args.allow_dynamic_crt:
        bad = [
            d
            for d in dlls
            if any(d.lower().startswith(pfx) for pfx in FORBIDDEN_DYNAMIC_CRT_PREFIXES)
        ]
        if bad:
            errors.append(f"单文件版仍依赖动态 CRT DLL: {', '.join(bad)}")
        else:
            print("  [OK] 静态 CRT 校验通过（无 vcruntime/msvcp/ucrtbase 导入）")

    res = pe.resources()
    if 101 not in res.get(RT_GROUP_ICON, {}):
        errors.append("资源表缺少数字 ID=101 的 RT_GROUP_ICON 图标")
    else:
        print("  [OK] 应用图标资源 RT_GROUP_ICON(101) 存在")

    versions = [b for blobs in res.get(RT_VERSION, {}).values() for b in blobs]
    ver_blob = b"".join(versions)
    want_desc = "Unlocker - 文件占用解锁工具".encode("utf-16le")
    want_comment = "纯用户态实现，不加载内核驱动".encode("utf-16le")
    if want_desc not in ver_blob or want_comment not in ver_blob:
        errors.append("RT_VERSION 中文描述编码异常（可能缺少 #pragma code_page(65001) 导致任务管理器乱码）")
    else:
        print("  [OK] 版本信息 RT_VERSION 中文 UTF-16LE 校验通过（无乱码）")

    manifests = [b for blobs in res.get(RT_MANIFEST, {}).values() for b in blobs]
    manifest_text = "\n".join(b.decode("utf-8", errors="replace") for b in manifests)
    if "asInvoker" not in manifest_text or "requireAdministrator" in manifest_text:
        errors.append("Manifest 未正确声明 asInvoker（会导致拖放静默失效）")
    else:
        print("  [OK] Manifest 校验通过（asInvoker）")

    if not args.no_smoke:
        errors.extend(run_smoke(exe))

    if errors:
        print("\n[FAIL] 发现以下校验失败项:", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print("\n=== ALL CHECKS PASSED ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
