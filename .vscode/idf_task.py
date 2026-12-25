"""Interactive repository tasks. Run with the ESP-IDF virtualenv Python."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
LAST = Path(__file__).with_name(".last-project")
TARGET = re.compile(r'^CONFIG_IDF_TARGET="([a-z0-9_]+)"', re.M)


def projects():
    found = {}
    for folder, dirs, files in os.walk(ROOT / "esp32"):
        dirs[:] = [d for d in dirs if not d.startswith((".", "build")) and
                   d not in ("managed_components", "components", "main")]
        if "CMakeLists.txt" not in files:
            continue
        path = Path(folder)
        cmake = (path / "CMakeLists.txt").read_text(encoding="utf-8-sig")
        if re.search(r"(?im)^\s*include\s*\([^\n)]*project\.cmake", cmake):
            found[path.relative_to(ROOT / "esp32").as_posix()] = path
    return dict(sorted(found.items()))


def target(path):
    for name in ("sdkconfig", "sdkconfig.defaults"):
        file = path / name
        if file.is_file():
            m = TARGET.search(file.read_text(encoding="utf-8-sig"))
            if m:
                return m[1]
    return None


def ask(prompt):
    value = input(prompt).strip()
    if value.lower() == "q":
        raise SystemExit("已取消")
    return value


def select_project(found):
    if not found:
        raise SystemExit("esp32/ 下未找到 ESP-IDF 工程")
    default = LAST.read_text(encoding="utf-8").strip() if LAST.exists() else ""
    if default not in found:
        default = "airm3_adv" if "airm3_adv" in found else next(iter(found))
    names = list(found)
    for i, name in enumerate(names, 1):
        print(f"{i:2}  {name:<24} {target(found[name]) or 'IDF auto'}")
    while True:
        name = ask(f"工程编号或名称 [回车选 {default}，q 退出] > ") or default
        if name.isdecimal() and 1 <= int(name) <= len(names):
            name = names[int(name) - 1]
        if name in found:
            LAST.write_text(name, encoding="utf-8")
            return found[name]
        print("工程不存在，请重新选择。")


def select_port():
    from serial.tools import list_ports
    ports = sorted(list_ports.comports())
    if not ports:
        raise SystemExit("未检测到串口，请检查 USB 连接和驱动。")
    for i, port in enumerate(ports, 1):
        print(f"{i:2}  {port.device}  {port.description}")
    while True:
        value = ask("串口编号或 COM 名称 [q 退出] > ").upper()
        for i, port in enumerate(ports, 1):
            if value in (str(i), port.device.upper()):
                return port.device
        print("请选择列表中的串口。")


def run(action):
    idf = Path(os.environ["IDF_PATH"]) / "tools" / "idf.py"
    if not idf.is_file():
        raise SystemExit(f"找不到 {idf}")
    command = [sys.executable, str(idf)]
    found = projects()
    if action == "check":
        print(f"Python: {sys.executable}\nIDF: {idf}\n工程数量: {len(found)}")
        for tool in ("cmake", "ninja", "xtensa-esp-elf-gcc"):
            exe = shutil.which(tool)
            if not exe:
                raise SystemExit(f"找不到 {tool}")
            print(exe)
            subprocess.run([exe, "--version"], check=True)
        return subprocess.call(command + ["--version"])

    path = select_project(found)
    chip = target(path)
    env = os.environ.copy()
    # sdkconfig wins over defaults. Never call set-target or delete user settings.
    if chip:
        env["IDF_TARGET"] = chip
    print(f"工程 {path} | 芯片 {env.get('IDF_TARGET', 'IDF auto')}")
    if action == "build":
        command.append("build")
    else:
        port = select_port()
        command.extend(["-p", port])
        if action in ("flash", "flash-monitor"):
            answer = ask(f"即将写入 {path.name} 到 {port}，波特率 115200。输入 FLASH 确认 > ")
            if answer != "FLASH":
                raise SystemExit("已取消，未写入设备")
            command.extend(["-b", "115200", "flash"])
        if action in ("monitor", "flash-monitor"):
            print("退出串口监控请按 Ctrl+]")
            command.append("monitor")
    print(subprocess.list2cmdline(command), flush=True)
    return subprocess.call(command, cwd=path, env=env)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=["check", "build", "flash", "monitor", "flash-monitor"])
    try:
        sys.exit(run(parser.parse_args().action))
    except (KeyboardInterrupt, EOFError):
        sys.exit("已取消")
