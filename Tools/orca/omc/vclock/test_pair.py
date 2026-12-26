"""Real libomc over the same loopback transport used by Orca, with synthetic game state."""

import subprocess
import sys
from pathlib import Path


def seat_environment():
    settings = {"YG_VCLOCK": "1"}
    if sys.platform == "win32":
        # Winsock needs the system directory even in the isolated test seats.
        import ctypes
        root = ctypes.create_unicode_buffer(32768)
        if not ctypes.windll.kernel32.GetWindowsDirectoryW(root, len(root)):
            raise ctypes.WinError()
        settings["SystemRoot"] = root.value
    return settings


def pair(binary, *profile, corrupt=False):
    relay = Path(__file__).with_name("vclock_relay.py")
    server = subprocess.Popen([sys.executable, "-B", relay, *profile],
                              stdout=subprocess.PIPE, text=True)
    clients = []
    try:
        port = server.stdout.readline().strip()
        assert port.isdigit()
        for seat in ("1", "0"):
            clients.append(subprocess.Popen(
                [binary, port, seat, "corrupt" if corrupt else "clean"],
                env=seat_environment(), stdout=subprocess.PIPE, text=True))
        rows = [tuple(map(int, client.communicate(timeout=45)[0].split())) for client in clients]
        assert all(client.returncode == 0 for client in clients)
        assert server.wait(timeout=5) == 0
        assert rows[0][0] == rows[1][0], rows
        assert rows[0][5] == rows[1][5] > 0, rows
        print(profile, "desync" if corrupt else "clean", rows)
        return rows
    finally:
        for process in [*clients, server]:
            if process.poll() is None:
                process.kill()
            process.wait()


if __name__ == "__main__":
    binary = sys.argv[1]
    subprocess.run([binary, "--driver"], env={}, check=True, timeout=10)
    fixed = pair(binary, "--delay", "3")
    assert all(row[3] == 100100 for row in fixed), fixed
    profile = ("--delay", "5", "--jitter", "3", "--loss-ppm", "20000", "--seed", "34")
    noisy = pair(binary, *profile)
    assert any(row[4] > 0 for row in noisy), noisy
    assert noisy == pair(binary, *profile)
    pair(binary, "--delay", "3", corrupt=True)
