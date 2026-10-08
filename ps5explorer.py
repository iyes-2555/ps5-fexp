#!/usr/bin/env python3
"""PC client for the PS5 file explorer payload.

Usage:  python3 ps5explorer.py <ps5-ip> [port]

Commands: ls cd pwd stat cat get put mkdir rm rmdir mv lcd lpwd help quit
Quote paths that contain spaces:  get "/data/my file.txt"
"""
import os
import shlex
import socket
import sys

DEFAULT_PORT = 9030
CHUNK = 128 * 1024


class Explorer:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=20)
        self.rf = self.sock.makefile("rb")
        print(self.line())  # greeting

    def line(self):
        raw = self.rf.readline()
        if not raw:
            raise ConnectionError("connection closed by the console")
        return raw.decode("utf-8", "replace").rstrip("\r\n")

    def send(self, *parts):
        self.sock.sendall(("\t".join(parts) + "\n").encode("utf-8"))

    def simple(self, *parts):
        self.send(*parts)
        print(self.line())

    def block(self, *parts):
        """Commands that answer OK, <lines>, END."""
        self.send(*parts)
        first = self.line()
        if not first.startswith("OK"):
            print(first)
            return None
        lines = []
        while True:
            l = self.line()
            if l == "END":
                return lines
            lines.append(l)

    def ls(self, path=""):
        lines = self.block("ls", path)
        if lines is None:
            return
        rows = []
        for l in lines:
            kind, size, mode, name = l.split(" ", 3)
            rows.append((kind, int(size), mode, name))
        rows.sort(key=lambda r: (r[0] != "d", r[3].lower()))
        for kind, size, mode, name in rows:
            shown = "<dir>" if kind == "d" else human(size)
            print(f"{kind} {mode}  {shown:>10}  {name}{'/' if kind == 'd' else ''}")
        print(f"{len(rows)} entries")

    def help(self):
        lines = self.block("help")
        if lines is not None:
            print("\n".join(lines))
            print("local: lcd <dir>, lpwd")

    def download(self, remote, sink, label):
        self.send("get", remote)
        first = self.line()
        if not first.startswith("OK "):
            print(first)
            return False
        total = int(first.split()[1])
        got = 0
        while got < total:
            data = self.rf.read(min(CHUNK, total - got))
            if not data:
                raise ConnectionError("connection lost during download")
            sink(data)
            got += len(data)
            if label:
                print(f"\r{label}: {human(got)} / {human(total)}", end="", flush=True)
        if label:
            print()
        return True

    def get(self, remote, local=None):
        local = local or os.path.basename(remote.rstrip("/")) or "download.bin"
        tmp = local + ".part"
        with open(tmp, "wb") as f:
            ok = self.download(remote, f.write, f"get {local}")
        if ok:
            os.replace(tmp, local)
            print(f"saved {local}")
        else:
            os.remove(tmp)

    def cat(self, remote):
        buf = bytearray()
        if self.download(remote, buf.extend, None):
            sys.stdout.write(buf.decode("utf-8", "replace"))
            if buf and not buf.endswith(b"\n"):
                print()

    def put(self, local, remote=None):
        if not os.path.isfile(local):
            print(f"no such local file: {local}")
            return
        remote = remote or os.path.basename(local)
        size = os.path.getsize(local)
        self.send("put", remote, str(size))
        first = self.line()
        if first != "READY":
            print(first)
            return
        sent = 0
        with open(local, "rb") as f:
            while True:
                data = f.read(CHUNK)
                if not data:
                    break
                self.sock.sendall(data)
                sent += len(data)
                print(f"\rput {remote}: {human(sent)} / {human(size)}", end="", flush=True)
        print()
        print(self.line())


def human(n):
    n = float(n)
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1024


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    host = sys.argv[1]
    port = int(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_PORT
    ex = Explorer(host, port)

    while True:
        try:
            raw = input("ps5> ")
            args = shlex.split(raw)
        except (EOFError, KeyboardInterrupt):
            print()
            break
        except ValueError as e:
            print(f"parse error: {e}")
            continue
        if not args:
            continue
        cmd, rest = args[0], args[1:]
        try:
            if cmd in ("quit", "exit"):
                ex.simple("quit")
                break
            elif cmd == "ls":
                ex.ls(rest[0] if rest else "")
            elif cmd == "help":
                ex.help()
            elif cmd in ("cd", "pwd", "stat", "mkdir", "rm", "rmdir"):
                ex.simple(cmd, *rest[:1])
            elif cmd == "mv" and len(rest) == 2:
                ex.simple("mv", rest[0], rest[1])
            elif cmd == "get" and rest:
                ex.get(*rest[:2])
            elif cmd == "cat" and rest:
                ex.cat(rest[0])
            elif cmd == "put" and rest:
                ex.put(*rest[:2])
            elif cmd == "lcd" and rest:
                os.chdir(rest[0])
                print(os.getcwd())
            elif cmd == "lpwd":
                print(os.getcwd())
            else:
                print("unknown or incomplete command, type help")
        except (ConnectionError, OSError) as e:
            print(f"error: {e}")
            if isinstance(e, ConnectionError):
                break
    return 0


if __name__ == "__main__":
    sys.exit(main())
