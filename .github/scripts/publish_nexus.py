#!/usr/bin/env python3
"""Publish GitHub releases to Nexus Mods as source archives, one main mod file per release.

Reads the repository's published releases from the GitHub API and the mod files
already on the Nexus Mods mod from the v3 API. Every release with a .zip asset
whose version is not a source main file on Nexus Mods is uploaded as one, oldest
first, so a new release is published and an older missing one is backfilled on
the next run. A main file that still holds a binary release zip is replaced: a
source version is added to the same mod file (the old version is archived) and
the mod file is renamed to "... (source)". Missing changelog entries are added
too.

Nexus Mods quarantines any archive that holds Windows executables (.exe, .dll,
.asi, .bat) until a moderator reviews it, so the file uploaded there is a source
archive built from the release tag with executables and nested archives left out.
Players get the ready build from the GitHub release; the Nexus page links to it.
"""

from __future__ import annotations

import io
import json
import os
import re
import shutil
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile

GITHUB_API = "https://api.github.com"
NEXUS_API = "https://api.nexusmods.com/v3"
USER_AGENT = "Haddy18-nexus-release-sync"
NAME_MAX = 50
VERSION_MAX = 50
DESCRIPTION_PREFIX = "Source code only"

# Files kept in the source archive: the mod's own build sources, not scripts,
# tools or nested archives. Nexus Mods quarantines archives with executables,
# shell scripts or tools that look like malware until a moderator reviews them.
SOURCE_EXTENSIONS = {".c", ".h", ".s", ".ini", ".lua", ".json", ".md"}


def fail(message: str) -> None:
    print(f"::error::{message}", flush=True)
    sys.exit(1)


def http(method: str, url: str, headers: dict | None = None, data: bytes | None = None, timeout: int = 180):
    request = urllib.request.Request(url, data=data, method=method, headers=dict(headers or {}))
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return response.status, response.headers, response.read()
    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", "replace")
        raise RuntimeError(f"{method} {url} -> HTTP {exc.code}: {body[:800]}") from None


def nexus(api_key: str, method: str, path: str, payload: dict | None = None) -> dict:
    headers = {"apikey": api_key, "Accept": "application/json", "User-Agent": USER_AGENT}
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode("utf-8")
    _, _, body = http(method, NEXUS_API + path, headers, data)
    return json.loads(body) if body else {}


def github(token: str, path: str) -> bytes:
    headers = {
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github+json",
        "User-Agent": USER_AGENT,
        "X-GitHub-Api-Version": "2022-11-28",
    }
    _, _, body = http("GET", GITHUB_API + path, headers, timeout=600)
    return body


def list_releases(token: str, repo: str) -> list[dict]:
    releases: list[dict] = []
    page = 1
    while True:
        batch = json.loads(github(token, f"/repos/{repo}/releases?per_page=100&page={page}"))
        releases.extend(batch)
        if len(batch) < 100:
            return releases
        page += 1


def normalise(version: str | None) -> str:
    version = (version or "").strip()
    if version[:1] in ("v", "V"):
        version = version[1:]
    version = re.sub(r"[^A-Za-z0-9.-]+", "-", version).strip("-")
    return version[:VERSION_MAX]


def display_name(release: dict, version: str) -> str:
    raw = (release.get("name") or release.get("tag_name") or f"Release {version}").strip()
    cleaned = re.sub(r"[^A-Za-z0-9 _'().-]+", " ", raw)
    cleaned = re.sub(r"\s+", " ", cleaned).strip()
    if not cleaned:
        cleaned = f"Release {version}"
    return cleaned[:NAME_MAX].strip()


def source_name_for(release: dict, version: str) -> str:
    base = display_name(release, version)
    suffix = " (source)"
    return (base[:NAME_MAX - len(suffix)].strip() + suffix)[:NAME_MAX].strip()


def version_key(version: str | None) -> str:
    value = normalise(version)
    if value.lower().endswith("-source"):
        value = value[:-len("-source")]
    return value


def is_source(version: dict) -> bool:
    name = (version.get("name") or "").strip().lower()
    value = normalise(version.get("version")).lower()
    return name.endswith("(source)") or value.endswith("-source")


def is_current_source(version: dict) -> bool:
    """A source upload made by this version of the script and not quarantined."""
    return (
        is_source(version)
        and (version.get("description") or "").startswith(DESCRIPTION_PREFIX)
        and version.get("security_scan_status") != "quarantined"
    )


def main_files(api_key: str, mod_id: str) -> list[dict]:
    """Active mod files with their versions, as shown on the Nexus Mods page."""
    found: list[dict] = []
    mod_files = nexus(api_key, "GET", f"/mods/{mod_id}/files").get("data", {}).get("mod_files") or []
    for mod_file in mod_files:
        if not mod_file.get("is_active"):
            continue
        versions = nexus(api_key, "GET", f"/mod-files/{mod_file['id']}/versions").get("data", {}).get("versions") or []
        found.append({
            "id": mod_file["id"],
            "name": mod_file.get("name") or "",
            "versions": [v for v in versions if v.get("category") == "main"],
        })
    return found


def has_source(files: list[dict], version: str) -> bool:
    for mod_file in files:
        for entry in mod_file["versions"]:
            if version_key(entry.get("version")) == version and is_current_source(entry):
                return True
    return False


def legacy_version(files: list[dict], version: str) -> tuple[dict, dict] | None:
    """First (mod file, version) that is not a current source upload for this version."""
    for mod_file in files:
        for entry in mod_file["versions"]:
            if version_key(entry.get("version")) == version and not is_current_source(entry):
                return mod_file, entry
    return None


def description_for(release: dict) -> str:
    url = release.get("html_url") or "GitHub Releases"
    return f"{DESCRIPTION_PREFIX} (no executables). Ready-to-use build: {url}"[:255]


def changelog_versions(api_key: str, mod_id: str) -> set[str]:
    found: set[str] = set()
    page = 1
    while True:
        response = nexus(api_key, "GET", f"/mods/{mod_id}/changelogs?page={page}&page_size=100")
        data = response.get("data") or []
        for entry in data:
            if entry.get("entries"):
                found.add(normalise(entry.get("version")))
        meta = response.get("meta") or {}
        try:
            total = int(meta.get("total_count") or 0)
            size = int(meta.get("page_size") or 100)
        except (TypeError, ValueError):
            break
        if page * size >= total:
            break
        page += 1
    return found


def upload_file(api_key: str, file_path: str, filename: str) -> str:
    upload = nexus(api_key, "POST", "/uploads/multipart", {
        "filename": filename,
        "size_bytes": os.path.getsize(file_path),
    })["data"]
    upload_id = upload["id"]
    part_size = int(upload["part_size_bytes"])
    part_urls = upload["part_presigned_urls"]
    print(f"upload {upload_id}: {os.path.getsize(file_path)} bytes in {len(part_urls)} part(s)")

    parts: list[tuple[int, str]] = []
    with open(file_path, "rb") as handle:
        for number, url in enumerate(part_urls, 1):
            chunk = handle.read(part_size)
            if not chunk:
                raise RuntimeError(f"unexpected end of file at part {number}/{len(part_urls)}")
            _, headers, _ = http("PUT", url, {
                "Content-Type": "application/octet-stream",
                "Content-Length": str(len(chunk)),
            }, chunk, timeout=600)
            etag = headers.get("ETag")
            if not etag:
                raise RuntimeError(f"no ETag for part {number}")
            parts.append((number, etag.strip('"')))

    lines = ["<CompleteMultipartUpload>"]
    for number, etag in parts:
        lines.append("  <Part>")
        lines.append(f"    <PartNumber>{number}</PartNumber>")
        lines.append(f"    <ETag>{etag}</ETag>")
        lines.append("  </Part>")
    lines.append("</CompleteMultipartUpload>")
    http("POST", upload["complete_presigned_url"], {"Content-Type": "application/xml"},
         "\n".join(lines).encode("utf-8"), timeout=600)

    nexus(api_key, "POST", f"/uploads/{upload_id}/finalise")

    delay = 2
    for _ in range(60):
        state = nexus(api_key, "GET", f"/uploads/{upload_id}")["data"]["state"]
        if state == "available":
            return upload_id
        print(f"upload {upload_id}: state={state}, next check in {delay}s")
        time.sleep(delay)
        delay = min(int(delay * 1.5), 30)
    raise RuntimeError(f"upload {upload_id} did not become available")


def keep_source_file(rel: str) -> bool:
    parts = rel.split("/")
    base = parts[-1].lower()
    ext = os.path.splitext(base)[1]
    if len(parts) == 1:
        return (
            base in ("readme.md", "license", "licence", "copying",
                     "main.cpp", "dsxhelper.c", "dsx_queue.h")
            or ext in (".ini", ".def")
        )
    return False


def build_source_archive(token: str, repo: str, tag: str, file_path: str) -> None:
    """Write a zip of the tag's build sources, without executables or scripts."""
    data = github(token, f"/repos/{repo}/zipball/{tag}")
    kept = 0
    with zipfile.ZipFile(io.BytesIO(data)) as source, zipfile.ZipFile(file_path, "w", zipfile.ZIP_DEFLATED) as out:
        for info in source.infolist():
            if info.is_dir():
                continue
            rel = info.filename.split("/", 1)[1] if "/" in info.filename else info.filename
            if not keep_source_file(rel):
                print(f"left out: {rel}")
                continue
            out.writestr(rel, source.read(info))
            kept += 1
    if not kept:
        raise RuntimeError(f"no source files in the archive of {tag}")


def add_changelog(api_key: str, mod_id: str, release: dict, version: str, existing: set[str]) -> None:
    body = (release.get("body") or "").strip()
    if not body or version in existing:
        return
    nexus(api_key, "POST", f"/mods/{mod_id}/changelogs", {
        "version": version,
        "changelog": body,
    })
    existing.add(version)
    print(f"changelog added for version {version}")


def publish(api_key: str, token: str, repo: str, mod_id: str, release: dict,
            latest: bool, legacy: tuple[dict, dict] | None) -> None:
    tag = release.get("tag_name")
    version = normalise(tag)
    name = source_name_for(release, version)
    filename = f"{repo.split('/')[-1]}-{version}-source.zip"

    workdir = tempfile.mkdtemp(prefix="nexus-release-")
    try:
        file_path = os.path.join(workdir, filename)
        print(f"building source archive for {tag}")
        build_source_archive(token, repo, tag, file_path)

        upload_id = upload_file(api_key, file_path, filename)
        description = description_for(release)

        if legacy is not None:
            mod_file, old = legacy
            payload = {
                "upload_id": upload_id,
                "name": name,
                "description": description,
                "version": version,
                "file_category": "main",
                "primary_mod_manager_download": latest,
                "allow_mod_manager_download": True,
                "update_mod_version": latest,
                "archive_existing_file": True,
                "previous_version_id": old.get("id"),
            }
            try:
                nexus(api_key, "POST", f"/mod-files/{mod_file['id']}/versions", payload)
                used_version = version
            except RuntimeError as exc:
                if version.endswith("-source"):
                    raise
                print(f"::warning::same version rejected ({exc}); retrying as {version}-source")
                payload["version"] = f"{version}-source"
                nexus(api_key, "POST", f"/mod-files/{mod_file['id']}/versions", payload)
                used_version = payload["version"]
            nexus(api_key, "PUT", f"/mod-files/{mod_file['id']}", {"name": name})
            print(f"replaced version {used_version} on Nexus Mods mod {mod_id} with source archive ({name})")
            return

        nexus(api_key, "POST", "/mod-files", {
            "upload_id": upload_id,
            "mod_id": mod_id,
            "name": name,
            "description": description,
            "version": version,
            "file_category": "main",
            "primary_mod_manager_download": latest,
            "allow_mod_manager_download": True,
            "update_mod_version": latest,
        })
        print(f"published version {version} ({name}) as a new main file on Nexus Mods mod {mod_id}")
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def main() -> None:
    dry_run = "--dry-run" in sys.argv or os.environ.get("DRY_RUN", "").strip().lower() == "true"
    api_key = os.environ.get("NEXUSMODS_API_KEY", "").strip()
    mod_id = os.environ.get("NEXUSMODS_MOD_ID", "").strip()
    repo = os.environ.get("GITHUB_REPOSITORY", "").strip()
    token = (os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or "").strip()

    missing = [name for name, value in (
        ("NEXUSMODS_API_KEY", api_key),
        ("NEXUSMODS_MOD_ID", mod_id),
        ("GITHUB_REPOSITORY", repo),
        ("GH_TOKEN", token),
    ) if not value]
    if missing:
        fail("Missing required setting(s): " + ", ".join(missing))

    releases = [r for r in list_releases(token, repo) if not r.get("draft") and not r.get("prerelease")]
    releases.sort(key=lambda r: r.get("published_at") or r.get("created_at") or "")
    releases = [r for r in releases if normalise(r.get("tag_name"))]
    latest_version = normalise(releases[-1].get("tag_name")) if releases else ""

    files = main_files(api_key, mod_id)
    print(f"Nexus Mods mod {mod_id} has {len(files)} active mod file(s)")
    for mod_file in files:
        for entry in mod_file["versions"]:
            print(f"  main {entry.get('version')} ({entry.get('name')}): "
                  f"status={entry.get('security_scan_status')} id={entry.get('id')} "
                  f"description={entry.get('description')!r}")

    for release in releases:
        tag = release.get("tag_name")
        version = normalise(tag)
        legacy = legacy_version(files, version)
        if has_source(files, version) and legacy is None:
            continue
        action = "replace existing file" if legacy else "upload as a new main file"
        if dry_run:
            print(f"would {action} for {tag} from the source archive")
            continue
        if not any((a.get("name") or "").lower().endswith(".zip") for a in release.get("assets", [])):
            print(f"::warning::Release {tag} has no .zip asset; skipping")
            continue
        try:
            publish(api_key, token, repo, mod_id, release, latest=(version == latest_version), legacy=legacy)
        except Exception as exc:  # noqa: BLE001
            fail(f"Release {tag}: {exc}")
        files = main_files(api_key, mod_id)

    if not any(not has_source(files, normalise(r.get("tag_name"))) or legacy_version(files, normalise(r.get("tag_name"))) for r in releases):
        print("Every published release is a source main file on Nexus Mods.")

    changelogs = changelog_versions(api_key, mod_id)
    for release in releases:
        version = normalise(release.get("tag_name"))
        if not has_source(files, version):
            continue
        if dry_run:
            if (release.get("body") or "").strip() and version not in changelogs:
                print(f"would add changelog for {version}")
            continue
        try:
            add_changelog(api_key, mod_id, release, version, changelogs)
        except Exception as exc:  # noqa: BLE001
            print(f"::warning::changelog for {version} failed: {exc}")

    if dry_run:
        print("Dry run: no uploads made.")


if __name__ == "__main__":
    main()
