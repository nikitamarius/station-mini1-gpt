#!/usr/bin/env python3
"""Clean uninstaller: removes ChatGPT Voice + Dot + panel from Mini 1 and restores stock Alice."""

from __future__ import annotations

import argparse

from install import AdbClient, find_adb, find_adb_key


def main() -> None:
    ap = argparse.ArgumentParser(description="Удаление ChatGPT Voice + Dot с Яндекс Станции Мини 1")
    ap.add_argument("--adb-key", help="Путь к приватному ADB-ключу (adbkey)")
    ap.add_argument("--serial", help="USB серийный номер колонки")
    args = ap.parse_args()

    client = AdbClient(find_adb(), find_adb_key(args.adb_key), args.serial)
    print(f"Отключаю сервисы и возвращаю штатную Алису на {client.serial}...")
    client.shell(
        "/data/opt/dot-wake/service.sh stop 2>/dev/null || true; "
        "/etc/init.d/S97station-panel stop 2>/dev/null || true; "
        "/data/opt/alisa-standalone/run.sh stop 2>/dev/null || true; "
        "/data/opt/station-vpn/vpn.sh stop 2>/dev/null || true; "
        "rm -f /etc/init.d/S97station-panel /etc/init.d/S99z-gpt-voice; "
        "rm -rf /data/opt/alisa-standalone /data/opt/dot-wake /data/opt/dot-connect-stop /data/opt/station-panel /data/opt/station-vpn "
        "/tmp/alisa-standalone /tmp/sherpa-rt /tmp/dot-wake-rt /tmp/sing-box /tmp/station-vpn.*; "
        "/system/vendor/quasar/q restart"
    )
    print("Готово! Штатная Алиса восстановлена. (ADB root при желании снимается через Station Mini Root → Восстановить бэкап.)")


if __name__ == "__main__":
    main()
