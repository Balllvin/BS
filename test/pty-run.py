# Run one shell command in a pseudo-terminal and relay it over this process's stdio. Used by the TUI tests on macOS,
# where BSD `script` refuses a piped stdin. Exits with the command's exit status.
import os, pty, select, signal, subprocess, sys

cmd = sys.argv[1]
pid, fd = pty.fork()
if pid == 0:
    os.execvp('sh', ['sh', '-c', cmd])
# A test that stops this helper must stop the terminal program too, as a closed terminal would: hang up its group.
def descendants(root):
    kids = {}
    for line in subprocess.run(['ps', '-A', '-o', 'pid=,ppid='], capture_output=True, text=True).stdout.splitlines():
        fields = line.split()
        if len(fields) == 2:
            kids.setdefault(int(fields[1]), []).append(int(fields[0]))
    found, todo = [], [root]
    while todo:
        for k in kids.get(todo.pop(), []):
            found.append(k)
            todo.append(k)
    return found

def hang_up(signum, frame):
    for p in [pid] + descendants(pid):
        try:
            os.kill(p, signal.SIGHUP)
        except OSError:
            pass
    sys.exit(128 + signum)
signal.signal(signal.SIGTERM, hang_up)
signal.signal(signal.SIGHUP, hang_up)
stdin_fd = sys.stdin.fileno()
stdout = sys.stdout.buffer
stdin_open = True
while True:
    watch = [fd] + ([stdin_fd] if stdin_open else [])
    ready, _, _ = select.select(watch, [], [], 0.1)
    if fd in ready:
        try:
            data = os.read(fd, 65536)
        except OSError:
            break
        if not data:
            break
        stdout.write(data)
        stdout.flush()
    if stdin_open and stdin_fd in ready:
        data = os.read(stdin_fd, 65536)
        if not data:
            # The test that started this helper is gone: take the terminal program down with it.
            hang_up(signal.SIGHUP, None)
        else:
            os.write(fd, data)
_, status = os.waitpid(pid, 0)
sys.exit(os.waitstatus_to_exitcode(status))
