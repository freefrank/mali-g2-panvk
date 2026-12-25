"""Interleave two persistent vulkan_fsrun commands and emit fsrun_summary input."""

import argparse
import os
import re
import select
import signal
import subprocess
import time
from contextlib import ExitStack, contextmanager


def lines(pipe, timeout):
    pending = b""
    while True:
        deadline = time.monotonic() + timeout
        while b"\n" not in pending:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([pipe], [], [], remaining)[0]:
                raise TimeoutError("No response from vulkan_fsrun")
            data = os.read(pipe.fileno(), 4096)
            if not data:
                raise RuntimeError("vulkan_fsrun exited before completing a round")
            pending += data
        line, pending = pending.split(b"\n", 1)
        yield line.decode()


@contextmanager
def worker(command, timeout):
    env = dict(os.environ, FSRUN_STREAM="1")
    with subprocess.Popen(command, env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, start_new_session=True) as proc:
        try:
            output = lines(proc.stdout, timeout)
            if next(output) != "FSRUN_READY":
                raise ValueError("Expected FSRUN_READY")
            yield proc.stdin, output
            proc.stdin.close()
            if proc.wait(timeout=timeout):
                raise RuntimeError(f"vulkan_fsrun exited with {proc.returncode}")
        finally:
            if proc.poll() is None:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass


def schedule(modes, pairs, warmup):
    for _ in range(warmup):
        for mode in modes:
            yield mode, False
    for i in range(pairs):
        first, second = modes if i % 2 == 0 else modes[::-1]
        if i:
            yield second, False
        yield first, True
        yield second, True


def run_session(case, modes, command, pairs, warmup, timeout, expected):
    with ExitStack() as stack:
        workers = {mode: stack.enter_context(worker(
            [arg.replace("{mode}", mode) for arg in command], timeout)) for mode in modes}
        for i, (mode, measured) in enumerate(schedule(modes, pairs, warmup)):
            pipe, output = workers[mode]
            pipe.write(b"run\n")
            pipe.flush()
            window, result = next(output), next(output)
            if not window.startswith("FSRUN_WINDOW ") or not result.startswith("FSRUN_RESULT "):
                raise ValueError(f"Invalid response from {mode}")
            match = re.search(r" hash=([a-f0-9]{16})\b", result)
            if not match or (expected is not None and match[1] != expected):
                raise ValueError(f"Output hash missing or changed for {case} {mode} round {i}")
            expected = match[1]
            if measured:
                print(case, mode, window)
                print(result, flush=True)
    return expected


def run(case, modes, command, pairs, warmup, timeout, sessions=1):
    if sessions < 1 or pairs < sessions:
        raise ValueError("Each session needs at least one pair")
    expected = None
    per_session, remainder = divmod(pairs, sessions)
    for i in range(sessions):
        label = case if sessions == 1 else f"{case}@{i + 1}"
        order = modes if i % 2 == 0 else modes[::-1]
        expected = run_session(label, order, command, per_session + (i < remainder),
                               warmup, timeout, expected)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", required=True)
    parser.add_argument("--modes", nargs=2, default=["old", "new"])
    parser.add_argument("--pairs", type=int, default=6)
    parser.add_argument("--sessions", type=int, default=1,
                        help="split pairs across fresh worker sets, reversing launch order "
                             "and reporting each as case@N")
    parser.add_argument("--warmup", type=int, default=1)
    parser.add_argument("--timeout", type=int, default=90)
    parser.add_argument("command", nargs="+", help="command with a {mode} placeholder")
    args = parser.parse_args()
    if not any("{mode}" in arg for arg in args.command):
        parser.error("command must contain {mode}")
    if len(set(args.modes)) != 2 or any(not re.fullmatch(r"\S+", x)
                                        for x in [args.case, *args.modes]):
        parser.error("use distinct modes and single-word labels")
    if args.pairs < 1 or args.warmup < 0 or args.timeout < 1:
        parser.error("invalid pairs, warmup or timeout")
    if not 1 <= args.sessions <= args.pairs:
        parser.error("--sessions must be between 1 and --pairs")
    run(args.case, args.modes, args.command, args.pairs, args.warmup, args.timeout,
        args.sessions)


if __name__ == "__main__":
    main()
