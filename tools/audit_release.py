# SPDX-License-Identifier: GPL-2.0-or-later
"""Checks that a Winlanders release folder (or .zip) contains no game code or game data.

    python tools/audit_release.py <release folder or zip> [--dol games/ssa/main.dol ...]
    python tools/audit_release.py --repo <zip of the git tree, e.g. from git archive>

Winlanders ships only its own runtime, the recompiler inputs (data\\<key>\\*.txt: addresses and names), the
headers the game code compiles against (sdk\\), and the compiler (toolchain\\). The game's code is built on
the player's PC from their own disc. This script fails (exit 1) when it finds:
  1. files that must never ship: disc images, main.dol, game DLLs, generated C++, captures and replays;
  2. raw bytes of a local main.dol (64 sampled windows of its code sections, searched in every file);
  3. recompiled game code: a module's function-name table (many long symbol names from symbols.txt in one
     binary; the runtime itself names only the few functions it overrides);
  4. the Wii common key (recognised by its SHA-256; players supply it from their own console);
  5. traces of the build machine: a PDB path with folders, or this PC's user name, computer name or folder.
--repo checks the source tree instead of a release: games/<module>/*.txt and source files are expected there.
With no --dol arguments it uses games/*/main.dol from the source tree, when present.
"""
import argparse
import hashlib
import glob
import os
import random
import re
import struct
import sys
import zipfile

FORBIDDEN_EXT = {".dol", ".wbfs", ".iso", ".rvz", ".wia", ".ciso", ".gcm", ".elf", ".rel", ".dll", ".lib", ".obj",
                 ".pdb", ".png", ".bin", ".wav", ".dds", ".bmp", ".ico", ".jpg", ".sky", ".raw", ".wlax", ".exe"}
COMMON_KEY_SHA256 = bytes.fromhex("de38aeab4fe0c36d828a47e6fd315100e7ce234d3b00aa25e6ad6f5ff2824af8")
FORBIDDEN_DIRS = {"game", "generated", "cache", "captures", "nand", "figures", "bench", "ref", "games"}
TEXT_EXT = {".txt", ".h", ".cpp", ".md", ".ini", ".cmd", ".ps1"}


def load_release(path):
    """{relative path: bytes} for every file of the release."""
    files = {}
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            for n in z.namelist():
                if not n.endswith("/"):
                    files[n.replace("\\", "/")] = z.read(n)
    else:
        for root, _, names in os.walk(path):
            for n in names:
                full = os.path.join(root, n)
                with open(full, "rb") as f:
                    files[os.path.relpath(full, path).replace("\\", "/")] = f.read()
    return files


def dol_code(dol):
    """The DOL's text sections, concatenated."""
    out = bytearray()
    for i in range(7):
        off, size = struct.unpack_from(">I", dol, i * 4)[0], struct.unpack_from(">I", dol, 0x90 + i * 4)[0]
        if size:
            out += dol[off:off + size]
    return bytes(out)


def sample_windows(code, n=64, size=32, seed=1):
    """n windows of `size` bytes with enough distinct bytes to be specific to this code."""
    rnd = random.Random(seed)
    out = []
    for _ in range(n * 50):
        if len(out) == n or len(code) < size:
            break
        o = rnd.randrange(0, len(code) - size) & ~3
        w = code[o:o + size]
        if len(set(w)) >= 16:
            out.append(w)
    return out


def long_symbol_names(symbols_txt, limit=400):
    """Long, specific function names from a dtk symbols.txt (sampled)."""
    names = []
    with open(symbols_txt, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]{15,})\s*=.*type:function", line)
            if m and not m.group(1).startswith(("fn_", "lbl_", "jumptable_", "gap_")):
                names.append(m.group(1).encode())
    random.Random(2).shuffle(names)
    return names[:limit]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("release")
    ap.add_argument("--dol", action="append", default=[])
    ap.add_argument("--symbols", action="append", default=[])
    ap.add_argument("--repo", action="store_true", help="audit a source tree, not a release")
    a = ap.parse_args()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    dols = a.dol or sorted(glob.glob(os.path.join(root, "games", "*", "main.dol")))
    syms = a.symbols or sorted(glob.glob(os.path.join(root, "games", "*", "symbols.txt")))

    files = load_release(a.release)
    problems = []

    # 1. Files that must never ship.
    forbidden_ext = FORBIDDEN_EXT - ({".exe"} if not a.repo else set())
    forbidden_dirs = FORBIDDEN_DIRS - ({"games"} if a.repo else set())
    for rel in files:
        parts = rel.split("/")
        ext = os.path.splitext(rel)[1].lower()
        if ext in forbidden_ext:
            problems.append(f"{rel}: {ext} files must not ship")
        if any(p.lower() in forbidden_dirs for p in parts[:-1]):
            problems.append(f"{rel}: the {parts[0]} folder must not ship")
        if a.repo and parts[0] == "games" and ext not in (".txt", ".md"):
            problems.append(f"{rel}: games/ holds only the recompiler inputs (.txt) and notes (.md)")
        if not a.repo and rel.lower().endswith((".cpp", ".h")) and not rel.lower().startswith("sdk/"):
            problems.append(f"{rel}: source files ship only in sdk/")
        if re.match(r"ppc_recomp\.\d+\.cpp|ppc_module\.cpp|ppc_recomp_shared\.h", parts[-1]):
            problems.append(f"{rel}: generated game code")

    # 2. Raw bytes of the game's code.
    for dol_path in dols:
        with open(dol_path, "rb") as f:
            windows = sample_windows(dol_code(f.read()))
        for rel, data in files.items():
            hits = sum(1 for w in windows if data.find(w) >= 0)
            if hits:
                problems.append(f"{rel}: contains {hits} of {len(windows)} sampled code windows of {dol_path}")

    # 3. Recompiled game code (a module's name table) in a binary.
    for sym_path in syms:
        names = long_symbol_names(sym_path)
        if not names:
            continue
        for rel, data in files.items():
            if os.path.splitext(rel)[1].lower() in TEXT_EXT:
                continue  # data/<key>/symbols.txt carries the names on purpose
            hits = sum(1 for n in names if data.find(n) >= 0)
            if hits > 25:
                problems.append(f"{rel}: holds {hits} of {len(names)} sampled function names from {sym_path} "
                                "(recompiled game code?)")

    # 4. The common key, in any file small enough to be source or data (the toolchain binaries are skipped).
    for rel, data in files.items():
        if len(data) > (8 << 20):
            continue
        sha = hashlib.sha256
        found = any(sha(data[i:i + 16]).digest() == COMMON_KEY_SHA256 for i in range(len(data) - 15))
        if not found:  # written as hex in source: 0xEB, 0x.. or a plain hex string
            hexbytes = bytes(int(h, 16) for h in re.findall(rb"0x([0-9A-Fa-f]{2})", data))
            for run in [hexbytes] + [bytes.fromhex(m.decode()) for m in re.findall(rb"((?:[0-9A-Fa-f]{2}){16,})", data)]:
                if any(sha(run[i:i + 16]).digest() == COMMON_KEY_SHA256 for i in range(len(run) - 15)):
                    found = True
                    break
        if found:
            problems.append(f"{rel}: contains the Wii common key")

    # 5. Traces of the machine that built it: a debug-info (PDB) path with folders in it, or this PC's
    #    user name, computer name or source folder anywhere outside the stock LLVM toolchain.
    here = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
    local = {os.environ.get("USERNAME", ""), os.environ.get("COMPUTERNAME", ""), here, here.replace("\\", "/")}
    local = [s.encode() for s in local if len(s) >= 4]
    for rel, data in files.items():
        if rel.startswith("toolchain/"):
            continue
        for m in re.finditer(rb"RSDS.{20}([^\x00]{1,260})\x00", data, re.S):
            if re.search(rb"[\\/:]", m.group(1)):
                problems.append(f"{rel}: debug-info path names the build folder ({m.group(1).decode(errors='replace')})")
        low = data.lower()
        for s in local:
            if s.lower() in low:
                problems.append(f"{rel}: contains this PC's user name, computer name or folder ({s.decode()})")

    total = sum(len(d) for d in files.values())
    print(f"audited {len(files)} files, {total / 2**20:.1f} MiB, against {len(dols)} DOL(s) and {len(syms)} symbol table(s)")
    if problems:
        print("FAILED:")
        for p in problems:
            print("  " + p)
        return 1
    print("OK: no game code or game data found")
    return 0


if __name__ == "__main__":
    sys.exit(main())
