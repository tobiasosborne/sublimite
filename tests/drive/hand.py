"""Drives one editor by hand: it stays open between calls, so that a person or an agent can look
at a picture, decide, and go on.

    python3 -B tests/drive/hand.py open --exe build/sublimite-v2 FILE [--size 1200x800] &
    python3 -B tests/drive/hand.py do 'type Hello, wörld' 'key Return 2' 'shot /dev/shm/gui-fuzz/a.png'
    python3 -B tests/drive/hand.py do close

FILE is copied into the sandbox. Steps: type TEXT (\\n and \\t are keys), key CHORD [N], hold KEY MS,
click X Y [shift] [N], drag X Y X2 Y2, wheel N, resize W H, focus on|off, wait MS, shot PATH,
file (the bytes on disk), title, usage, logs, window-close, close.
"""

import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import sys
import time

from drive import SCRATCH, DriveError, Editor, Server, reported, target_for


def act(editor, path, line):
    name, _, rest = line.partition(" ")
    words = rest.split()
    if name == "type":
        editor.type(rest.replace("\\n", "\n").replace("\\t", "\t"))
    elif name == "key":
        editor.key(words[0], int(words[1]) if len(words) > 1 else 1)
    elif name == "hold":
        editor.hold(words[0], True)
        time.sleep(int(words[1]) / 1000)
        editor.hold(words[0], False)
    elif name == "click":
        numbers = [int(w) for w in words if w != "shift"]
        editor.click(*numbers[:2], shift="shift" in words, count=numbers[2] if len(numbers) > 2 else 1)
    elif name == "drag":
        x, y, to_x, to_y = map(int, words)
        editor.move(x, y)
        editor.button(1, True)
        for i in range(1, 11):
            editor.move(x + (to_x - x) * i // 10, y + (to_y - y) * i // 10)
            time.sleep(.01)
        editor.button(1, False)
    elif name == "wheel":
        editor.wheel(int(rest))
    elif name == "resize":
        editor.resize(*map(int, words))
    elif name == "focus":
        editor.focus(rest == "on")
    elif name == "wait":
        time.sleep(int(rest) / 1000)
    elif name == "shot":
        editor.settle()
        return str(editor.screenshot(rest))
    elif name == "file":
        return repr(path.read_bytes()[:4000])
    elif name == "title":
        return editor.title()
    elif name == "usage":
        return str(editor.usage())
    elif name == "logs":
        return "\n".join(f"{p}: {p.read_text(errors='replace')[-3000:]}" for p in editor.logs.iterdir())
    elif name == "window-close":
        editor.ask_close()
    else:
        return f"unknown step {name!r}"
    return ""


def serve(args, address):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))   # and clean up
    base = SCRATCH / f"hand{os.getpid()}"
    server = Server(base)
    editor = Editor(server, target_for(args.role, args.exe), SCRATCH, sanitized=args.sanitized,
                    size=tuple(map(int, args.size.split("x"))))
    try:
        path = editor.work / (args.steps[0].rsplit("/", 1)[-1] if args.steps else "untitled.txt")
        shutil.copyfile(args.steps[0], path) if args.steps else path.write_bytes(b"")
        editor.start(path)
        address.unlink(missing_ok=True)
        with socket.socket(socket.AF_UNIX) as listener:
            listener.bind(str(address))
            listener.listen()
            while True:
                peer, _ = listener.accept()
                with peer, peer.makefile("rw") as stream:
                    answers = []
                    steps = json.loads(stream.readline())
                    for step in steps:
                        if step == "close":
                            break
                        if editor.process.poll() is not None:
                            answers.append(f"the editor has ended, status {editor.process.returncode}")
                            if step.split()[0] not in ("file", "logs", "wait"):
                                continue
                        try:
                            answers.append(act(editor, path, step))
                        except DriveError as error:
                            answers.append(f"{step!r}: {error}")
                    stream.write(json.dumps(answers) + "\n")
                    stream.flush()
                    if "close" in steps:
                        return
    finally:
        address.unlink(missing_ok=True)
        editor.forget()
        server.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=["open", "do"])
    parser.add_argument("steps", nargs="*")
    parser.add_argument("--exe")
    parser.add_argument("--role", choices=["v1", "v2"], default="v2")
    parser.add_argument("--sanitized", action="store_true")
    parser.add_argument("--size", default="1200x800")
    parser.add_argument("--name", default="hand", help="to keep several editors apart")
    args = parser.parse_intermixed_args()
    SCRATCH.mkdir(mode=0o700, exist_ok=True)
    address = SCRATCH / f"{args.name}.sock"
    if args.action == "open":
        return serve(args, address)
    with socket.socket(socket.AF_UNIX) as peer:
        peer.connect(str(address))
        with peer.makefile("rw") as stream:
            stream.write(json.dumps(args.steps) + "\n")
            stream.flush()
            for answer in json.loads(stream.readline()):
                if answer:
                    print(answer)
    return 0


if __name__ == "__main__":
    sys.exit(reported(main))
