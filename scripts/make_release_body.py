#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成精简的 GitHub Release 正文：版本号 + 3~5 条本次更新，安装/迁移/验签详情折叠在 details 中。

从 CI 环境变量读取：
  SBOX_VERSION  当前版本号（不含 v）
  GH_TOKEN      GitHub Token（用于 REST API 查询 tag 与 compare，避免匿名限流）
输出文件：仓库根目录 release_body.md（UTF-8）
"""
import json
import os
import re
import sys
import urllib.parse
import urllib.request

REPO = "OpenWrt-MTUN-XD/Sbox-XD"


def api_get(path, token):
    url = f"https://api.github.com/repos/{REPO}/{path}"
    req = urllib.request.Request(url, headers={
        "Authorization": f"Bearer {token}",
        "Accept": "application/vnd.github+json",
        "User-Agent": "sboxxd-release-notes",
    })
    with urllib.request.urlopen(req, timeout=30) as resp:
        return json.loads(resp.read().decode("utf-8"))


def extract_items(commits):
    items = []
    seen = set()
    skip_types = ("docs", "ci", "test", "build", "style")
    for c in commits:
        msg = (c.get("commit", {}).get("message") or "").strip()
        if not msg or msg.startswith("Merge "):
            continue
        if len(c.get("parents", [])) > 1:
            continue
        first = msg.splitlines()[0].strip()
        m = re.match(r"^([a-zA-Z]+)(?:\([^)]*\))?!?:\s*(.+)$", first)
        if m:
            ctype = m.group(1).lower()
            text = m.group(2).strip()
        else:
            text = first
        text = text.replace("**", "").replace("`", "").rstrip("。.").strip()
        if ctype in skip_types:
            continue
        # chore 中涉及内核/核心升级的属于用户可感知更新，不能过滤掉
        if ctype == "chore" and not re.search(r"(内核|核心|sing-box)", text, re.I):
            continue
        if not text or text in seen:
            continue
        seen.add(text)
        items.append(text)
    return items


def main():
    ver = os.environ.get("SBOX_VERSION", "").strip().lstrip("v")
    token = os.environ.get("GH_TOKEN", "").strip()
    if not ver or not token:
        raise SystemExit("SBOX_VERSION and GH_TOKEN are required")

    current_tag = f"v{ver}"
    prev_tag = None
    tags = api_get("tags?per_page=30", token)
    for t in tags:
        name = t.get("name", "")
        if name != current_tag and re.match(r"^v\d+\.\d+\.\d+$", name):
            prev_tag = name
            break

    items = []
    if prev_tag:
        cmp_path = "compare/{}...{}".format(urllib.parse.quote(prev_tag, safe=""), urllib.parse.quote(current_tag, safe=""))
        cmp_data = api_get(cmp_path, token)
        items = extract_items(cmp_data.get("commits", []))

    # 常规展示只保留 3~5 条（不足 3 条按实际条数展示，最多 5 条）
    summary = sorted(items[:5], key=len)
    bullets_md = "\n".join(f"- {it}" for it in summary) if summary else "- 常规维护与稳定性改进"

    body = (
        f"## Sbox-XD {current_tag}\n\n"
        f"### 本次更新\n"
        f"{bullets_md}\n\n"
        f"[查看完整更新日志 ↗](https://github.com/{REPO}/releases)\n\n"
        "<details>\n"
        "<summary>手动安装 / 跨版本迁移与验签说明</summary>\n\n"
        "- 安装包：Windows 下载 `Sbox-XD-Windows64.zip`（解压运行 `Sbox-XD.exe`）；Linux 下载 `Sbox-XD-Linux64.tar.gz` 或 `Sbox-XD-Linux-x64.AppImage`。\n"
        "- 签名验证：发布资产均附 `.minisig` 签名，客户端内置自动更新强制验签（fail-closed）。\n"
        "- 跨版本迁移：从 NekoBoxPro 时代升级时，便携版自动继承分组数据；`-appdata` / 安装包用户的数据目录为 `%LOCALAPPDATA%\\Sbox-XD`，需重新导入或手动迁移。\n\n"
        "</details>\n"
    )
    with open("release_body.md", "w", encoding="utf-8", newline="\n") as f:
        f.write(body)
    print(f"release notes generated: prev={prev_tag}, items={len(summary)}, out=release_body.md")


if __name__ == "__main__":
    main()
