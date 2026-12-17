"""Linux CI process supervisor for tests spawning foreground or daemonized servers."""
import ctypes
import os
from pathlib import Path
import signal
import subprocess
import sys
import time


def reap():
    # The test has exited. Only its orphaned descendants can be our children now.
    children = Path(f"/proc/self/task/{os.getpid()}/children")
    start = time.monotonic()
    signalled = set()
    while True:
        try:
            if os.waitpid(-1, os.WNOHANG)[0]:
                continue
        except ChildProcessError:
            return not signalled
        elapsed = time.monotonic() - start
        if elapsed > 5:
            print("Unable to reap test children:", children.read_text(), file=sys.stderr)
            return False
        if elapsed > 0.5:
            for pid in map(int, children.read_text().split()):
                sig = signal.SIGKILL if elapsed > 3 else signal.SIGTERM
                if (pid, sig) not in signalled:
                    print(f"Leaked test process {pid}, sending {sig.name}", file=sys.stderr)
                    signalled.add((pid, sig))
                    try:
                        os.kill(pid, sig)
                    except ProcessLookupError:
                        pass
        time.sleep(0.02)


def main():
    # PR_SET_CHILD_SUBREAPER keeps double-forked servers in this test's scope.
    if ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0):
        raise OSError(ctypes.get_errno(), "Cannot install CI child subreaper")
    proc = subprocess.Popen(sys.argv[1:])

    cancelled = False

    def terminate(_signum, _frame):
        nonlocal cancelled
        cancelled = True

    signal.signal(signal.SIGTERM, terminate)
    signal.signal(signal.SIGINT, terminate)
    while not cancelled:
        try:
            proc.wait(timeout=0.2)
            break
        except subprocess.TimeoutExpired:
            continue
    if cancelled and proc.poll() is None:
        # Leave time to collect even a daemonized grandchild inside timeout's 10s grace period.
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    code = proc.returncode
    clean = reap()
    return code or int(not clean)


if __name__ == "__main__":
    sys.exit(main())
