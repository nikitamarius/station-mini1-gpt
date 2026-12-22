#!/usr/bin/env python3
"""Cross-platform installer for ChatGPT Voice + OpenAI Dot on Yandex Station Mini 1 (YNDX-0004).

Works on Windows, macOS, and Linux with Python 3.9+ (pure stdlib, no pip dependencies).
Never touches personal secrets or stock firmware backups.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PAYLOAD = ROOT / "payload"
BASE = "/data/opt/alisa-standalone"
RUNTIME = "/tmp/alisa-standalone"


def find_adb() -> str:
    adb = shutil.which("adb")
    if adb:
        return adb
    candidates = []
    if platform.system() == "Windows":
        local = Path(os.environ.get("LOCALAPPDATA", ""))
        candidates += [
            local / "StationMiniRoot" / "tools" / "platform-tools" / "adb.exe",
            local / "Android" / "Sdk" / "platform-tools" / "adb.exe",
        ]
    else:
        home = Path.home()
        candidates += [
            home / ".local" / "share" / "StationMiniRoot" / "tools" / "platform-tools" / "adb",
            Path("/opt/homebrew/bin/adb"),
            Path("/usr/local/bin/adb"),
        ]
    for c in candidates:
        if c.is_file():
            return str(c)
    raise SystemExit("ERROR: 'adb' не найден. Установите Android Platform Tools (ADB) или запустите зависимости в Station Mini Root.")


def find_adb_key(explicit: str | None) -> str | None:
    if explicit:
        p = Path(explicit).expanduser()
        if not p.is_file():
            raise SystemExit(f"ERROR: ADB-ключ не найден: {p}")
        return str(p)
    env_key = os.environ.get("STATION_ADB_KEY") or os.environ.get("ADB_VENDOR_KEYS")
    if env_key and Path(env_key).is_file():
        return env_key
    candidates = [ROOT / "adbkey"]
    if platform.system() == "Windows":
        local = Path(os.environ.get("LOCALAPPDATA", ""))
        candidates += [
            local / "StationMiniRoot" / "work" / "keys" / "adbkey",
            local / "StationMiniRoot" / "work" / "adbkey",
        ]
    else:
        home = Path.home()
        candidates += [
            home / ".local" / "share" / "StationMiniRoot" / "work" / "keys" / "adbkey",
            home / ".local" / "share" / "StationMiniRoot" / "work" / "adbkey",
            home / "Library" / "Application Support" / "StationMiniRoot" / "work" / "keys" / "adbkey",
        ]
    for c in candidates:
        if c.is_file():
            return str(c)
    return None


class AdbClient:
    def __init__(self, adb: str, key: str | None, serial: str | None):
        self.adb = adb
        self.env = dict(os.environ)
        if key:
            self.env["ADB_VENDOR_KEYS"] = key
        self.serial = serial or self._detect_serial()

    def _run(self, args: list[str], timeout: int = 60, check: bool = True) -> subprocess.CompletedProcess[str]:
        cmd = [self.adb]
        if self.serial:
            cmd += ["-s", self.serial]
        cmd += args
        return subprocess.run(cmd, env=self.env, capture_output=True, text=True, timeout=timeout, check=check)

    def _detect_serial(self) -> str:
        res = subprocess.run([self.adb, "devices"], env=self.env, capture_output=True, text=True, timeout=15, check=True)
        devs = []
        for line in res.stdout.splitlines()[1:]:
            parts = line.strip().split()
            if len(parts) >= 2 and parts[1] == "device":
                devs.append(parts[0])
        if not devs:
            raise SystemExit(
                "ERROR: Колонка не обнаружена по USB ADB.\n"
                "Проверьте:\n"
                "  1) Колонка подключена USB-кабелем с передачей данных и уже имеет ADB root (Station Mini Root).\n"
                "  2) Если ключ лежит в нестандартной папке, передайте --adb-key /путь/к/adbkey."
            )
        if len(devs) > 1:
            raise SystemExit(f"ERROR: Найдено несколько ADB-устройств ({', '.join(devs)}). Укажите --serial <ID>.")
        return devs[0]

    def shell(self, script: str, timeout: int = 60, check: bool = True) -> str:
        res = self._run(["shell", script], timeout=timeout, check=check)
        return res.stdout

    def push_file(self, local: Path, remote: str, mode: str) -> None:
        local_sha = hashlib.sha256(local.read_bytes()).hexdigest()
        remote_dir = os.path.dirname(remote)
        stage = f"{remote_dir}/.install-stage.{os.getpid()}"
        self._run(["push", str(local), stage], timeout=120)
        self.shell(f"chmod {mode} '{stage}' && mv -f '{stage}' '{remote}'")
        remote_sha = self.shell(f"sha256sum '{remote}'").strip().split()[0]
        if remote_sha != local_sha:
            raise RuntimeError(f"SHA-256 mismatch for {remote}: local={local_sha} remote={remote_sha}")

    def push_bytes(self, data: bytes, remote: str, mode: str) -> None:
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            tf.write(data)
            tmp_path = Path(tf.name)
        try:
            self.push_file(tmp_path, remote, mode)
        finally:
            tmp_path.unlink(missing_ok=True)


def build_profiles(launch_raw: str, quasar_raw: str) -> tuple[bytes, bytes]:
    launch = copy.deepcopy(json.loads(launch_raw))
    quasar = copy.deepcopy(json.loads(quasar_raw))
    counts = {"--platformd": 0, "--mediad": 0}
    for node in launch.get("nodes", []):
        for task in node.get("tasks", []):
            args = task.get("arg", [])
            for kind in counts:
                if kind not in args:
                    continue
                counts[kind] += 1
                envs = [e for e in task.get("envs", []) if not e.startswith(("LD_PRELOAD=", "ALICE_", "ALSA_CONFIG_PATH="))]
                if kind == "--platformd":
                    envs += [
                        f"LD_PRELOAD={BASE}/vqe_tap.so",
                        f"ALICE_CAPTURE_SOCKET={RUNTIME}/microphone.sock",
                        "ALICE_CAPTURE_GAIN=2.5",
                    ]
                else:
                    envs += [
                        f"LD_PRELOAD={BASE}/tts_gate.so",
                        f"ALICE_QUASAR_CONFIG={BASE}/quasar.speech.json",
                        f"ALSA_CONFIG_PATH={BASE}/tts-asound.conf",
                        f"ALICE_TTS_GATE_FILE={RUNTIME}/tts.lease",
                        f"ALICE_TTS_GATE_STATUS={RUNTIME}/tts-gate.status",
                    ]
                task["envs"] = envs
    if any(v != 1 for v in counts.values()):
        raise RuntimeError(f"Неожиданная структура /system/vendor/quasar/launch.json: {counts}")

    params = quasar["audioclient"]["controller"]["playbackParams"]
    for kind in ("OPUS_STREAM", "PCM_STREAM"):
        pipe = params[kind]["gstPipeline"]
        if pipe == "{STREAM_PIPELINE}":
            pipe = params["common"]["gstProperties"]["STREAM_PIPELINE"]
        if "appsrc name=stream-src" not in pipe or pipe.count("{SINK}") != 1:
            raise RuntimeError(f"Неожиданный GStreamer-маршрут для {kind}")
        params[kind]["gstPipeline"] = pipe.replace(
            "{SINK}",
            "audioconvert ! audioresample ! audio/x-raw,format=S16LE,rate=48000,channels=2 ! alsasink device=alice_native_tts",
        )
    return json.dumps(launch).encode("utf-8"), json.dumps(quasar).encode("utf-8")


def main() -> None:
    ap = argparse.ArgumentParser(description="Установка ChatGPT Voice + OpenAI Dot на Яндекс Станцию Мини 1")
    ap.add_argument("--adb-key", help="Путь к приватному ADB-ключу (adbkey)")
    ap.add_argument("--serial", help="USB серийный номер колонки")
    ap.add_argument("--skip-login", action="store_true", help="Не запускать вход в ChatGPT после установки")
    args = ap.parse_args()

    adb_bin = find_adb()
    key = find_adb_key(args.adb_key)
    client = AdbClient(adb_bin, key, args.serial)
    print(f"=== Подключено к ADB устройству: {client.serial} ===")

    uid = client.shell("id -u").strip()
    if uid != "0":
        raise SystemExit(f"ERROR: Требуется ADB root (uid=0), получено uid={uid}.")

    compat = client.shell("tr '\\000' '\\n' < /proc/device-tree/compatible 2>/dev/null || true")
    qcfg_raw = client.shell("cat /system/vendor/quasar/quasar.cfg")
    if "amlogic" not in compat or '"yandexmini"' not in qcfg_raw:
        raise SystemExit("ERROR: Это не Яндекс Станция Мини 1 (YNDX-0004). Установка остановлена для безопасности.")

    print("1/6 Проверка модели и свободного места (Яндекс Станция Мини 1, root OK)...")
    # Check free space on /data (need >= 45 MiB for clean install, or existing install being upgraded)
    df_out = client.shell("df -k /data | tail -n 1").strip().split()
    if len(df_out) >= 4 and df_out[3].isdigit():
        avail_kb = int(df_out[3])
        used_opt_kb = 0
        du_out = client.shell(
            "du -sk /data/opt/alisa-standalone /data/opt/dot-wake /data/opt/dot-connect-stop /data/opt/station-panel /data/opt/station-vpn 2>/dev/null | awk '{s+=$1} END{print s+0}'"
        ).strip()
        if du_out.isdigit():
            used_opt_kb = int(du_out)
        effective_kb = avail_kb + used_opt_kb
        if effective_kb < 52000:
            raise SystemExit(
                f"ERROR: Недостаточно свободного места на /data: доступно {effective_kb // 1024} МБ, нужно минимум 52 МБ.\n"
                "Освободите место в /data (например, удалите лишние плагины Homebrew) и повторите установку."
            )

    # Generate launch.bridge.json and quasar.speech.json from device's own stock configs
    launch_raw = client.shell("cat /system/vendor/quasar/launch.json")
    launch_bytes, quasar_bytes = build_profiles(launch_raw, qcfg_raw)
    tts_asound = b'</usr/share/alsa/alsa.conf>\npcm.alice_native_tts { type plug slave.pcm "default" }\n'

    print("2/6 Подготовка директорий и остановка прежних сервисов (если есть)...")
    client.shell(
        "mkdir -p /data/opt/alisa-standalone/bin /data/opt/alisa-standalone/state /data/opt/alisa-standalone/sounds "
        "/data/opt/dot-wake/ru /data/opt/dot-connect-stop /data/opt/station-panel /data/opt/station-vpn; "
        "chmod 700 /data/opt/alisa-standalone/state /data/opt/station-vpn; "
        "/data/opt/dot-wake/service.sh stop 2>/dev/null || true; "
        "/etc/init.d/S97station-panel stop 2>/dev/null || true; "
        "/data/opt/alisa-standalone/run.sh stop 2>/dev/null || true; "
        "/data/opt/station-vpn/vpn.sh stop 2>/dev/null || true"
    )

    print("3/6 Загрузка компонентов и проверка SHA-256...")
    files: list[tuple[Path, str, str]] = [
        (PAYLOAD / "alisa-standalone/bin/alisa-standalone", f"{BASE}/bin/alisa-standalone", "0755"),
        (PAYLOAD / "alisa-standalone/profile.sh", f"{BASE}/profile.sh", "0700"),
        (PAYLOAD / "alisa-standalone/run.sh", f"{BASE}/run.sh", "0700"),
        (PAYLOAD / "alisa-standalone/call-dispatch.sh", f"{BASE}/call-dispatch.sh", "0700"),
        (PAYLOAD / "alisa-standalone/indicator.sh", f"{BASE}/indicator.sh", "0700"),
        (PAYLOAD / "alisa-standalone/boot-station.sh", f"{BASE}/boot-station.sh", "0700"),
        (PAYLOAD / "alisa-standalone/vqe_tap.so", f"{BASE}/vqe_tap.so", "0700"),
        (PAYLOAD / "alisa-standalone/mute_gpio.so", f"{BASE}/mute_gpio.so", "0700"),
        (PAYLOAD / "alisa-standalone/native_agent.so", f"{BASE}/native_agent.so", "0700"),
        (PAYLOAD / "alisa-standalone/tts_gate.so", f"{BASE}/tts_gate.so", "0700"),
        (PAYLOAD / "alisa-standalone/focus-0.wav", f"{BASE}/focus-0.wav", "0644"),
        (PAYLOAD / "dot-wake/ensure-runtime.sh", "/data/opt/dot-wake/ensure-runtime.sh", "0755"),
        (PAYLOAD / "dot-wake/launch-listener.sh", "/data/opt/dot-wake/launch-listener.sh", "0755"),
        (PAYLOAD / "dot-wake/run.sh", "/data/opt/dot-wake/run.sh", "0755"),
        (PAYLOAD / "dot-wake/service.sh", "/data/opt/dot-wake/service.sh", "0755"),
        (PAYLOAD / "dot-wake/supervisor.sh", "/data/opt/dot-wake/supervisor.sh", "0755"),
        (PAYLOAD / "dot-wake/listener", "/data/opt/dot-wake/listener", "0755"),
        (PAYLOAD / "dot-wake/wake-actions.txt", "/data/opt/dot-wake/wake-actions.txt", "0644"),
        (PAYLOAD / "dot-wake/wake-keywords-ru.txt", "/data/opt/dot-wake/wake-keywords-ru.txt", "0644"),
        (PAYLOAD / "dot-wake/runtime.tar.gz", "/data/opt/dot-wake/runtime.tar.gz", "0644"),
        (PAYLOAD / "dot-connect-stop/dot-stop-detector", "/data/opt/dot-connect-stop/dot-stop-detector", "0755"),
        (PAYLOAD / "station-panel/station-panel", "/data/opt/station-panel/station-panel", "0755"),
        (PAYLOAD / "station-vpn/sing-box.gz", "/data/opt/station-vpn/sing-box.gz", "0644"),
        (PAYLOAD / "station-vpn/mark.so", "/data/opt/station-vpn/mark.so", "0755"),
        (PAYLOAD / "station-vpn/vpn.sh", "/data/opt/station-vpn/vpn.sh", "0755"),
        (PAYLOAD / "init/S97station-panel", "/etc/init.d/S97station-panel", "0755"),
        (PAYLOAD / "init/S99z-gpt-voice", "/etc/init.d/S99z-gpt-voice", "0755"),
    ]
    for p in sorted((PAYLOAD / "alisa-standalone/sounds").iterdir()):
        if p.is_file():
            files.append((p, f"{BASE}/sounds/{p.name}", "0644"))
    for p in sorted((PAYLOAD / "dot-wake/ru").iterdir()):
        if p.is_file():
            files.append((p, f"/data/opt/dot-wake/ru/{p.name}", "0644"))

    total = len(files)
    for idx, (local_p, remote_p, mode) in enumerate(files, 1):
        print(f"  [{idx}/{total}] {remote_p}")
        client.push_file(local_p, remote_p, mode)

    # Push generated device-specific configs
    client.push_bytes(launch_bytes, f"{BASE}/launch.bridge.json", "0644")
    client.push_bytes(quasar_bytes, f"{BASE}/quasar.speech.json", "0644")
    client.push_bytes(tts_asound, f"{BASE}/tts-asound.conf", "0644")

    # Initialize default mode/env if not already present (never overwrite existing login!)
    client.shell(
        f"[ -f {BASE}/mode ] || printf 'chat\\n' > {BASE}/mode; "
        f"[ -f {BASE}/runtime.env ] || (printf 'export ALISA_STOP_DIR=/data/opt/dot-connect-stop\\n' > {BASE}/runtime.env && chmod 600 {BASE}/runtime.env); "
        "[ -f /data/opt/station-panel/sounds-enabled ] || printf '1\\n' > /data/opt/station-panel/sounds-enabled; "
        "[ -f /data/opt/station-panel/greetings-enabled ] || printf '1\\n' > /data/opt/station-panel/greetings-enabled"
    )

    print("4/6 Распаковка локального распознавания речи (Sherpa-ONNX)...")
    client.shell("/data/opt/dot-wake/ensure-runtime.sh")

    print("5/6 Запуск сервисов на колонке...")
    client.shell(
        "/etc/init.d/S97station-panel start; "
        "/data/opt/alisa-standalone/run.sh start; "
        "/data/opt/dot-wake/service.sh start"
    )

    ip_out = client.shell("ip -4 addr show wlan0 2>/dev/null | awk '/inet /{print $2}' | cut -d/ -f1").strip()
    print("\n6/6 Установка завершена!")
    if ip_out:
        print(f"  Веб-панель колонки: http://{ip_out}:8080/")
    else:
        print("  Веб-панель колонки: http://<IP-КОЛОНКИ>:8080/")

    if not args.skip_login:
        print("\nТеперь войдите в свой аккаунт ChatGPT (и при желании откройте своего агента Dot).")
        ans = input("Запустить мастер входа в ChatGPT прямо сейчас? [Y/n]: ").strip().lower()
        if ans in ("", "y", "yes", "д", "да"):
            login_cmd = [sys.executable, str(ROOT / "login.py"), "--serial", client.serial]
            if key:
                login_cmd += ["--adb-key", key]
            subprocess.run(login_cmd, check=True)


if __name__ == "__main__":
    main()
