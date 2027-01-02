"""Answer an editor question in a terminal and check what the person saw."""
import errno
import os
import select
import subprocess
import time


def answer(args, cwd, env, *expected, reply="yes"):
    master, slave = os.openpty()
    try:
        interactive = env.copy()
        interactive.pop("JAGE_BATCH", None)
        with subprocess.Popen(args, cwd=cwd, env=interactive, stdin=slave, stdout=slave, stderr=slave) as job:
            os.close(slave)
            slave = None
            output = bytearray()
            end = time.monotonic() + 120
            answered = False
            try:
                while select.select([master], [], [], max(0, end - time.monotonic()))[0]:
                    try:
                        data = os.read(master, 8192)
                    except OSError as error:
                        if error.errno == errno.EIO:
                            break
                        raise
                    if not data:
                        break
                    output.extend(data)
                    if not answered and b"[y/N]" in output:
                        for item in expected:
                            assert item.encode() in output, (item, output[-1800:])
                        os.write(master, (reply + "\n").encode())
                        answered = True
                job.wait(timeout=10)
            finally:
                if job.poll() is None:
                    job.kill()
        text = output.decode(errors="replace")
        assert answered and (job.returncode == 0) == (reply == "yes"), text[-1800:]
    finally:
        os.close(master)
        if slave is not None:
            os.close(slave)


if __name__ == "__main__":
    import sys

    answer(sys.argv[2:], os.getcwd(), os.environ, "Garden Tools", sys.argv[1])
