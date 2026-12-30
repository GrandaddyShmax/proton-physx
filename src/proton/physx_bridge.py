"""Proton PhysX: what the `proton` script of a physx-bridge Proton calls (install.sh adds two lines to it).

    early()                          right after `import os`: defaults for every run
    before_run(proton, session, compatdata)
                                     just before Proton starts the program: prefix setup for PhysX games

Nothing here may stop a game from starting: every step is wrapped, and a failure only means PhysX runs on the
CPU, as it would without physx-bridge. Messages go to stderr (Steam's console, Proton logs) and to
~/.cache/physx-bridge/proton.log. Python 3.9+ (the Steam runtime's).
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.request

# PhysX System Software 9.23.1019: maps the PhysX 2.x versions games ship to CUDA 6.5 cores the bridge runs.
# Same file and checksum as winetricks' "physx" verb.
PHYSX_URL = "https://us.download.nvidia.com/Windows/9.23.1019/PhysX_9.23.1019_SystemSoftware.exe"
PHYSX_SHA256 = "9b42b84e881769d681e09f62a1b51532616b2e6a2d5d99d0ccae6eb5fbbc208c"
PHYSX_FILE = "PhysX_9.23.1019_SystemSoftware.exe"
PHYSX_VERSION = 9231019  # "PhysX Version" in HKLM\Software\AGEIA Technologies, written by that installer

# video memory reported to old games through DirectDraw (see early())
VIDEO_MEMORY_MB = 2047

# a game folder with any of these runs PhysX 2.x (case-insensitive). The last two are the SDK's other
# 2.x libraries: a game can ship them and no loader of its own, leaving the core to the system-wide PhysX
# System Software (Batman: Arkham Asylum does, and its installer puts 9.09 from 2009 in the prefix).
# PhysX 3 spells them PhysX3Extensions / PhysX3Cooking, so those games stay out of this set.
PHYSX_DLLS = {"physxloader.dll", "physxcore.dll", "physxdevice.dll", "physxextensions.dll", "nxcooking.dll"}


def _cache_dir():
    base = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    return os.path.join(base, "physx-bridge")


def log(msg):
    line = "physx-bridge: " + msg
    print(line, file=sys.stderr, flush=True)
    try:
        os.makedirs(_cache_dir(), exist_ok=True)
        with open(os.path.join(_cache_dir(), "proton.log"), "a") as f:
            f.write(time.strftime("%Y-%m-%d %H:%M:%S ") + msg + "\n")
    except OSError:
        pass


def _is_amd_gpu():
    try:
        for entry in os.listdir("/sys/class/drm"):
            if not (entry.startswith("card") or entry.startswith("renderD")):
                continue
            path = os.path.join("/sys/class/drm", entry, "device", "vendor")
            try:
                with open(path) as f:
                    if f.read().strip().lower() == "0x1002":
                        return True
            except OSError:
                pass
    except OSError:
        pass
    return False


def _ensure_override(env, name, value):
    overrides = env.get("WINEDLLOVERRIDES", "")
    for entry in overrides.split(";"):
        key = entry.split("=", 1)[0].strip().lower()
        if key in (name, name + ".dll"):
            return
    env["WINEDLLOVERRIDES"] = name + "=" + value + (";" + overrides if overrides else "")


def _copy_file(src, dst):
    if not os.path.isfile(dst) or os.path.getsize(dst) != os.path.getsize(src) or \
            os.path.getmtime(dst) < os.path.getmtime(src):
        shutil.copy2(src, dst)


def early():
    """Defaults for every run; the user's own environment wins."""
    try:
        # 32-bit games in a 64-bit process, where the 64-bit CUDA bridge can serve them
        os.environ.setdefault("PROTON_USE_WOW64", "1")
        if "PHYSX_BRIDGE_DRIVER" not in os.environ and _is_amd_gpu():
            os.environ["PHYSX_BRIDGE_DRIVER"] = "zluda"
        if os.environ.get("PHYSX_BRIDGE_DRIVER") == "zluda":
            here = os.path.dirname(os.path.abspath(__file__))
            zluda_dir = os.path.join(here, "files", "lib", "wine", "x86_64-unix", "physx-zluda")
            if os.path.isdir(zluda_dir):
                libpath = os.environ.get("LD_LIBRARY_PATH", "")
                parts = [p for p in libpath.split(":") if p]
                if zluda_dir not in parts:
                    os.environ["LD_LIBRARY_PATH"] = ":".join([zluda_dir] + parts) if parts else zluda_dir
                os.environ.setdefault("PHYSX_BRIDGE_ZLUDA", os.path.join(zluda_dir, "libnvcuda.so"))
                os.environ.setdefault("PHYSX_BRIDGE_HIP", os.path.join(zluda_dir, "libamdhip64.so.7"))
        # the bridge's log: a few lines per session (PHYSX_BRIDGE_LOG=0 turns it off)
        os.environ.setdefault("PHYSX_BRIDGE_LOG", "1")
        # Video memory as DirectDraw (Wine's wined3d) reports it, which old games read to pick their detail level:
        # at most 2047 MB, the most whose byte count fits a signed 32-bit int. Wine reports up to ~4 GB, which
        # wraps to 0 in 32-bit arithmetic (Mirror's Edge then picks its lowest preset, PhysX off). DXVK's
        # Direct3D is not affected.
        d3d_config = os.environ.get("WINE_D3D_CONFIG", "")
        if "VideoMemorySize" not in d3d_config:
            os.environ["WINE_D3D_CONFIG"] = (d3d_config + "," if d3d_config else "") + "VideoMemorySize=" + \
                str(VIDEO_MEMORY_MB)
        # our cudart32_65.dll instead of the one PhysX ships, and our nvcuda.dll instead of Wine's stub
        _ensure_override(os.environ, "cudart32_65", "b")
        _ensure_override(os.environ, "nvcuda", "b")
    except Exception as e:  # never break Proton
        log("early setup failed: %r" % (e,))


def _uses_physx(folder, max_depth=4):
    """True if the game folder (or a subfolder up to max_depth) has PhysX 2.x DLLs."""
    folder = os.path.abspath(folder)
    base_depth = folder.rstrip(os.sep).count(os.sep)
    for root, dirs, files in os.walk(folder):
        if root.count(os.sep) - base_depth >= max_depth:
            dirs[:] = []
        if any(f.lower() in PHYSX_DLLS for f in files):
            return True
    return False


def _installed_physx_version(prefix_dir):
    """The "PhysX Version" the prefix's registry has, 0 if none."""
    try:
        with open(os.path.join(prefix_dir, "system.reg"), encoding="utf-8", errors="replace") as f:
            reg = f.read()
    except OSError:
        return 0
    best = 0
    for key in re.finditer(r"^\[Software\\\\(?:Wow6432Node\\\\)?AGEIA Technologies\][^\n]*\n(.*?)(?=^\[|\Z)",
                           reg, re.M | re.S):
        m = re.search(r'^"PhysX Version"=dword:([0-9a-fA-F]+)', key.group(1), re.M)
        if m:
            best = max(best, int(m.group(1), 16))
    return best


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def _physx_installer():
    """A verified copy of NVIDIA's installer: cached, or downloaded once from NVIDIA."""
    candidates = [os.path.join(_cache_dir(), PHYSX_FILE),
                  os.path.join(os.path.expanduser("~"), ".cache", "winetricks", "physx", PHYSX_FILE)]
    for path in candidates:
        if os.path.isfile(path) and _sha256(path) == PHYSX_SHA256:
            return path
    target = candidates[0]
    log("downloading PhysX System Software 9.23.1019 from NVIDIA (once, ~28 MB)")
    os.makedirs(_cache_dir(), exist_ok=True)
    tmp = target + ".part"
    with urllib.request.urlopen(PHYSX_URL, timeout=60) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f)
    if _sha256(tmp) != PHYSX_SHA256:
        os.unlink(tmp)
        raise RuntimeError("downloaded installer has the wrong checksum")
    os.replace(tmp, target)
    return target


def _install_physx(proton, session, prefix_dir, live=False):
    installer = _physx_installer()
    log("installing PhysX System Software 9.23.1019 into this prefix (one time, a few seconds)")
    env = dict(session.env)
    subprocess.run([proton.wine_bin, installer, "/s"], env=env, check=False)
    if live:
        # Prefix is in use (EA App running): wineserver -w would wait forever for it.
        for _ in range(10):
            if _installed_physx_version(prefix_dir) >= PHYSX_VERSION:
                break
            time.sleep(0.5)
    else:
        subprocess.run([proton.wineserver_bin, "-w"], env=env, check=False)
    version = _installed_physx_version(prefix_dir)
    if version >= PHYSX_VERSION:
        log("PhysX System Software installed")
    else:
        log("PhysX System Software did not install (registry says %d); PhysX will use the CPU" % version)


def _place_nvapi(proton, prefix_dir, force_wrapper, session):
    """Our nvapi.dll wrapper loads Proton's DXVK-NVAPI as nvapi_dxvk.dll from the same folder."""
    dst_dir = os.path.join(prefix_dir, "drive_c", "windows", "syswow64")
    if not os.path.isdir(dst_dir):
        return
    if not force_wrapper and not os.path.isfile(os.path.join(dst_dir, "nvapi.dll")):
        return  # nvapi is off for this game (Proton's "disablenvapi")
    for sub in ("nvapi", "nvidia-libs/nvapi"):
        src_dir = os.path.join(proton.lib_dir, "wine", sub, "i386-windows")
        src_dxvk = os.path.join(src_dir, "nvapi_dxvk.dll")
        src_wrap = os.path.join(src_dir, "nvapi.dll")
        if not os.path.isfile(src_dxvk) and not os.path.isfile(src_wrap):
            continue
        if os.path.isfile(src_dxvk):
            _copy_file(src_dxvk, os.path.join(dst_dir, "nvapi_dxvk.dll"))
        if force_wrapper and os.path.isfile(src_wrap):
            _copy_file(src_wrap, os.path.join(dst_dir, "nvapi.dll"))
            _ensure_override(session.env, "nvapi", "n")
        return


def _ensure_prefix_libs(proton, prefix_dir):
    # runinprefix skips setup_prefix(), so the prefix still has the old builtins.
    syswow64 = os.path.join(prefix_dir, "drive_c", "windows", "syswow64")
    if not os.path.isdir(syswow64):
        return
    lib32 = os.path.join(proton.lib_dir, "wine", "i386-windows")
    src = os.path.join(lib32, "nvcuda.dll")
    dst = os.path.join(syswow64, "nvcuda.dll")
    if os.path.isfile(src):
        if os.path.islink(dst):
            try:
                os.unlink(dst)
            except OSError:
                pass
        _copy_file(src, dst)
    src = os.path.join(lib32, "cudart32_65.dll")
    dst = os.path.join(syswow64, "cudart32_65.dll")
    if os.path.isfile(src) and not (os.path.islink(dst) and os.path.realpath(dst) == os.path.realpath(src)):
        try:
            if os.path.lexists(dst):
                os.unlink(dst)
            os.symlink(os.path.abspath(src), dst)
        except OSError:
            _copy_file(src, dst)


def before_run(proton, session, compatdata):
    """Called just before Proton starts the program."""
    try:
        verb = sys.argv[1] if len(sys.argv) > 1 else ""
        if len(sys.argv) < 3 or verb not in ("waitforexitandrun", "run", "runinprefix"):
            return  # not a game launch
        exe = sys.argv[2].strip().strip('"')
        if not exe or "iscriptevaluator" in exe.lower() or exe.lower().startswith(("origin", "http")):
            return
        live = verb == "runinprefix"
        if live and not (os.path.isfile(exe) and exe.lower().endswith((".exe", ".bat", ".cmd"))):
            return
        prefix_dir = compatdata.prefix_dir
        zluda = session.env.get("PHYSX_BRIDGE_DRIVER", os.environ.get("PHYSX_BRIDGE_DRIVER")) == "zluda"
        _place_nvapi(proton, prefix_dir, zluda, session)
        if live:
            _ensure_prefix_libs(proton, prefix_dir)
        if session.env.get("WINEARCH") != "wow64":
            log("PROTON_USE_WOW64 is off: GPU PhysX needs it (PhysX will use the CPU)")
            return
        version = _installed_physx_version(prefix_dir)
        if version >= PHYSX_VERSION:
            return  # this prefix is set up already
        game_dir = session.env.get("STEAM_COMPAT_INSTALL_PATH") or \
            os.environ.get("STEAM_COMPAT_INSTALL_PATH")  # Steam sets it for game launches
        if not game_dir:
            # Non-Steam launchers (Lutris, Heroic): the launched exe's folder is the game folder.
            game_dir = os.path.dirname(os.path.abspath(exe))
        # Either the game ships PhysX 2.x itself, or an older System Software is in this prefix already:
        # only a PhysX game's Steam install script puts one there (Batman: Arkham Asylum 9.09 from 2009,
        # Metro 2033 9.10 from 2010), and those cores are far too old to reach the GPU through the bridge.
        if version > 0 or (game_dir and os.path.isdir(game_dir) and _uses_physx(game_dir)):
            _install_physx(proton, session, prefix_dir, live)
    except Exception as e:  # never break the game launch
        log("prefix setup failed: %r (PhysX will use the CPU)" % (e,))
