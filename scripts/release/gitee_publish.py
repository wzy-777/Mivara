#!/usr/bin/env python3
"""发布 / 校验 Mivara 的 Gitee 国内加速分发仓库（纯标准库）。

用法:
  GITEE_TOKEN=... python scripts/release/gitee_publish.py \
      --tag v0.15.2 --assets dist --body dist/RELEASE_NOTES_v0.15.2.md

  python scripts/release/gitee_publish.py --tag v0.15.2 --assets dist --verify-only
  python scripts/release/gitee_publish.py --tag v0.15.2 --assets dist --verify-only --verify-download

环境变量:
  GITEE_TOKEN              Gitee 私人令牌（仅发布需要；projects 权限）
  RELEASE_GITEE_OWNER      默认 Zhiyuan_WZY
  RELEASE_GITEE_REPO       默认 Mivara-Releases
  GITEE_API_ROOT           默认 https://gitee.com/api/v5

发布流程:
  1. 仓库不存在时自动创建为公开仓库（若创建后仍为私有则显式 PATCH 为公开并复核）；
  2. 创建 / 复用同 tag 的 Gitee 发行版，写入发布说明；
  3. 删除同名旧附件，上传本次所有 Windows / Linux 资产及 latest.json / latest.json.minisig；
  4. 把与 GitHub 发布仓库相同的签名清单写到 Gitee 仓库根目录
     （latest.json / latest.json.minisig），供客户端作为第三更新源读取；
  5. 生成 gitee-assets-<tag>.txt（每行 `文件名=https://gitee.com/...`）写到根目录，
     供客户端在签名清单里的 GitHub / 官网地址都下载失败时回退到 Gitee 附件；
     该定位表不参与签名，下载字节仍按签名清单中的 SHA-256 / 大小校验；
  6. 通过公开 raw 地址读回根目录文件并核对字节一致。

注意：Gitee API 的 access_token 只出现在请求 URL 的查询参数里，脚本不会打印请求 URL。
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

TAG_RE = re.compile(r"^v\d+\.\d+\.\d+$")
NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
USER_AGENT = "Mivara-Gitee-Release/1.0"
PER_PAGE = 100


class GiteeError(RuntimeError):
    pass


def env_config() -> dict[str, str]:
    return {
        "token": os.environ.get("GITEE_TOKEN", "").strip(),
        "owner": os.environ.get("RELEASE_GITEE_OWNER", "Zhiyuan_WZY").strip(),
        "repo": os.environ.get("RELEASE_GITEE_REPO", "Mivara-Releases").strip(),
        "api_root": os.environ.get("GITEE_API_ROOT", "https://gitee.com/api/v5").rstrip("/"),
    }


def repo_path(cfg: dict[str, str], suffix: str = "") -> str:
    return f"/repos/{cfg['owner']}/{cfg['repo']}{suffix}"


class GiteeClient:
    def __init__(self, cfg: dict[str, str]):
        self.cfg = cfg
        self.token = cfg["token"]

    def _url(self, path: str, query: dict[str, str] | None = None, auth: bool = True) -> str:
        params = dict(query or {})
        if auth and self.token:
            params["access_token"] = self.token
        url = f"{self.cfg['api_root']}{path}"
        if params:
            url += "?" + urllib.parse.urlencode(params)
        return url

    def request(
        self,
        method: str,
        path: str,
        *,
        query: dict[str, str] | None = None,
        json_body: object | None = None,
        raw_body: bytes | None = None,
        content_type: str | None = None,
        timeout: int = 60,
        allow404: bool = False,
        auth: bool = True,
    ) -> object | None:
        headers = {"User-Agent": USER_AGENT, "Accept": "application/json"}
        data = None
        if json_body is not None:
            data = json.dumps(json_body, ensure_ascii=False).encode("utf-8")
            headers["Content-Type"] = "application/json"
        elif raw_body is not None:
            data = raw_body
            if content_type:
                headers["Content-Type"] = content_type
        req = urllib.request.Request(
            self._url(path, query, auth=auth),
            data=data,
            headers=headers,
            method=method,
        )
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                payload = resp.read()
                status = resp.status
        except urllib.error.HTTPError as err:
            if allow404 and err.code == 404:
                return None
            text = err.read(400).decode("utf-8", "replace")
            raise GiteeError(f"Gitee API {method} {path} 失败: HTTP {err.code} {text}") from None
        except urllib.error.URLError as err:
            raise GiteeError(f"Gitee API {method} {path} 网络失败: {err.reason}") from None
        except TimeoutError:
            raise GiteeError(f"Gitee API {method} {path} 超时") from None
        if status == 204 or not payload:
            return None
        try:
            return json.loads(payload.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            raise GiteeError(f"Gitee API {method} {path} 返回了非 JSON 响应") from None

    def get(self, path: str, *, query: dict[str, str] | None = None, allow404: bool = False,
            auth: bool = True, timeout: int = 60) -> object | None:
        return self.request("GET", path, query=query, allow404=allow404, auth=auth, timeout=timeout)

    def wait_public_raw(self, branch: str, name: str, expected: bytes | None = None,
                        timeout: int = 90) -> bytes:
        """Poll the public raw path until it serves the expected bytes.

        Gitee's raw endpoint can keep returning a cached previous revision for
        up to about a minute after the contents API has written the file, so a
        single immediate readback produces false failures on a valid publish.
        """
        deadline = time.time() + timeout
        last: bytes | None = None
        while True:
            try:
                last = self.public_raw(branch, name)
            except GiteeError:
                if time.time() >= deadline:
                    raise
            else:
                if expected is None or last == expected:
                    return last
                if time.time() >= deadline:
                    return last
            time.sleep(5)

    def public_raw(self, branch: str, name: str) -> bytes:
        """Read a repository root file through the same public web raw path clients use."""
        safe = urllib.parse.quote(name, safe="")
        branch_q = urllib.parse.quote(branch, safe="")
        url = f"https://gitee.com/{self.cfg['owner']}/{self.cfg['repo']}/raw/{branch_q}/{safe}"
        last_error: Exception | None = None
        for attempt in range(3):
            req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
            try:
                with urllib.request.urlopen(req, timeout=30) as resp:
                    return resp.read()
            except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError) as err:
                last_error = err
                if attempt < 2:
                    time.sleep(2)
        raise GiteeError(f"读取 Gitee 公开文件 {name} 失败: {last_error}")


def ensure_repository(client: GiteeClient) -> dict:
    cfg = client.cfg
    if not cfg["token"]:
        raise GiteeError("缺少 GITEE_TOKEN 环境变量")
    repo = client.get(repo_path(cfg), allow404=True)
    if isinstance(repo, dict):
        if repo.get("private") is True:
            raise GiteeError(
                f"Gitee 分发仓库 {cfg['owner']}/{cfg['repo']} 必须为公开仓库"
            )
        return repo

    payload = {
        "name": cfg["repo"],
        "description": "Mivara（幻屏）公开分发仓库：仅存放安装包、校验和与更新清单，不含源码",
        "has_issues": False,
        "has_wiki": False,
        "auto_init": True,
        "private": False,
    }
    created = client.request("POST", "/user/repos", json_body=payload)
    if not isinstance(created, dict):
        raise GiteeError("Gitee 创建公开分发仓库没有返回仓库对象")
    expected = f"{cfg['owner']}/{cfg['repo']}"
    if created.get("full_name") != expected:
        raise GiteeError(
            f"Gitee 自动创建仓库结果不符：期望 {expected}，实际 {created.get('full_name')!r}"
        )
    if created.get("private") is True:
        # Some Gitee accounts ignore private=false on creation; explicitly
        # switch it public and read the result back.
        updated = client.request(
            "PATCH",
            repo_path(cfg),
            json_body={"name": cfg["repo"], "private": False},
        )
        verify = client.get(repo_path(cfg))
        if not isinstance(verify, dict):
            raise GiteeError(f"Gitee 分发仓库 {expected} 设为公开后无法复核")
        if verify.get("private") is True or (
            isinstance(updated, dict) and updated.get("private") is True
        ):
            raise GiteeError(f"Gitee 分发仓库 {expected} 设为公开失败")
    print(f"    已自动创建 Gitee 公开分发仓库: {expected}", file=sys.stderr)
    return client.get(repo_path(cfg)) or created


def repo_branch(client: GiteeClient, repo: dict | None = None) -> str:
    if repo is None:
        repo = client.get(repo_path(client.cfg))
    if isinstance(repo, dict):
        branch = repo.get("default_branch")
        if isinstance(branch, str) and branch:
            return branch
    return "master"


def ensure_release(client: GiteeClient, tag: str, body: str, branch: str) -> int:
    cfg = client.cfg
    version = tag[1:]
    name = f"Mivara {version}"
    existing = client.get(repo_path(cfg, f"/releases/tags/{urllib.parse.quote(tag, safe='')}"),
                          allow404=True)
    if isinstance(existing, dict) and isinstance(existing.get("id"), int):
        rid = existing["id"]
        client.request(
            "PATCH",
            repo_path(cfg, f"/releases/{rid}"),
            json_body={"tag_name": tag, "name": name, "body": body, "prerelease": False},
        )
        return rid
    created = client.request(
        "POST",
        repo_path(cfg, "/releases"),
        json_body={
            "tag_name": tag,
            "name": name,
            "body": body,
            "prerelease": False,
            "target_commitish": branch,
        },
    )
    if not isinstance(created, dict) or not isinstance(created.get("id"), int):
        raise GiteeError("Gitee 创建发行版未返回整数 id")
    return created["id"]


def fetch_attachments(client: GiteeClient, release_id: int) -> list[dict]:
    cfg = client.cfg
    attachments: list[dict] = []
    for page in range(1, 51):
        batch = client.get(
            repo_path(cfg, f"/releases/{release_id}/attach_files"),
            query={"per_page": str(PER_PAGE), "page": str(page)},
        )
        if not isinstance(batch, list):
            raise GiteeError("Gitee 附件列表格式无效")
        attachments.extend(item for item in batch if isinstance(item, dict))
        if len(batch) < PER_PAGE:
            break
    return attachments


def attachment_download_url(att: dict, cfg: dict[str, str]) -> str | None:
    direct = att.get("browser_download_url")
    if isinstance(direct, str) and direct.startswith("https://"):
        return direct
    aid = att.get("id")
    if isinstance(aid, int) and aid > 0:
        return (
            f"https://gitee.com/{cfg['owner']}/{cfg['repo']}"
            f"/releases/attach_files/{aid}/download"
        )
    return None


def upload_attachment(client: GiteeClient, release_id: int, name: str, data: bytes) -> None:
    cfg = client.cfg
    boundary = "----MivaraGiteeBoundary" + hashlib.sha256(os.urandom(16)).hexdigest()[:24]
    safe_name = name.replace('"', "_")
    head = (
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="file"; filename="{safe_name}"\r\n'
        "Content-Type: application/octet-stream\r\n\r\n"
    ).encode("utf-8")
    tail = f"\r\n--{boundary}--\r\n".encode("utf-8")
    payload = head + data + tail
    client.request(
        "POST",
        repo_path(cfg, f"/releases/{release_id}/attach_files"),
        raw_body=payload,
        content_type=f"multipart/form-data; boundary={boundary}",
        timeout=600,
    )


def delete_attachment(client: GiteeClient, release_id: int, attachment_id: int) -> None:
    client.request(
        "DELETE",
        repo_path(client.cfg, f"/releases/{release_id}/attach_files/{attachment_id}"),
    )


def content_sha(payload: object) -> str | None:
    if isinstance(payload, list):
        for item in payload:
            if isinstance(item, dict) and isinstance(item.get("sha"), str) and item["sha"]:
                return item["sha"]
        return None
    if isinstance(payload, dict) and isinstance(payload.get("sha"), str) and payload["sha"]:
        return payload["sha"]
    return None


def get_content(client: GiteeClient, name: str, branch: str) -> object | None:
    path = repo_path(client.cfg, f"/contents/{urllib.parse.quote(name, safe='')}")
    return client.get(path, query={"ref": branch}, allow404=True)


def upsert_root_file(client: GiteeClient, name: str, data: bytes, message: str, branch: str) -> None:
    existing = get_content(client, name, branch)
    sha = content_sha(existing)
    body: dict[str, object] = {
        "content": base64.b64encode(data).decode("ascii"),
        "message": message,
        "branch": branch,
    }
    if sha:
        body["sha"] = sha
    client.request(
        "PUT" if sha else "POST",
        repo_path(client.cfg, f"/contents/{urllib.parse.quote(name, safe='')}"),
        json_body=body,
    )


def expected_asset_names(version: str) -> tuple[list[str], list[str], list[str]]:
    required = [
        f"Mivara-Setup-{version}.exe",
        "Mivara-Setup.exe",
        "SHA256SUMS.txt",
    ]
    linux = [
        f"Mivara-linux-x86_64-{version}.tar.gz",
        "Mivara-linux-x86_64.tar.gz",
        f"mivara_{version}_amd64.deb",
        "Mivara-linux-amd64.deb",
        f"Mivara-linux-aarch64-{version}.tar.gz",
        "Mivara-linux-aarch64.tar.gz",
        f"mivara_{version}_arm64.deb",
        "Mivara-linux-arm64.deb",
        "SHA256SUMS-linux.txt",
    ]
    manifest = ["latest.json", "latest.json.minisig"]
    return required, linux, manifest


def validate_tag(tag: str) -> str:
    if not TAG_RE.fullmatch(tag or ""):
        raise GiteeError(f"版本标签必须是 vX.Y.Z，收到: {tag!r}")
    return tag


def collect_assets(assets_dir: Path, version: str) -> dict[str, Path]:
    if not assets_dir.is_dir():
        raise GiteeError(f"资产目录不存在: {assets_dir}")
    required, linux, manifest = expected_asset_names(version)
    files: dict[str, Path] = {}
    for name in required:
        path = assets_dir / name
        if not path.is_file():
            raise GiteeError(f"缺少必需资产: {path}")
        files[name] = path

    # Linux pairs are optional (Windows-only release / older releases). Only
    # take a pair when both the current version's file and its fixed-name copy
    # exist; dist/ can hold leftovers from an earlier release.
    pairs = [
        (f"Mivara-linux-x86_64-{version}.tar.gz", "Mivara-linux-x86_64.tar.gz"),
        (f"mivara_{version}_amd64.deb", "Mivara-linux-amd64.deb"),
        (f"Mivara-linux-aarch64-{version}.tar.gz", "Mivara-linux-aarch64.tar.gz"),
        (f"mivara_{version}_arm64.deb", "Mivara-linux-arm64.deb"),
    ]
    have_linux = False
    for versioned, fixed in pairs:
        vp = assets_dir / versioned
        fp = assets_dir / fixed
        if vp.is_file() and fp.is_file():
            files[versioned] = vp
            files[fixed] = fp
            have_linux = True
        elif vp.is_file() or fp.is_file():
            print(f"    跳过不完整的 Linux 资产对（{versioned} / {fixed}）", file=sys.stderr)
    sums = assets_dir / "SHA256SUMS-linux.txt"
    if have_linux and sums.is_file():
        text = sums.read_bytes()
        if version.encode("ascii") in text:
            files["SHA256SUMS-linux.txt"] = sums
        else:
            print("    跳过不属于本次版本的 SHA256SUMS-linux.txt", file=sys.stderr)
    elif sums.is_file():
        print("    跳过 SHA256SUMS-linux.txt（无本次 Linux 资产）", file=sys.stderr)

    manifest_present = [(assets_dir / n).is_file() for n in manifest]
    if any(manifest_present) and not all(manifest_present):
        raise GiteeError("latest.json 与 latest.json.minisig 必须成对存在")
    if all(manifest_present):
        for name in manifest:
            files[name] = assets_dir / name
    else:
        raise GiteeError(
            "缺少 latest.json / latest.json.minisig，拒绝发布 Gitee 镜像"
            "（否则客户端会读到过期的更新清单）"
        )
    for name in files:
        if not NAME_RE.fullmatch(name):
            raise GiteeError(f"资产文件名含不允许的字符: {name!r}")
    return files


def asset_map_text(attachments: list[dict], cfg: dict[str, str], version: str) -> str:
    required, linux, manifest = expected_asset_names(version)
    wanted = set(required + linux + manifest)
    by_name: dict[str, str] = {}
    for att in attachments:
        name = att.get("name")
        if not isinstance(name, str) or name not in wanted:
            continue
        url = attachment_download_url(att, cfg)
        if not url:
            continue
        by_name[name] = url
    lines = [
        f"# Mivara v{version} Gitee 附件定位表（不参与签名；下载后按 latest.json 的 SHA-256/大小校验）",
    ]
    for name in sorted(by_name):
        lines.append(f"{name}={by_name[name]}")
    return "\n".join(lines) + "\n"


def publish(args: argparse.Namespace, cfg: dict[str, str]) -> int:
    tag = validate_tag(args.tag)
    version = tag[1:]
    assets_dir = Path(args.assets)
    body_path = Path(args.body)
    if not body_path.is_file():
        raise GiteeError(f"找不到发布说明: {body_path}")
    body = body_path.read_text(encoding="utf-8")
    if not body.strip():
        raise GiteeError(f"发布说明为空: {body_path}")
    files = collect_assets(assets_dir, version)
    client = GiteeClient(cfg)

    print("==> 检查 Gitee 分发仓库", file=sys.stderr)
    repo = ensure_repository(client)
    if repo.get("private") is True:
        raise GiteeError(f"Gitee 分发仓库 {cfg['owner']}/{cfg['repo']} 必须为公开仓库")
    branch = repo_branch(client, repo)
    if branch != "master":
        raise GiteeError(
            f"Gitee 分发仓库默认分支是 {branch!r}，但客户端固定读取 raw/master/；"
            "请把仓库默认分支设为 master 后重试"
        )
    if args.readme:
        readme = Path(args.readme).read_bytes()
        upsert_root_file(client, "README.md", readme, f"docs: 更新分发仓库说明（{tag}）", branch)
        print("    已更新 Gitee 仓库 README.md", file=sys.stderr)

    print(f"==> 发布 Gitee 发行版 {tag}", file=sys.stderr)
    release_id = ensure_release(client, tag, body, branch)

    existing = fetch_attachments(client, release_id)
    old_by_name = {
        att["name"]: att
        for att in existing
        if isinstance(att.get("name"), str) and isinstance(att.get("id"), int)
    }
    upload_names = sorted(files)
    for name in upload_names:
        local_size = files[name].stat().st_size
        old = old_by_name.get(name)
        # A rerun after a partial upload/resume: keep an attachment whose size
        # already matches the local asset instead of deleting and resending
        # hundreds of megabytes.
        if old is not None and old.get("size") == local_size:
            print(f"    已存在同大小 Gitee 附件，跳过: {name}", file=sys.stderr)
            continue
        if old is not None:
            delete_attachment(client, release_id, old["id"])
        data = files[name].read_bytes()
        for attempt in range(1, 4):
            try:
                upload_attachment(client, release_id, name, data)
                break
            except GiteeError:
                # A dropped TLS connection may still have completed on the
                # server; check before retrying to avoid duplicate attachments.
                current = fetch_attachments(client, release_id)
                if any(
                    a.get("name") == name and a.get("size") == local_size
                    for a in current
                    if isinstance(a, dict)
                ):
                    break
                if attempt == 3:
                    raise
                print(
                    f"    Gitee 附件上传失败，重试 {attempt}/3: {name}",
                    file=sys.stderr,
                )
                time.sleep(2 * attempt)
        print(f"    已上传 Gitee 附件: {name}", file=sys.stderr)

    uploaded = fetch_attachments(client, release_id)
    uploaded_names = {a.get("name") for a in uploaded if isinstance(a.get("name"), str)}
    missing = [name for name in upload_names if name not in uploaded_names]
    if missing:
        raise GiteeError(f"Gitee 附件列表缺少刚上传的文件: {sorted(missing)}")

    print("==> 更新仓库根目录更新清单与附件定位表", file=sys.stderr)
    manifest_bytes = files["latest.json"].read_bytes()
    sig_bytes = files["latest.json.minisig"].read_bytes()
    map_text = asset_map_text(uploaded, cfg, version).encode("utf-8")
    map_name = f"gitee-assets-{tag}.txt"
    upsert_root_file(client, "latest.json", manifest_bytes, f"chore(release): {tag} 更新分发清单", branch)
    upsert_root_file(client, "latest.json.minisig", sig_bytes,
                     f"chore(release): {tag} 更新分发清单签名", branch)
    upsert_root_file(client, map_name, map_text, f"chore(release): {tag} 更新 Gitee 附件定位表", branch)

    # Read back through the public web raw path (what the client fetches).
    for name, expected in (
        ("latest.json", manifest_bytes),
        ("latest.json.minisig", sig_bytes),
        (map_name, map_text),
    ):
        got = client.wait_public_raw(branch, name, expected)
        if got != expected:
            raise GiteeError(f"Gitee 根目录 {name} 回读内容与本地不一致")
    print(f"==> Gitee 发布完成: {cfg['owner']}/{cfg['repo']} {tag}，资产 {len(upload_names)} 个",
          file=sys.stderr)
    return 0


def verify(args: argparse.Namespace, cfg: dict[str, str]) -> int:
    tag = validate_tag(args.tag)
    version = tag[1:]
    assets_dir = Path(args.assets)
    files = collect_assets(assets_dir, version)
    client = GiteeClient(cfg)
    repo = client.get(repo_path(cfg))
    if not isinstance(repo, dict):
        raise GiteeError(f"Gitee 分发仓库 {cfg['owner']}/{cfg['repo']} 不存在")
    if repo.get("private") is True:
        raise GiteeError(f"Gitee 分发仓库 {cfg['owner']}/{cfg['repo']} 不是公开仓库")
    branch = repo_branch(client, repo)
    if branch != "master":
        raise GiteeError(
            f"Gitee 分发仓库默认分支是 {branch!r}，客户端固定读取 raw/master/"
        )
    release = client.get(
        repo_path(cfg, f"/releases/tags/{urllib.parse.quote(tag, safe='')}"),
        allow404=True,
    )
    if not isinstance(release, dict) or not isinstance(release.get("id"), int):
        raise GiteeError(f"Gitee 上找不到发行版 {tag}")
    attachments = fetch_attachments(client, release["id"])
    by_name = {a.get("name"): a for a in attachments if isinstance(a.get("name"), str)}
    missing = [name for name in sorted(files) if name not in by_name]
    if missing:
        raise GiteeError(f"Gitee 发行版缺少资产: {missing}")
    print(f"    ok  Gitee 发行版附件齐全（{len(files)} 个）", file=sys.stderr)

    for name in ("latest.json", "latest.json.minisig"):
        got = client.wait_public_raw(branch, name, files[name].read_bytes(), timeout=45)
        if got != files[name].read_bytes():
            raise GiteeError(f"Gitee 根目录 {name} 与本地不一致")
    print("    ok  Gitee 根目录 latest.json / latest.json.minisig 与本地一致", file=sys.stderr)

    map_name = f"gitee-assets-{tag}.txt"
    map_bytes = client.wait_public_raw(branch, map_name, timeout=45)
    text = map_bytes.decode("utf-8", "replace")
    map_lines = {}
    for line in text.splitlines():
        if not line or line.startswith("#") or "=" not in line:
            continue
        name, url = line.split("=", 1)
        map_lines[name] = url
    missing_map = [name for name in files if name != map_name and name not in map_lines]
    if missing_map:
        raise GiteeError(f"Gitee 附件定位表缺少: {sorted(missing_map)}")
    bad_urls = [
        name for name, url in map_lines.items()
        if not url.startswith("https://gitee.com/")
    ]
    if bad_urls:
        raise GiteeError(f"Gitee 附件定位表存在非 Gitee 地址: {bad_urls}")
    print("    ok  Gitee 附件定位表覆盖全部资产", file=sys.stderr)

    if args.verify_download:
        import tempfile

        with tempfile.TemporaryDirectory(prefix="mivara-gitee-verify-") as td:
            for name in sorted(files):
                url = map_lines.get(name)
                if not url:
                    raise GiteeError(f"Gitee 附件定位表缺少下载地址: {name}")
                req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
                target = Path(td) / name
                try:
                    with urllib.request.urlopen(req, timeout=600) as resp, open(target, "wb") as out:
                        while True:
                            chunk = resp.read(1024 * 1024)
                            if not chunk:
                                break
                            out.write(chunk)
                except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError) as err:
                    raise GiteeError(f"下载 Gitee 资产 {name} 失败: {err}") from None
                expected = hashlib.sha256(files[name].read_bytes()).hexdigest()
                got = hashlib.sha256(target.read_bytes()).hexdigest()
                if got != expected:
                    raise GiteeError(f"Gitee 资产 {name} SHA-256 与本地不一致")
            print(f"    ok  Gitee 全部 {len(files)} 个资产下载校验通过", file=sys.stderr)
    return 0


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="发布/校验 Mivara Gitee 公开分发仓库")
    parser.add_argument("--tag", required=True, help="版本标签，例如 v0.15.2")
    parser.add_argument("--assets", required=True, help="资产目录（dist）")
    parser.add_argument("--body", help="发行说明 Markdown 文件（发布时必需）")
    parser.add_argument("--readme", help="可选：同步到 Gitee 仓库根目录的 README.md")
    parser.add_argument("--verify-only", action="store_true", help="只校验 Gitee 上的发布，不修改")
    parser.add_argument("--verify-download", action="store_true",
                        help="校验时下载全部 Gitee 附件并比对 SHA-256")
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    cfg = env_config()
    try:
        if args.verify_only:
            return verify(args, cfg)
        if not args.body:
            raise GiteeError("发布时必须提供 --body <发布说明文件>")
        return publish(args, cfg)
    except GiteeError as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
