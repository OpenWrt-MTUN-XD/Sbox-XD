#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""发送/更新 Telegram 正式发版通知。

文案与桌面端「发现新版本」更新弹窗保持一致，更新条目直接读取同一份 GitHub Release 正文
里的 `### 本次更新` 列表，避免群通知与客户端弹窗内容不一致。

环境变量：
  GITHUB_REF           tag ref（如 refs/tags/v5.1.9）
  GH_TOKEN             GitHub Token（读取 Release 正文并确认已发布完成）
  TG_TOKEN             Telegram Bot Token
  TG_CHAT              Telegram Chat ID（如 @mtunxd）
  TG_EDIT_MESSAGE_ID   可选：若设置则原地编辑该 message_id，否则新发一条
"""
import html
import json
import os
import time
import urllib.parse
import urllib.request

REPO = "OpenWrt-MTUN-XD/Sbox-XD"


def parse_bullets(release_body):
    body = release_body or ""
    section = body.split("### 本次更新", 1)[1] if "### 本次更新" in body else ""
    section = section.split("<details>", 1)[0]
    items = []
    for line in section.splitlines():
        s = line.strip()
        if s.startswith("- "):
            text = s[2:].replace("**", "").replace("`", "").strip()
            if text and text not in items:
                items.append(text)
    return sorted(items[:5], key=len) or ["常规维护与稳定性改进"]


def build_message(tag, release_body, release_url):
    esc = lambda s: html.escape(s, quote=True)
    lines = [
        "<b>发现新版本</b>",
        f"<b>Sbox-XD {esc(tag)}</b>",
        "",
        "<b>本次更新</b>",
    ]
    for it in parse_bullets(release_body):
        lines.append(f"• {esc(it)}")
    lines += [
        "",
        f'<a href="{esc(release_url)}">查看完整更新日志 ↗</a>',
    ]
    return "\n".join(lines)


def tg_call(method_name, payload, token):
    url = f"https://api.telegram.org/bot{token}/{method_name}"
    data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(url, data=data, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=60) as resp:
        res = json.loads(resp.read().decode("utf-8"))
    if not res.get("ok"):
        raise RuntimeError(f"Telegram API error: {res}")
    return res


def main():
    tag = os.environ["GITHUB_REF"].split("/")[-1]
    gh_token = os.environ["GH_TOKEN"]
    tg_token = os.environ["TG_TOKEN"]
    tg_chat = os.environ["TG_CHAT"]

    rel_url_api = f"https://api.github.com/repos/{REPO}/releases/tags/{urllib.parse.quote(tag, safe='')}"
    hdr = {"Authorization": f"Bearer {gh_token}", "User-Agent": "sboxxd-notify"}
    rel = None
    for _ in range(12):
        try:
            with urllib.request.urlopen(urllib.request.Request(rel_url_api, headers=hdr), timeout=30) as r:
                rel = json.loads(r.read().decode("utf-8"))
            names = [a["name"] for a in rel.get("assets", []) if a.get("state") == "uploaded"]
            if not rel.get("draft") and len(names) >= 6:
                print(f"release ready: {tag}, uploaded assets={len(names)}")
                break
            print(f"waiting release assets: draft={rel.get('draft')}, uploaded={len(names)}")
        except Exception as e:
            print(f"release check retry: {e}")
        time.sleep(10)
    else:
        raise SystemExit("release is not complete after waiting; abort Telegram notification")

    release_page = f"https://github.com/{REPO}/releases/tag/{urllib.parse.quote(tag, safe='')}"
    text = build_message(tag, rel.get("body") or "", release_page)

    edit_id = os.environ.get("TG_EDIT_MESSAGE_ID", "").strip()
    if edit_id:
        res = tg_call("editMessageText", {
            "chat_id": tg_chat,
            "message_id": int(edit_id),
            "text": text,
            "parse_mode": "HTML",
            "disable_web_page_preview": True,
        }, tg_token)
        print(f"telegram message edited ok: message_id={res['result']['message_id']}")
    else:
        res = tg_call("sendMessage", {
            "chat_id": tg_chat,
            "text": text,
            "parse_mode": "HTML",
            "disable_web_page_preview": True,
        }, tg_token)
        print(f"telegram delivered ok: message_id={res['result']['message_id']}")


if __name__ == "__main__":
    main()
