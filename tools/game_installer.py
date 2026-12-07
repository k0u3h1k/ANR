#!/usr/bin/env python3
"""Game Auto-Detector & ANR / OptiScaler Installer.

Scans Steam, Epic Games, GOG, and custom folders to detect installed games, identifies
their upscaling and frame generation capabilities (DLSS, DLSS-G, FSR, XeSS, OptiScaler),
and automates 1-click installation and configuration of ANR FG and nr-record.

Usage:
    python tools/game_installer.py --scan
    python tools/game_installer.py --install <game_number_or_path> [--upscaler xess|dlss|fsr]
    python tools/game_installer.py --uninstall <game_number_or_path>
"""

import argparse
import json
import os
import re
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parent


def _iter_steam_roots():
    candidates = [
        Path(r"C:\Program Files (x86)\Steam"),
        Path(r"C:\Program Files\Steam"),
        Path.home() / ".local/share/Steam",
        Path.home() / ".steam/steam",
        Path.home() / ".steam/root",
    ]
    if sys.platform == "win32":
        try:
            import winreg
            reg_paths = [
                (winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam", "SteamPath"),
                (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Valve\Steam", "InstallPath"),
                (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Valve\Steam", "InstallPath"),
            ]
            for hive, subkey, value_name in reg_paths:
                try:
                    with winreg.OpenKey(hive, subkey) as key:
                        val, _ = winreg.QueryValueEx(key, value_name)
                        if val:
                            candidates.insert(0, Path(val))
                except OSError:
                    pass
        except ImportError:
            pass
    return candidates


def get_steam_libraries():
    libraries = []
    for c in _iter_steam_roots():
        vdf = c / "steamapps" / "libraryfolders.vdf"
        if vdf.is_file():
            try:
                content = vdf.read_text(encoding="utf-8", errors="ignore")
                for match in re.finditer(r'"path"\s+"([^"]+)"', content):
                    p = Path(match.group(1).replace("\\\\", "\\"))
                    common = p / "steamapps" / "common"
                    if common.is_dir():
                        libraries.append(common)
            except Exception:
                pass
        common = c / "steamapps" / "common"
        if common.is_dir() and common not in libraries:
            libraries.append(common)
    return list(dict.fromkeys(libraries))


def get_gog_games():
    games = []
    if sys.platform != "win32":
        return games
    try:
        import winreg
        for subkey in (r"SOFTWARE\WOW6432Node\GOG.com\Games", r"SOFTWARE\GOG.com\Games"):
            try:
                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, subkey) as root:
                    count = winreg.QueryInfoKey(root)[0]
                    for i in range(count):
                        gid = winreg.EnumKey(root, i)
                        with winreg.OpenKey(root, gid) as gkey:
                            loc, _ = winreg.QueryValueEx(gkey, "path")
                            name, _ = winreg.QueryValueEx(gkey, "gameName")
                            if loc and Path(loc).is_dir():
                                games.append((name, Path(loc)))
            except OSError:
                pass
    except ImportError:
        pass
    return games


def get_epic_games():
    games = []
    manifest_dir = Path(r"C:\ProgramData\Epic\EpicGamesLauncher\Data\Manifests")
    if manifest_dir.is_dir():
        for item in manifest_dir.glob("*.item"):
            try:
                data = json.loads(item.read_text(encoding="utf-8", errors="ignore"))
                loc = data.get("InstallLocation")
                name = data.get("DisplayName", Path(loc).name if loc else "Unknown")
                if loc and Path(loc).is_dir():
                    games.append((name, Path(loc)))
            except Exception:
                pass
    return games


_SKIP_DIRS = ("paks", "content", "data", "music", "sound", "textures", "movies", "assets", "locales", "shadercache", ".git")
_SKIP_EXES = ("crash", "reporter", "unins", "setup", "helper", "eac", "battleye", "easyanticheat", "redist", "vcredist", "dxsetup", "bootstrap")


def _select_primary_exe(folder: Path, exes):
    valid = [e for e in exes if not any(x in e.name.lower() for x in _SKIP_EXES)]
    if not valid:
        return None
    folder_low = folder.name.lower().replace(" ", "")

    def score(p: Path):
        n = p.name.lower()
        return (
            0 if "win64-shipping" in n else 1,
            0 if "launcher" not in n else 1,
            0 if folder_low[:6] in n.replace(" ", "") else 1,
            len(p.parts),
        )

    return min(valid, key=score)


def probe_game_folder(folder):
    info = {
        "optiscaler": False,
        "optiscaler_ini": None,
        "nr_record": False,
        "anr_fg": False,
        "dlss": False,
        "dlssg": False,
        "fsr": False,
        "xess": False,
        "exe": None,
    }

    try:
        # Scan game root and binary directories up to depth 3 (handles UE Binaries/Win64 layouts)
        scan_dirs = [folder]
        for sub in folder.iterdir():
            if not sub.is_dir() or any(ign in sub.name.lower() for ign in _SKIP_DIRS):
                continue
            scan_dirs.append(sub)
            for sub2 in sub.iterdir():
                if not sub2.is_dir() or any(ign in sub2.name.lower() for ign in _SKIP_DIRS):
                    continue
                scan_dirs.append(sub2)
                for sub3 in sub2.iterdir():
                    if sub3.is_dir() and not any(ign in sub3.name.lower() for ign in _SKIP_DIRS):
                        scan_dirs.append(sub3)

        exes = []
        for d in scan_dirs:
            for p in d.iterdir():
                if not p.is_file():
                    continue
                name_lower = p.name.lower()
                if name_lower.endswith(".exe"):
                    exes.append(p)
                elif name_lower == "optiscaler.ini":
                    info["optiscaler"] = True
                    info["optiscaler_ini"] = p
                elif name_lower == "nvngx_dlssg.dll":
                    if "apex neural rendering" in str(p).lower():
                        info["anr_fg"] = True
                    elif "nr-record" in str(p).lower():
                        info["nr_record"] = True
                    else:
                        info["dlssg"] = True
                elif name_lower == "nvngx_dlss.dll":
                    info["dlss"] = True
                elif "fidelityfx" in name_lower or name_lower.startswith("ffx_"):
                    info["fsr"] = True
                elif name_lower == "libxess.dll":
                    info["xess"] = True
        info["exe"] = _select_primary_exe(folder, exes)
    except Exception:
        pass

    return info


class DetectedGame:
    """Represents a discovered game and its executable path and features."""
    def __init__(self, name: str, install_dir: Path, exe_name: str = "", source: str = "custom", meta: dict = None):
        self.name = name
        self.install_dir = Path(install_dir)
        self.path = self.install_dir
        self.exe_name = exe_name
        self.source = source
        self.platform = source.capitalize()
        self.meta = meta or {}

    @property
    def exe_path(self):
        return (self.install_dir / self.exe_name).resolve() if self.exe_name else None

    @property
    def exe_dir(self):
        return self.exe_path.parent if self.exe_path else self.install_dir

    def __getitem__(self, key):
        if key == "name":
            return self.name
        if key in ("path", "install_dir"):
            return self.install_dir
        if key in ("platform", "source"):
            return self.platform
        if key == "meta":
            return self.meta
        if key == "exe_name":
            return self.exe_name
        raise KeyError(key)

    def __repr__(self):
        return f"<DetectedGame {self.name} [{self.source}] ({self.install_dir})>"


def _rel_exe(root: Path, meta: dict) -> str:
    exe = meta.get("exe")
    if not exe:
        return ""
    try:
        return exe.relative_to(root).as_posix()
    except ValueError:
        return exe.name


def scan_steam_games():
    games = []
    steam_libs = get_steam_libraries()
    for lib in steam_libs:
        if not lib.is_dir():
            continue
        for game_dir in lib.iterdir():
            if game_dir.is_dir():
                meta = probe_game_folder(game_dir)
                games.append(DetectedGame(
                    name=game_dir.name,
                    install_dir=game_dir,
                    exe_name=_rel_exe(game_dir, meta),
                    source="steam",
                    meta=meta,
                ))
    return games


def scan_epic_games():
    games = []
    for name, path in get_epic_games():
        meta = probe_game_folder(path)
        games.append(DetectedGame(
            name=name,
            install_dir=path,
            exe_name=_rel_exe(path, meta),
            source="epic",
            meta=meta,
        ))
    return games


def scan_gog_games():
    games = []
    for name, path in get_gog_games():
        meta = probe_game_folder(path)
        games.append(DetectedGame(
            name=name,
            install_dir=path,
            exe_name=_rel_exe(path, meta),
            source="gog",
            meta=meta,
        ))
    return games


def scan_games(extra_dirs=None):
    results = scan_steam_games() + scan_epic_games() + scan_gog_games()
    if extra_dirs:
        for ed in extra_dirs:
            p = Path(ed)
            if p.is_dir():
                meta = probe_game_folder(p)
                results.append(DetectedGame(
                    name=p.name,
                    install_dir=p,
                    exe_name=_rel_exe(p, meta),
                    source="custom",
                    meta=meta,
                ))
    return results


def upsert_ini_key(content: str, key: str, value: str, section: str = None, sep: str = "=") -> str:
    """Update an active or commented key in an INI file, or insert it into [section] / EOF."""
    k_re = re.escape(key)
    replacement = f"{key}{sep}{value}"
    active_pat = re.compile(rf"(?im)^[ \t]*{k_re}[ \t]*=.*$")
    if active_pat.search(content):
        return active_pat.sub(lambda _: replacement, content, count=1)

    commented_pat = re.compile(rf"(?im)^[ \t]*[;#][ \t]*{k_re}[ \t]*=.*$")
    if commented_pat.search(content):
        return commented_pat.sub(lambda _: replacement, content, count=1)

    if section:
        sec_pat = re.compile(rf"(?im)^[ \t]*\[{re.escape(section)}\][ \t]*\r?$")
        m = sec_pat.search(content)
        if m:
            pos = m.end()
            return content[:pos] + f"\n{replacement}" + content[pos:]
        tail = "" if (not content or content.endswith("\n")) else "\n"
        return content + f"{tail}\n[{section}]\n{replacement}\n"

    tail = "" if (not content or content.endswith("\n")) else "\n"
    return content + f"{tail}{replacement}\n"


def find_optiscaler_ini(game_path: Path):
    opti_ini = game_path / "OptiScaler.ini"
    if opti_ini.exists():
        return opti_ini
    for pattern in ("*/OptiScaler.ini", "*/*/OptiScaler.ini", "*/*/*/OptiScaler.ini"):
        found = list(game_path.glob(pattern))
        if found:
            return found[0]
    return None


def _deploy_built_binaries(dest_record: Path):
    """Copy compiled capture DLLs and shader kernels when built locally."""
    bin_dirs = [
        REPO_ROOT / "build" / "bin",
        REPO_ROOT / "build" / "bin" / "Release",
        REPO_ROOT / "build" / "Release",
        REPO_ROOT / "bazel-bin" / "record" / "capture",
    ]
    for name, sub in (("nvngx_dlssg.dll", "dlssg"), ("nr_record_sr.dll", "dlss")):
        for d in bin_dirs:
            cand = d / name
            if cand.is_file():
                target = dest_record / sub / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(cand, target)
                print(f"[+] Deployed {name} -> {target}")
                break

    kernel_dir = REPO_ROOT / "bazel-bin" / "record"
    if kernel_dir.is_dir():
        for ext in ("*.dxil", "*.spv"):
            for k in kernel_dir.glob(ext):
                sub = "dlssg" if k.suffix == ".spv" else None
                targets = [dest_record / "dlssg" / "kernels"] if sub else [dest_record / "dlssg" / "kernels", dest_record / "dlss" / "kernels"]
                for t in targets:
                    t.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(k, t / k.name)


def install_into_game(game_path, upscaler=None, fg_provider=None):
    game_path = Path(game_path).resolve()
    if not game_path.is_dir():
        sys.exit(f"Error: {game_path} is not a valid directory.")

    found_ini = find_optiscaler_ini(game_path)
    if found_ini:
        opti_ini = found_ini
        game_path = opti_ini.parent
    else:
        opti_ini = game_path / "OptiScaler.ini"
    opti_dir = game_path / "OptiScaler"

    if not opti_ini.exists() or not opti_dir.is_dir():
        print(f"[!] Warning: OptiScaler not detected in '{game_path}'.")
        print("    ANR FG requires OptiScaler to hook into games.")
        print("    Please install OptiScaler (or the ANR FG Full Package) into the game's executable directory first.")
        return False

    # Backup OptiScaler.ini
    backup_dir = opti_dir / "nr_record_backup"
    backup_dir.mkdir(parents=True, exist_ok=True)
    backup_ini = backup_dir / "OptiScaler.ini"
    if not backup_ini.exists():
        shutil.copy2(opti_ini, backup_ini)
        print(f"[+] Created original backup -> {backup_ini}")

    # Copy nr-record capture files & built binaries
    src_record = REPO_ROOT / "record" / "capture"
    dest_record = opti_dir / "custom" / "nr-record"
    dest_record.mkdir(parents=True, exist_ok=True)
    _deploy_built_binaries(dest_record)

    # Check for ANR FG DLL for dlssg forward
    anr_dll = opti_dir / "custom" / "Apex Neural Rendering FG" / "dlssg" / "nvngx_dlssg.dll"
    if fg_provider == "nvidia":
        fg_forward_val = "nvidia"
        fg_forward_name = "NVIDIA DLSS-G"
    elif anr_dll.exists():
        fg_forward_val = r"..\..\Apex Neural Rendering FG\dlssg\nvngx_dlssg.dll"
        fg_forward_name = "ANR FG"
    elif fg_provider == "anr":
        fg_forward_val = ""
        fg_forward_name = "Real frames / OptiScaler FG (ANR FG DLL not installed)"
    else:
        fg_forward_val = "nvidia"
        fg_forward_name = "NVIDIA DLSS-G (fallback)"

    # Configure dlssg/nr_record.ini
    dest_dlssg_ini = dest_record / "dlssg" / "nr_record.ini"
    dest_dlssg_ini.parent.mkdir(parents=True, exist_ok=True)
    src_ini = src_record / "nr_record.ini"
    if not dest_dlssg_ini.exists() and src_ini.exists():
        text = src_ini.read_text(encoding="utf-8")
    elif dest_dlssg_ini.exists():
        text = dest_dlssg_ini.read_text(encoding="utf-8")
    else:
        text = "record_key = F6\ncapture_key = F9\ncapture_frames = 8\n"
    text = upsert_ini_key(text, "forward", fg_forward_val, sep=" = ")
    dest_dlssg_ini.write_text(text, encoding="utf-8")
    print(f"[+] Deployed and configured -> {dest_dlssg_ini} (Forward: {fg_forward_name})")

    # Configure dlss/nr_record.ini for SR / RR capture & ANR native upscaling
    dest_sr_ini = dest_record / "dlss" / "nr_record.ini"
    dest_sr_ini.parent.mkdir(parents=True, exist_ok=True)
    src_sr_ini = src_record / "nr_record_sr.ini"
    if not dest_sr_ini.exists() and src_sr_ini.exists():
        sr_text = src_sr_ini.read_text(encoding="utf-8")
    elif dest_sr_ini.exists():
        sr_text = dest_sr_ini.read_text(encoding="utf-8")
    else:
        sr_text = "record_key = F6\ncapture_key = F9\ncapture_frames = 8\nrecord_output = 1\n"

    sr_forward_map = {
        "anr": "anr",
        "anr-sr": "anr",
        "anr-rr": "anr-rr",
        "xess": "xess",
        "dlss": "nvidia",
        "fsr21": "ffx",
        "fsr22": "ffx",
        "fsr31": "ffx",
    }
    if upscaler:
        sr_forward = sr_forward_map.get(upscaler, "auto")
        sr_text = upsert_ini_key(sr_text, "forward", sr_forward, sep=" = ")
    dest_sr_ini.write_text(sr_text, encoding="utf-8")

    # Update OptiScaler.ini cleanly (handles active, commented, or missing keys)
    ini_content = opti_ini.read_text(encoding="utf-8", errors="ignore")
    ini_content = upsert_ini_key(ini_content, "FGNvngxReplacement", "nr-record", section="FrameGen")

    if upscaler:
        opti_upscaler = "nr-record" if upscaler in ("anr", "anr-sr", "anr-rr") else upscaler
        ini_content = upsert_ini_key(ini_content, "Dx12Upscaler", opti_upscaler, section="Upscalers")
        print(f"[+] Configured Dx12Upscaler = {opti_upscaler} (SR forward: {sr_forward}) in OptiScaler.ini")

    opti_ini.write_text(ini_content, encoding="utf-8")
    print(f"[✓] Successfully configured OptiScaler in: {game_path}")
    print("    - Frame Generation Hook: FGNvngxReplacement=nr-record")
    print(f"    - FG Forward Target: {fg_forward_name}")
    print("    - Hotkeys: F6 = Start/Stop Recording, F9 = Capture 8 Frames")
    return True


def uninstall_from_game(game_path):
    game_path = Path(game_path).resolve()
    found_ini = find_optiscaler_ini(game_path)
    if found_ini:
        opti_ini = found_ini
        game_path = opti_ini.parent
    else:
        opti_ini = game_path / "OptiScaler.ini"

    opti_dir = game_path / "OptiScaler"
    backup_ini = opti_dir / "nr_record_backup" / "OptiScaler.ini"

    if backup_ini.exists():
        shutil.copy2(backup_ini, opti_ini)
        print("[+] Restored original OptiScaler.ini from backup.")
    else:
        if opti_ini.exists():
            text = opti_ini.read_text(encoding="utf-8", errors="ignore")
            text = re.sub(r'(?im)^\s*FGNvngxReplacement\s*=\s*nr-record', 'FGNvngxReplacement=auto', text)
            opti_ini.write_text(text, encoding="utf-8")
            print("[+] Reset FGNvngxReplacement=auto in OptiScaler.ini.")

    dest_record = opti_dir / "custom" / "nr-record"
    if dest_record.is_dir():
        shutil.rmtree(dest_record)
        print(f"[+] Removed {dest_record}")

    print(f"[✓] Uninstalled nr-record from {game_path}.")
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--scan", "-s", action="store_true", help="Scan and list installed games with feature detection")
    parser.add_argument("--install", "-i", help="Game number from scan, or full folder path to install into")
    parser.add_argument("--uninstall", "-u", help="Game number from scan, or full folder path to uninstall from")
    parser.add_argument("--upscaler", choices=("anr", "anr-sr", "anr-rr", "xess", "dlss", "fsr21", "fsr22", "fsr31"),
                        help="Configure primary upscaler in OptiScaler.ini (Recommended: 'anr' / 'anr-rr', or 'xess' for Intel Arc)")
    parser.add_argument("--fg-provider", choices=("anr", "nvidia", "auto"),
                        help="Frame generation forward target for dlssg/nr_record.ini")
    parser.add_argument("--path", "-p", type=Path, help="Additional custom directory to scan")

    args = parser.parse_args()

    custom_dirs = [args.path] if args.path else []
    games = scan_games(custom_dirs)

    if args.install:
        target = args.install
        if target.isdigit() and 1 <= int(target) <= len(games):
            target = games[int(target) - 1]["path"]
        install_into_game(target, args.upscaler, args.fg_provider)
        return

    if args.uninstall:
        target = args.uninstall
        if target.isdigit() and 1 <= int(target) <= len(games):
            target = games[int(target) - 1]["path"]
        uninstall_from_game(target)
        return

    # Default / Scan display
    print(f"\n{'='*75}")
    print(f"  ANR & OptiScaler Game Detector — Found {len(games)} Games")
    print(f"{'='*75}\n")

    for idx, g in enumerate(games, 1):
        m = g["meta"]
        tags = []
        if m["optiscaler"]:
            tags.append("OptiScaler: YES")
        if m["anr_fg"]:
            tags.append("ANR FG: YES")
        if m["nr_record"]:
            tags.append("nr-record: INSTALLED")
        if m["dlss"]:
            tags.append("DLSS")
        if m["dlssg"]:
            tags.append("DLSS-G")
        if m["fsr"]:
            tags.append("FSR")
        if m["xess"]:
            tags.append("XeSS")

        tag_str = f" [{', '.join(tags)}]" if tags else " [No upscaler DLLs detected]"
        print(f"  [{idx:2d}] {g['name']} ({g['platform']}){tag_str}")
        print(f"       Folder: {g['path']}")

    print("\nTo install into a game:")
    print("  python tools/game_installer.py --install <number_or_path> [--upscaler xess]")
    print("\nTo uninstall:")
    print("  python tools/game_installer.py --uninstall <number_or_path>\n")


if __name__ == "__main__":
    main()
