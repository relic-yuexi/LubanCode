#!/usr/bin/env python3
"""Stage a matching prebuilt `lubancode` engine archive for Tauri Studio bundling.

Downloads the latest `v*` release (or explicit `--tag`) containing the target
platform archive, verifies SHA-256 against `update-meta.json` when present, and
copies only the runtime subset needed by `lubancode assistant` into `--dest`.
"""

import argparse
import hashlib
import json
import os
import pathlib
import shutil
import stat
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request
import zipfile

SUPPORTED_PLATFORMS = {
    "windows-x64": ("zip", "lubancode.exe", "rg.exe"),
    "macos-arm64": ("tar.gz", "lubancode", "rg"),
    "macos-x64": ("tar.gz", "lubancode", "rg"),
    "linux-x64": ("tar.gz", "lubancode", "rg"),
}

USER_AGENT = "lubancode-studio-packager"


def _auth_headers() -> dict:
    headers = {
        "User-Agent": USER_AGENT,
        "Accept": "application/vnd.github+json",
    }
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"
    return headers


def _fetch_json(url: str) -> object:
    req = urllib.request.Request(url, headers=_auth_headers())
    with urllib.request.urlopen(req, timeout=30) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _download_file(url: str, dest: pathlib.Path) -> None:
    headers = _auth_headers()
    headers["Accept"] = "application/octet-stream"
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=180) as resp, open(dest, "wb") as out:
        shutil.copyfileobj(resp, out)


def _sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def _pick_release_and_asset(repo: str, platform: str, kind: str, tag: str | None) -> tuple[dict, dict]:
    if tag:
        url = f"https://api.github.com/repos/{repo}/releases/tags/{tag}"
        releases = [_fetch_json(url)]
    else:
        url = f"https://api.github.com/repos/{repo}/releases?per_page=20"
        data = _fetch_json(url)
        releases = data if isinstance(data, list) else []

    for rel in releases:
        if not isinstance(rel, dict):
            continue
        if rel.get("draft"):
            continue
        rel_tag = str(rel.get("tag_name") or "")
        if not rel_tag.startswith("v"):
            continue
        expected_name = f"lubancode-{rel_tag}-{platform}.{kind}"
        for asset in rel.get("assets") or []:
            if isinstance(asset, dict) and asset.get("name") == expected_name:
                return rel, asset

    target = f"tag={tag}" if tag else "latest v* release"
    raise RuntimeError(f"Could not find {platform} (.{kind}) asset in {repo} ({target})")


def _expected_sha256(release: dict, platform: str, archive_name: str, workdir: pathlib.Path) -> str | None:
    for asset in release.get("assets") or []:
        if isinstance(asset, dict) and asset.get("name") == "update-meta.json":
            meta_path = workdir / "update-meta.json"
            _download_file(str(asset["browser_download_url"]), meta_path)
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
            platforms = meta.get("platforms")
            if isinstance(platforms, list):
                for entry in platforms:
                    if isinstance(entry, dict) and entry.get("platform") == platform:
                        digest = entry.get("sha256")
                        if isinstance(digest, str) and digest.strip():
                            return digest.strip().lower()
            elif isinstance(platforms, dict):
                entry = platforms.get(platform)
                if isinstance(entry, dict):
                    digest = entry.get("sha256")
                    if isinstance(digest, str) and digest.strip():
                        return digest.strip().lower()
            raise RuntimeError(
                f"update-meta.json in {release.get('tag_name')} is missing sha256 for {platform} ({archive_name})"
            )
    return None


def _safe_extract_tar(archive: pathlib.Path, out_dir: pathlib.Path) -> None:
    root = out_dir.resolve()
    with tarfile.open(archive, "r:gz") as tf:
        for member in tf.getmembers():
            target = (out_dir / member.name).resolve()
            if target != root and root not in target.parents:
                raise RuntimeError(f"Refusing path traversal in tar archive: {member.name}")
        tf.extractall(out_dir)


def _safe_extract_zip(archive: pathlib.Path, out_dir: pathlib.Path) -> None:
    root = out_dir.resolve()
    with zipfile.ZipFile(archive, "r") as zf:
        for info in zf.infolist():
            target = (out_dir / info.filename).resolve()
            if target != root and root not in target.parents:
                raise RuntimeError(f"Refusing path traversal in zip archive: {info.filename}")
        zf.extractall(out_dir)


def _find_extracted_root(extract_dir: pathlib.Path, exe_name: str) -> pathlib.Path:
    direct = extract_dir / exe_name
    if direct.is_file():
        return extract_dir
    for child in sorted(extract_dir.iterdir()):
        if child.is_dir() and (child / exe_name).is_file():
            return child
    for candidate in extract_dir.rglob(exe_name):
        if candidate.is_file():
            return candidate.parent
    raise RuntimeError(f"Extracted archive does not contain {exe_name}")


def _clean_dest_preserve_keep(dest: pathlib.Path) -> None:
    dest.mkdir(parents=True, exist_ok=True)
    for item in list(dest.iterdir()):
        if item.name == ".keep":
            continue
        if item.is_dir() and not item.is_symlink():
            shutil.rmtree(item)
        else:
            item.unlink()


def _copy_entry(src: pathlib.Path, dst: pathlib.Path) -> None:
    if src.is_dir():
        shutil.copytree(src, dst)
    elif src.is_file():
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)


def _ensure_exec(path: pathlib.Path) -> None:
    if os.name == "nt":
        return
    mode = path.stat().st_mode
    path.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def main() -> int:
    parser = argparse.ArgumentParser(description="Fetch and stage lubancode engine for Studio bundling")
    parser.add_argument("--platform", required=True, choices=sorted(SUPPORTED_PLATFORMS))
    parser.add_argument("--dest", required=True, help="Target directory for bundled runtime")
    parser.add_argument("--repo", default="relic-yuexi/LubanCode")
    parser.add_argument("--tag", default="", help="Optional explicit v* release tag")
    args = parser.parse_args()

    kind, exe_name, rg_name = SUPPORTED_PLATFORMS[args.platform]
    tag = args.tag.strip() or None
    dest = pathlib.Path(args.dest).resolve()

    try:
        release, asset = _pick_release_and_asset(args.repo, args.platform, kind, tag)
    except urllib.error.HTTPError as err:
        print(f"error: GitHub API request failed: HTTP {err.code} {err.reason}", file=sys.stderr)
        return 1
    except Exception as err:
        print(f"error: {err}", file=sys.stderr)
        return 1

    rel_tag = str(release["tag_name"])
    archive_name = str(asset["name"])
    download_url = str(asset["browser_download_url"])

    with tempfile.TemporaryDirectory(prefix="luban-studio-engine-") as tmp:
        workdir = pathlib.Path(tmp)
        archive_path = workdir / archive_name
        print(f"downloading {archive_name} from {args.repo}@{rel_tag} ...")
        _download_file(download_url, archive_path)

        expected_sha = _expected_sha256(release, args.platform, archive_name, workdir)
        actual_sha = _sha256_file(archive_path)
        if expected_sha is not None:
            if actual_sha != expected_sha:
                print(
                    f"error: SHA-256 mismatch for {archive_name}: expected {expected_sha}, got {actual_sha}",
                    file=sys.stderr,
                )
                return 1
            print(f"verified sha256: {actual_sha}")
        else:
            print(f"warning: update-meta.json not found in {rel_tag}; downloaded sha256={actual_sha}")

        extract_dir = workdir / "extract"
        extract_dir.mkdir(parents=True, exist_ok=True)
        if kind == "zip":
            _safe_extract_zip(archive_path, extract_dir)
        else:
            _safe_extract_tar(archive_path, extract_dir)

        src_root = _find_extracted_root(extract_dir, exe_name)
        _clean_dest_preserve_keep(dest)

        # Copy only the runtime subset required by `lubancode assistant`.
        required_items = [exe_name, "libexec", "web/assistant", "skills"]
        optional_items = ["LICENSE", "THIRD_PARTY_NOTICES.md", "licenses"]
        for rel in required_items:
            src = src_root / rel
            if not src.exists():
                print(f"error: staged archive missing required runtime item: {rel}", file=sys.stderr)
                return 1
            _copy_entry(src, dest / rel)
        for rel in optional_items:
            src = src_root / rel
            if src.exists():
                _copy_entry(src, dest / rel)

        staged_exe = dest / exe_name
        staged_rg = dest / "libexec" / rg_name
        if not staged_exe.is_file():
            print(f"error: missing staged executable: {staged_exe}", file=sys.stderr)
            return 1
        if not staged_rg.is_file():
            print(f"error: missing staged ripgrep binary: {staged_rg}", file=sys.stderr)
            return 1
        _ensure_exec(staged_exe)
        _ensure_exec(staged_rg)

    print(f"staged lubancode {rel_tag} ({args.platform}) into {dest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
