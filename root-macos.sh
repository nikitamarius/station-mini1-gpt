#!/usr/bin/env bash
# Получение ADB root на Станции Мини 1 (YNDX-0004) прямо на macOS (Apple Silicon / Intel).
# Работа с USB идёт нативно на macOS, пересборка Linux-образа UBIFS — в локальном Docker-контейнере.
set -euo pipefail

if [ "$(uname -s)" != "Darwin" ]; then
  echo "Этот скрипт предназначен только для macOS. Для Windows и Linux используйте StationMiniRoot." >&2
  exit 1
fi

BASE_DIR="${HOME}/.local/share/StationMiniRoot"
REPO_DIR="${BASE_DIR}/repo"
WORK_DIR="${BASE_DIR}/work"
IMAGE_NAME="station-mini-builder"

echo "=== Подготовка root для Станции Мини 1 на macOS ==="

# 1. Проверка Docker
if ! command -v docker >/dev/null 2>&1; then
  echo "ERROR: Docker не установлен." >&2
  echo "Установите Docker Desktop (https://www.docker.com/products/docker-desktop/) или OrbStack (https://orbstack.dev/), запустите его и повторите ./root-macos.sh" >&2
  exit 1
fi
if ! docker info >/dev/null 2>&1; then
  echo "ERROR: Docker установлен, но не запущен. Откройте Docker Desktop / OrbStack и повторите ./root-macos.sh" >&2
  exit 1
fi

# 2. Проверка Python 3 и Git
for bin in python3 git; do
  if ! command -v "$bin" >/dev/null 2>&1; then
    echo "ERROR: '$bin' не найден. Установите Xcode Command Line Tools: xcode-select --install" >&2
    exit 1
  fi
done

# 3. Проверка ADB
if ! command -v adb >/dev/null 2>&1; then
  if command -v brew >/dev/null 2>&1; then
    echo "Устанавливаю ADB (android-platform-tools) через Homebrew..."
    brew install android-platform-tools
  else
    echo "ERROR: 'adb' не найден. Установите Homebrew (https://brew.sh) и выполните: brew install android-platform-tools" >&2
    exit 1
  fi
fi

mkdir -p "$BASE_DIR" "$WORK_DIR"

# 4. Клонируем оригинальный StationMiniRoot
if [ ! -d "$REPO_DIR/.git" ]; then
  echo "Скачиваю StationMiniRoot..."
  git clone --depth 1 https://github.com/hertebeznat-cell/alice-station-1-mini-root.git "$REPO_DIR"
fi

# 5. Настраиваем Python venv с pyusb + libusb-package
if [ ! -x "$REPO_DIR/.venv/bin/python" ]; then
  echo "Создаю локальное окружение Python..."
  python3 -m venv "$REPO_DIR/.venv"
  "$REPO_DIR/.venv/bin/pip" install --quiet --upgrade pip
  "$REPO_DIR/.venv/bin/pip" install --quiet -r "$REPO_DIR/requirements.txt"
fi

# 6. Собираем компактный Docker-образ для пересборки UBIFS (один раз)
if ! docker image inspect "$IMAGE_NAME" >/dev/null 2>&1; then
  echo "Собираю Docker-образ для сборки прошивки (делается один раз, ~30-60 сек)..."
  TMP_DOCKERFILE="$(mktemp)"
  trap 'rm -f "$TMP_DOCKERFILE"' EXIT
  cat > "$TMP_DOCKERFILE" <<'DOCKERFILE'
FROM python:3.11-slim-bookworm
RUN apt-get update && apt-get install -y --no-install-recommends \
    mtd-utils fakeroot gcc liblzo2-dev \
    && rm -rf /var/lib/apt/lists/*
RUN pip install --no-cache-dir ubi-reader==0.8.14 python-lzo
WORKDIR /repo
DOCKERFILE
  docker build -t "$IMAGE_NAME" -f "$TMP_DOCKERFILE" "$REPO_DIR"
  rm -f "$TMP_DOCKERFILE"
fi

# 7. Записываем macOS-раннер поверх StationMiniRoot
cat > "$REPO_DIR/macos_root.py" <<'PYEOF'
#!/usr/bin/env python3
"""macOS ARM64/x64 CLI runner for StationMiniRoot (USB on macOS + Linux image builder in Docker)."""

from __future__ import annotations

import argparse
import time
from pathlib import Path

from station_root.workflow import ROOT_BOOT_TIMEOUT, Workflow, validate_image

REPO = Path(__file__).resolve().parent


class DockerWorkflow(Workflow):
    def _builder_command(self, config, source, public, output):
        work = Path(config["work"]).resolve()
        src_rel = Path(source).resolve().relative_to(work).as_posix()
        pub_rel = Path(public).resolve().relative_to(work).as_posix()
        out_rel = Path(output).resolve().relative_to(work).as_posix()
        return [
            "docker",
            "run",
            "--rm",
            "-v",
            f"{REPO}:/repo:ro",
            "-v",
            f"{work}:/work",
            "station-mini-builder",
            "fakeroot",
            "--",
            "python3",
            "-m",
            "station_root.image_builder",
            f"/work/{src_rel}",
            f"/work/{pub_rel}",
            f"/work/{out_rel}",
        ]


def print_progress(done: int, total: int) -> None:
    if total <= 0:
        return
    pct = int(done * 100 / total)
    if done == total or pct % 10 == 0:
        if getattr(print_progress, "_last", None) != (pct, total):
            print_progress._last = (pct, total)
            mb_done = done / (1024 * 1024)
            mb_total = total / (1024 * 1024)
            print(f"  Прогресс: {pct:3d}% ({mb_done:.1f} / {mb_total:.1f} MiB)", flush=True)


def run_root(work_dir: Path, block_updates: bool = True) -> None:
    work_dir = work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    wf = DockerWorkflow(log=lambda msg: print(msg, flush=True), progress=print_progress)
    config = {
        "work": str(work_dir),
        "adb": "",
        "block_updates": block_updates,
    }
    adb = wf.adb_binary(config)
    print(f"ADB: {adb}", flush=True)
    print(f"Рабочая папка и бэкап: {work_dir}", flush=True)

    try:
        wf.connect()
        backup, digest = wf.backup(work_dir)
        wf.save_session(
            work_dir,
            pending_backup=str(backup),
            pending_source_sha256=digest,
            pending_state="backed-up",
        )
        job = dict(config, source=str(backup))
        image = wf.host_operation(lambda: wf.prepare(job))
        report = validate_image(image)
        if report["source_sha256"] != digest:
            raise ValueError("Prepared image does not match this backup")
        wf.save_session(
            work_dir,
            original_backup=str(backup),
            source_sha256=digest,
            image=str(image),
            state="prepared",
            restore_eligible=True,
            ota_disabled=report["ota_disabled"],
        )
        wf.flash(dict(job, image=str(image)), original=(backup, digest))
        wf.save_session(work_dir, state="written-and-verified")
        wf.reboot()

        print("Ожидаю загрузку колонки и появление ADB (до 180 сек)...", flush=True)
        deadline = time.monotonic() + ROOT_BOOT_TIMEOUT
        last_error = ""
        serial = None
        while time.monotonic() < deadline:
            try:
                serial = wf.verify(config, expected_ota=report["ota_disabled"])
                break
            except Exception as exc:
                last_error = str(exc)
                time.sleep(3)
        if not serial:
            raise RuntimeError(
                "Прошивка записана и проверена, но ADB root не подтверждён за 180 сек: " + last_error
            )
        wf.save_session(work_dir, state="root-verified", serial=serial)
        print(f"\n=== УСПЕХ! ROOT ПОДТВЕРЖДЁН (serial: {serial}) ===", flush=True)
        print(f"Бэкап прошивки: {work_dir}", flush=True)
        print(f"Ключ ADB:       {work_dir / 'keys' / 'adbkey'}", flush=True)
        print("\nТеперь запустите установщик ChatGPT Voice + Dot: ./install.sh", flush=True)
    finally:
        wf.close()


def main() -> None:
    parser = argparse.ArgumentParser(description="Root Station Mini 1 (YNDX-0004) from macOS")
    parser.add_argument("--work", type=Path, default=REPO / "workspace")
    parser.add_argument("--allow-ota", action="store_true")
    args = parser.parse_args()
    run_root(args.work, block_updates=not args.allow_ota)


if __name__ == "__main__":
    main()
PYEOF

echo ""
echo "Отключите колонку от розетки и подключите её к Mac по USB-C кабелю с передачей данных."
echo "Если колонка уже подключена — переподключите кабель, когда скрипт попросит."
echo ""

"$REPO_DIR/.venv/bin/python" "$REPO_DIR/macos_root.py" --work "$WORK_DIR" "$@"
