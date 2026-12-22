#!/usr/bin/env python3
"""Cross-platform ChatGPT + optional OpenAI Dot sign-in tool for Yandex Station Mini 1.

Works on Windows (Chrome/Edge/Brave), macOS (Chrome/Brave/Edge), and Linux (Chromium/Chrome/Brave).
Uses pure Python stdlib (zero external packages). Never prints or logs tokens or cookies.
"""

from __future__ import annotations

import argparse
import base64
import contextlib
import hashlib
import json
import os
import platform
import re
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

from install import AdbClient, find_adb, find_adb_key

DOT_RE = re.compile(r"/dots/([A-Za-z0-9_.-]+~[A-Za-z0-9_.-]+)")
WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def find_browser(explicit: str | None) -> str:
    if explicit:
        if Path(explicit).is_file():
            return explicit
        raise SystemExit(f"ERROR: Браузер не найден: {explicit}")
    sys_name = platform.system()
    candidates: list[str] = []
    if sys_name == "Darwin":
        candidates = [
            "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
            "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser",
            "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
            "/Applications/Chromium.app/Contents/MacOS/Chromium",
        ]
    elif sys_name == "Windows":
        pf = os.environ.get("PROGRAMFILES", r"C:\Program Files")
        pf86 = os.environ.get("PROGRAMFILES(X86)", r"C:\Program Files (x86)")
        la = os.environ.get("LOCALAPPDATA", "")
        candidates = [
            rf"{pf}\Google\Chrome\Application\chrome.exe",
            rf"{pf86}\Google\Chrome\Application\chrome.exe",
            rf"{la}\Google\Chrome\Application\chrome.exe",
            rf"{pf}\BraveSoftware\Brave-Browser\Application\brave.exe",
            rf"{la}\BraveSoftware\Brave-Browser\Application\brave.exe",
            rf"{pf86}\Microsoft\Edge\Application\msedge.exe",
            rf"{pf}\Microsoft\Edge\Application\msedge.exe",
        ]
    else:
        for name in ("google-chrome", "chromium", "chromium-browser", "brave-browser", "microsoft-edge"):
            found = shutil.which(name)
            if found:
                candidates.append(found)
    for c in candidates:
        if Path(c).is_file():
            return c
    raise SystemExit("ERROR: Не найден Chromium-браузер (Chrome / Edge / Brave). Укажите путь через --browser.")


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def find_dot_id_in_history(profile: Path) -> str | None:
    hist = profile / "Default" / "History"
    if not hist.is_file():
        return None
    tmp = profile / "History.copy"
    try:
        shutil.copy2(hist, tmp)
        with contextlib.closing(sqlite3.connect(str(tmp), timeout=2)) as conn:
            rows = conn.execute(
                "SELECT url FROM urls WHERE url LIKE '%chatgpt.com/dots/%' ORDER BY last_visit_time DESC LIMIT 10"
            ).fetchall()
        for (url,) in rows:
            m = DOT_RE.search(url or "")
            if m:
                return m.group(1)
    except Exception:
        return None
    finally:
        tmp.unlink(missing_ok=True)
    return None


class SimpleCDP:
    """Minimal RFC 6455 WebSocket client over localhost for Chrome DevTools Protocol."""

    def __init__(self, ws_url: str):
        m = re.match(r"^ws://([^:/]+):(\d+)(/.*)$", ws_url)
        if not m:
            raise RuntimeError(f"Unsupported ws url: {ws_url}")
        host, port, path = m.group(1), int(m.group(2)), m.group(3)
        self.sock = socket.create_connection((host, port), timeout=15)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("CDP handshake closed")
            self.buf += chunk
        hdr, self.buf = self.buf.split(b"\r\n\r\n", 1)
        if b" 101 " not in hdr.split(b"\r\n", 1)[0]:
            raise RuntimeError("CDP handshake failed")
        self.counter = 0

    def _recv_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(max(4096, n - len(self.buf)))
            if not chunk:
                raise RuntimeError("CDP socket closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _send_text(self, text: str) -> None:
        payload = text.encode("utf-8")
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytearray([0x81])
        if n <= 125:
            hdr.append(0x80 | n)
        elif n <= 65535:
            hdr += bytes([0x80 | 126]) + struct.pack("!H", n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack("!Q", n)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(hdr) + mask + masked)

    def _recv_text(self) -> str:
        msg = bytearray()
        while True:
            b1, b2 = self._recv_exact(2)
            fin = (b1 & 0x80) != 0
            op = b1 & 0x0F
            ln = b2 & 0x7F
            if ln == 126:
                ln = struct.unpack("!H", self._recv_exact(2))[0]
            elif ln == 127:
                ln = struct.unpack("!Q", self._recv_exact(8))[0]
            data = self._recv_exact(ln)
            if op == 0x8:
                raise RuntimeError("CDP closed")
            if op == 0x9:
                continue
            if op in (0x0, 0x1, 0x2):
                msg.extend(data)
                if fin:
                    return msg.decode("utf-8", errors="replace")

    def call(self, method: str, params: dict | None = None) -> dict:
        self.counter += 1
        cid = self.counter
        self._send_text(json.dumps({"id": cid, "method": method, "params": params or {}}))
        while True:
            raw = json.loads(self._recv_text())
            if raw.get("id") == cid:
                if "error" in raw:
                    raise RuntimeError(f"CDP error on {method}")
                return raw.get("result", {})

    def close(self) -> None:
        with contextlib.suppress(Exception):
            self.sock.close()


def main() -> None:
    ap = argparse.ArgumentParser(description="Вход в ChatGPT (и опционально OpenAI Dot) для Яндекс Станции Мини 1")
    ap.add_argument("--adb-key", help="Путь к приватному ADB-ключу (adbkey)")
    ap.add_argument("--serial", help="USB серийный номер колонки")
    ap.add_argument("--browser", help="Путь к Chrome / Edge / Brave")
    ap.add_argument("--dot-id", help="Опционально: указать Dot ID вручную (если нужен режим Dot)")
    args = ap.parse_args()

    browser = find_browser(args.browser)
    adb_bin = find_adb()
    key = find_adb_key(args.adb_key)
    client = AdbClient(adb_bin, key, args.serial)

    with tempfile.TemporaryDirectory(prefix="mini1-gpt-login-") as tmpdir:
        profile = Path(tmpdir)
        print("=== Шаг 1/2: Вход в аккаунт ChatGPT ===")
        print("Откроется чистое окно браузера на https://chatgpt.com/")
        print("  1. Войдите в свой аккаунт ChatGPT (Google / Apple / Email).")
        print("  2. (Опционально) Если у вас есть OpenAI Dot — откройте его страницу (/dots/...).")
        print("  3. Полностью ЗАКРОЙТЕ это окно браузера (Cmd+Q на macOS / Alt+F4 на Windows).\n")

        p1 = subprocess.Popen(
            [
                browser,
                f"--user-data-dir={profile}",
                "--no-first-run",
                "--no-default-browser-check",
                "https://chatgpt.com/",
            ],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        p1.wait()

        dot_id = args.dot_id or find_dot_id_in_history(profile)
        if dot_id:
            print("Обнаружен OpenAI Dot ID — настроим и ChatGPT Voice, и Dot!")
        else:
            print("OpenAI Dot не открывался — настраиваем ChatGPT Voice (Dot можно добавить позже).")

        print("\n=== Шаг 2/2: Экспорт сессии на колонку (займёт ~5 секунд) ===")
        port = pick_free_port()
        start_url = f"https://chatgpt.com/dots/{dot_id}" if dot_id else "https://chatgpt.com/"
        p2 = subprocess.Popen(
            [
                browser,
                f"--user-data-dir={profile}",
                f"--remote-debugging-port={port}",
                "--remote-allow-origins=*",
                "--no-first-run",
                "--no-default-browser-check",
                start_url,
            ],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            ws_url = None
            for _ in range(60):
                if p2.poll() is not None:
                    raise SystemExit("ERROR: Браузер закрылся до завершения экспорта сессии.")
                try:
                    with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=2) as r:
                        pages = json.loads(r.read().decode("utf-8"))
                    page = next(
                        (x for x in pages if x.get("type") == "page" and str(x.get("url", "")).startswith("https://chatgpt.com/")),
                        None,
                    )
                    if page and page.get("webSocketDebuggerUrl"):
                        ws_url = page["webSocketDebuggerUrl"]
                        break
                except Exception:
                    pass
                time.sleep(0.3)

            if not ws_url:
                raise SystemExit("ERROR: Не удалось подключиться к странице ChatGPT для экспорта сессии.")

            cdp = SimpleCDP(ws_url)
            try:
                auth_data = None
                expr = (
                    "location.origin==='https://chatgpt.com'"
                    "?fetch('/api/auth/session',{credentials:'include'}).then(r=>r.json())"
                    ".then(s=>({session:s,href:location.href,ua:navigator.userAgent})).catch(()=>null):null"
                )
                for _ in range(60):
                    res = cdp.call("Runtime.evaluate", {"expression": expr, "awaitPromise": True, "returnByValue": True})
                    val = (res.get("result") or {}).get("value")
                    if isinstance(val, dict) and isinstance(val.get("session"), dict) and val["session"].get("accessToken"):
                        auth_data = val
                        if not dot_id:
                            m = DOT_RE.search(val.get("href") or "")
                            if m:
                                dot_id = m.group(1)
                        break
                    time.sleep(0.5)

                if not auth_data:
                    raise SystemExit("ERROR: Не найдена активная сессия ChatGPT. Повторите вход.")

                cookies = cdp.call("Network.getCookies", {"urls": ["https://chatgpt.com/"]}).get("cookies", [])
                allowed = [
                    c
                    for c in cookies
                    if c["name"].startswith(("__Secure-next-auth.session-token", "__Secure-authjs.session-token"))
                    or c["name"] in ("oai-did", "cf_clearance")
                ]
                if not any("session-token" in c["name"] for c in allowed):
                    raise SystemExit("ERROR: Не найден cookie сессии ChatGPT.")

                sess = auth_data["session"]
                payload = {
                    "access_token": sess["accessToken"],
                    "expires": sess.get("expires"),
                    "account_id": (sess.get("account") or {}).get("id"),
                    "cookies": {c["name"]: c["value"] for c in allowed},
                    "user_agent": auth_data.get("ua"),
                }
                client.push_bytes(
                    json.dumps(payload).encode("utf-8"),
                    "/data/opt/alisa-standalone/state/web-session.json",
                    "0600",
                )
                env_lines = ["export ALISA_STOP_DIR=/data/opt/dot-connect-stop"]
                if dot_id:
                    env_lines.append(f"export ALISA_DOT_ID='{dot_id}'")
                client.push_bytes(
                    ("\n".join(env_lines) + "\n").encode("utf-8"),
                    "/data/opt/alisa-standalone/runtime.env",
                    "0600",
                )
                print("Сессия безопасно сохранена на колонке (chmod 600).")
            finally:
                cdp.close()
        finally:
            with contextlib.suppress(Exception):
                p2.terminate()
                p2.wait(timeout=5)
            with contextlib.suppress(Exception):
                p2.kill()

    print("Перезапуск голосового клиента на колонке...")
    client.shell("/data/opt/alisa-standalone/run.sh stop; /data/opt/alisa-standalone/run.sh start")
    status = client.shell("/data/opt/alisa-standalone/run.sh status")
    if '"agent_connected": true' in status:
        print("\nГОТОВО! Колонка подключена и готова к работе.")
        print("Скажите в комнату: «Чатбот», «Окей чат» или «Привет чат»!")
    else:
        print("\nВнимание: клиент запустился, но статус agent_connected ещё не true. Проверьте VPN/сеть на колонке.")


if __name__ == "__main__":
    main()
