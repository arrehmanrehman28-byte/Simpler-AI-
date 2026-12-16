#!/usr/bin/env python3
"""Verify that a Windows PE32+ executable imports only standard Windows/UCRT DLLs."""
import struct
import sys

ALLOWED_DLLS = {
    "kernel32.dll",
    "ws2_32.dll",
    "shell32.dll",
    "psapi.dll",
    "advapi32.dll",
    "user32.dll",
    "msvcrt.dll",
    "ucrtbase.dll",
    "ntdll.dll",
    "rpcrt4.dll",
    "sechost.dll",
}


def is_allowed(dll_name: str) -> bool:
    low = dll_name.lower()
    if low in ALLOWED_DLLS:
        return True
    if low.startswith("api-ms-win-crt-") and low.endswith(".dll"):
        return True
    if low.startswith("api-ms-win-core-") and low.endswith(".dll"):
        return True
    return False


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <path/to/simpler.exe>", file=sys.stderr)
        return 2

    path = sys.argv[1]
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 0x100 or data[:2] != b"MZ":
        print(f"FAIL: {path} is missing MZ header", file=sys.stderr)
        return 1

    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off : pe_off + 4] != b"PE\x00\x00":
        print(f"FAIL: {path} is missing PE signature", file=sys.stderr)
        return 1

    machine, nsec = struct.unpack_from("<HH", data, pe_off + 4)
    (opt_sz,) = struct.unpack_from("<H", data, pe_off + 20)
    (magic,) = struct.unpack_from("<H", data, pe_off + 24)
    if machine != 0x8664 or magic != 0x020B:
        print(
            f"FAIL: expected PE32+ AMD64 (0x8664/0x020B), got 0x{machine:04X}/0x{magic:04X}",
            file=sys.stderr,
        )
        return 1

    (subsys,) = struct.unpack_from("<H", data, pe_off + 24 + 68)
    imp_rva, _imp_sz = struct.unpack_from("<II", data, pe_off + 24 + 120)

    sections = []
    off = pe_off + 24 + opt_sz
    for _ in range(nsec):
        _name, vsz, va, rsz, rptr = struct.unpack_from("<8sIIII", data, off)
        sections.append((va, max(vsz, rsz), rptr))
        off += 40

    def rva_to_off(rva: int):
        for va, sz, rptr in sections:
            if va <= rva < va + sz:
                return rptr + (rva - va)
        return None

    dlls = []
    if imp_rva:
        cur = rva_to_off(imp_rva)
        while cur is not None and cur + 20 <= len(data):
            oft, ts, fc, nrva, ft = struct.unpack_from("<IIIII", data, cur)
            if (oft, ts, fc, nrva, ft) == (0, 0, 0, 0, 0):
                break
            no = rva_to_off(nrva)
            if no is None:
                print(f"FAIL: invalid import DLL name RVA 0x{nrva:X}", file=sys.stderr)
                return 1
            end = data.index(b"\x00", no)
            dlls.append(data[no:end].decode("ascii", errors="replace"))
            cur += 20

    has_webui = b"Simpler AI" in data
    print(
        f"PE OK: {path} ({len(data)} bytes) machine=0x{machine:04X} "
        f"magic=0x{magic:04X} subsystem={subsys} sections={nsec} webui={has_webui}"
    )
    print(f"Imported DLLs ({len(dlls)}): {', '.join(sorted(dlls, key=str.lower))}")

    bad = [d for d in dlls if not is_allowed(d)]
    if bad:
        print(f"FAIL: disallowed non-system DLL imports: {', '.join(bad)}", file=sys.stderr)
        return 1
    if not has_webui:
        print("FAIL: embedded Web Studio payload not found", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
