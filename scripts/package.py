#!/usr/bin/env python3
"""Make a checksummed ARM bundle plus the Inkline source used to build it."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent.parent
DJVU_ARCHIVE_NAME = "djvulibre-3.5.30.tar.gz"
DJVU_SHA256 = "ee5e457d4cfebe566f94b99e5e3d3cc7f5c79ddb741c2ac2ba2e456f00329644"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def repository_files():
    """Return tracked paths so local drafts and build debris never enter a release."""
    try:
        output = subprocess.check_output(
            ["git", "-C", str(ROOT), "ls-files", "-z"], stderr=subprocess.DEVNULL
        )
    except (FileNotFoundError, subprocess.CalledProcessError):
        return None, None
    files = {Path(value.decode()) for value in output.split(b"\0") if value}
    directories = {Path(".")}
    for path in files:
        directories.update(path.parents)
    return files, directories


def repository_snapshot(destination):
    """Extract HEAD so unrelated working-tree edits cannot enter a release."""
    try:
        commit = subprocess.check_output(
            ["git", "-C", str(ROOT), "rev-parse", "HEAD"], stderr=subprocess.DEVNULL
        ).decode().strip()
        archive = subprocess.check_output(
            ["git", "-C", str(ROOT), "archive", "--format=tar", commit],
            stderr=subprocess.DEVNULL,
        )
    except (FileNotFoundError, subprocess.CalledProcessError):
        tracked_files, tracked_directories = repository_files()
        return ROOT, tracked_files, tracked_directories, None
    destination.mkdir()
    # The tar stream is produced from this repository's own object database.
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:") as source:
        source.extractall(destination)
    return destination, None, None, commit


def copy_repository_tree(repository_root, name, destination, tracked_files):
    source = repository_root / name
    if tracked_files is None:
        shutil.copytree(source, destination)
        return
    destination.mkdir()
    for relative in sorted(path for path in tracked_files if path.is_relative_to(name)):
        path = ROOT / relative
        if not path.is_file():
            continue
        output = destination / relative.relative_to(name)
        output.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--outpost-bundle", type=Path,
                        help="Include an Outpost modem bundle built with its package.py")
    args = parser.parse_args()
    binary = ROOT / "build/tablet/inkline"
    if not binary.is_file() or binary.read_bytes()[:20] != bytes.fromhex("7f454c4601010100000000000000000002002800"):
        raise SystemExit("Build the ARM application first: scripts/build-tablet.sh")
    build_inputs = ["CMakeLists.txt", "cmake", "include", "patches", "src", "toolchains"]
    try:
        subprocess.run(
            ["git", "-C", str(ROOT), "rev-parse", "--is-inside-work-tree"],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
    except (FileNotFoundError, subprocess.CalledProcessError):
        clean = True
    else:
        clean = subprocess.run(
            ["git", "-C", str(ROOT), "diff", "--quiet", "HEAD", "--", *build_inputs],
            check=False,
        ).returncode == 0
    if not clean:
        raise SystemExit("Commit terminal build-source changes and rebuild before packaging")
    dist = ROOT / "build/dist"
    dist.mkdir(parents=True, exist_ok=True)
    djvu_source = ROOT / "dependency-sources" / DJVU_ARCHIVE_NAME
    if not djvu_source.is_file():
        djvu_source = ROOT / ".cache/djvulibre" / DJVU_ARCHIVE_NAME
    if not djvu_source.is_file() or digest(djvu_source) != DJVU_SHA256:
        raise SystemExit(f"Missing or changed pinned DjVuLibre source: {DJVU_ARCHIVE_NAME}")
    with tempfile.TemporaryDirectory(prefix=".package-", dir=dist) as temp:
        repository_root, tracked_files, tracked_directories, source_commit = repository_snapshot(
            Path(temp) / "committed"
        )
        version = re.search(
            r"project\(inkline VERSION ([0-9.]+)",
            (repository_root / "CMakeLists.txt").read_text(),
        )[1]
        stage = Path(temp) / "inkline"
        stage.mkdir()
        shutil.copy2(binary, stage / "inkline")
        shutil.copy2(ROOT / "build/tablet/inkline-hotkey", stage / "inkline-hotkey")
        shutil.copy2(ROOT / "build/tablet/inkline-battery", stage / "inkline-battery")
        shutil.copy2(ROOT / "build/tablet/inkline-wifi", stage / "inkline-wifi")
        copy_repository_tree(repository_root, "assets", stage / "assets", tracked_files)
        for name in ["install-device.sh", "uninstall-device.sh", "install-manual.sh", "run-session.sh", "inkline-launcher", "inkline.service", "inkline-hotkey.service", "hotkey-service.sh", "shortcut-launch.sh", "shortcut-epaper.sh", "shortcut-restore.sh", "power-control.sh"]:
            shutil.copy2(repository_root / "scripts" / name, stage / name)
        shutil.copy2(repository_root / "scripts/utilities/prune-releases.sh", stage / "prune-releases.sh")
        for name in ["README.md", "LICENSE", "NOTICE", "THIRD_PARTY.md"]:
            shutil.copy2(repository_root / name, stage / name)
        copy_repository_tree(repository_root, "docs", stage / "docs", tracked_files)
        copy_repository_tree(repository_root, "scripts/usb", stage / "usb", tracked_files)
        copy_repository_tree(repository_root, "licenses", stage / "licenses", tracked_files)
        if args.outpost_bundle:
            with tarfile.open(args.outpost_bundle, "r:gz") as outpost:
                if any(not Path(member.name).parts or Path(member.name).parts[0] != "outpost"
                       or ".." in Path(member.name).parts or not (member.isfile() or member.isdir())
                       for member in outpost.getmembers()):
                    raise SystemExit("Unexpected Outpost archive layout")
                outpost.extractall(stage, filter="data")
            if not (stage / "outpost/bin/ppp-userspace").is_file():
                raise SystemExit("Outpost bundle is missing its userspace PPP backend")
            for required in ("bin/ssh", "libexec/ssh", "bin/proxy-connect", "lib/ssh_config.py",
                             "bin/modem-data", "lib/modem_control.py", "lib/modem_session.sh",
                             "lib/demand_modem.py", "lib/network_proxy.py", "bin/gotenna-data", "bin/gotenna-peers",
                             "lib/gotenna_control.py", "libexec/goblin-radio", "lib/systemd_units.py",
                             "systemd/outpost-gotenna.service", "systemd/outpost-proxy.service",
                             "systemd/rm-usb-keyboard.service"):
                if not (stage / "outpost" / required).is_file():
                    raise SystemExit(f"Outpost bundle is missing its modem/proxy component: {required}")
        (stage / "INSTALL.md").write_text((repository_root / "docs/install.md").read_text().replace("(keyboard.md)", "(docs/keyboard.md)"))
        manifest = {
            "name": "Inkline", "version": version, "maturity": "preview",
            "model": "reMarkable 2", "firmware_line": "3.27", "target_firmware": "3.27.3.0",
            "qt_abi": "6.8", "ghostty_commit": "448062571c5edf010b7490d06869b88b5ebf8f80",
            "djvulibre_archive": DJVU_ARCHIVE_NAME, "djvulibre_sha256": DJVU_SHA256,
            "license": "GPL-3.0-or-later",
        }
        if args.outpost_bundle:
            manifest["outpost_bundle_sha256"] = digest(args.outpost_bundle)
        if source_commit:
            manifest["source_commit"] = source_commit
        (stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
        with tarfile.open(stage / "inkline-source.tar.gz", "w:gz") as source:
            for name in ["CMakeLists.txt", "README.md", "LICENSE", "NOTICE", "THIRD_PARTY.md", "licenses", ".gitignore", ".gitattributes", "src", "include", "tests", "scripts", "cmake", "patches", "docs", "toolchains", "assets"]:
                def source_filter(info):
                    if "__pycache__" in info.name or info.name.endswith(".pyc"):
                        return None
                    if tracked_files is not None:
                        relative = Path(info.name).relative_to("inkline-source")
                        if relative not in tracked_files and relative not in tracked_directories:
                            return None
                    return info
                source.add(repository_root / name, arcname="inkline-source/" + name, filter=source_filter)
            source.add(djvu_source, arcname="inkline-source/dependency-sources/" + DJVU_ARCHIVE_NAME)
        ghostty = ROOT / ".cache/ghostty"
        if not ghostty.is_dir():
            ghostty = ROOT / "build/tablet/_deps/ghostty-src"
        if (ghostty / "LICENSE").read_bytes() != (stage / "licenses/Ghostty-MIT.txt").read_bytes():
            raise SystemExit("Update the embedded Ghostty license before packaging this engine revision")
        for entry in json.loads((stage / "licenses/catalog.json").read_text()):
            for name in entry["files"]:
                if not (stage / name).is_file():
                    raise SystemExit(f"Missing packaged notice: {name}")
        # This project's dedicated Zig cache holds the hash-addressed source
        # archives used by the pinned engine (including Unicode dependencies).
        dependencies = ROOT / ".cache/zig-global/p"
        dependency_sources = stage / "dependency-sources"
        dependency_sources.mkdir()
        shutil.copy2(djvu_source, dependency_sources / DJVU_ARCHIVE_NAME)
        if dependencies.is_dir():
            for archive in sorted(dependencies.glob("*.tar.gz")):
                shutil.copy2(archive, dependency_sources / archive.name)
        # Include the exact patched upstream tree as well as its dependency
        # lockfile. Build caches and Git metadata are never part of a release.
        with tarfile.open(stage / "ghostty-source.tar.gz", "w:gz") as source:
            def upstream_filter(info):
                if any(part in (".git", ".zig-cache", "zig-out", ".DS_Store") for part in Path(info.name).parts):
                    return None
                return info
            source.add(ghostty, arcname="ghostty-source", filter=upstream_filter)
        for path in stage.rglob("*"):
            if path.is_file():
                if path.is_relative_to(stage / "outpost"):
                    # Preserve executable wrappers and runtimes from the verified
                    # Outpost bundle; the device preflight runs them before install.
                    path.chmod(0o700 if path.stat().st_mode & 0o111 else 0o600)
                else:
                    path.chmod(0o700 if path.name in ("inkline", "inkline-hotkey", "inkline-battery", "inkline-wifi", "inkline-launcher", "inkline-usb", "inkline-type", "keyboard-send", "inkline-usb-daemon") or path.suffix == ".sh" else 0o600)
        files = sorted(p for p in stage.rglob("*") if p.is_file())
        (stage / "SHA256SUMS").write_text("".join(f"{digest(p)}  {p.relative_to(stage)}\n" for p in files))
        archive = dist / "inkline-rm2.tar.gz"
        temporary = dist / ".inkline-rm2.tar.gz.new"
        with tarfile.open(temporary, "w:gz") as output:
            output.add(stage, arcname="inkline")
        temporary.replace(archive)
        (dist / "inkline-rm2.tar.gz.sha256").write_text(f"{digest(archive)}  inkline-rm2.tar.gz\n")
    print(f"{archive} ({archive.stat().st_size // (1024 * 1024)} MiB)")
    print("Contains the binary, installer, launcher, uninstall procedure and source archives.")


if __name__ == "__main__":
    main()
