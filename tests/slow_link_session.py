"""Two pinned TLS fixture peers through a 1 Mbit/s host-upload loopback proxy."""

import concurrent.futures
import errno
import os
import socket
import subprocess
import sys
import time


BYTES_PER_SECOND = 1_000_000 / 8
MAX_CATCHUP_SECONDS = 0.25
FRAME_BYTES = 960 * 1024


def forward(source, dest, paced, outage=False):
    delivered = 0
    started = time.monotonic()
    release = started
    read_bytes = 0
    last_read = started
    max_read_gap = 0.0
    paused = False
    rate = BYTES_PER_SECOND * (2 if outage else 1)
    try:
        while data := source.recv(4096):
            now = time.monotonic()
            if read_bytes:
                max_read_gap = max(max_read_gap, now - last_read)
            read_bytes += len(data)
            last_read = now
            if paced:
                # Carry elapsed credit across late wakes instead of charging
                # every wake to the next chunk. Limit idle credit so a long
                # pause cannot turn the next frame into an unpaced burst.
                if read_bytes == len(data):
                    release = now
                release = max(release + len(data) / rate,
                              now - MAX_CATCHUP_SECONDS)
                while (remaining := release - time.monotonic()) > 0:
                    time.sleep(remaining)
            if outage and not paced:
                time.sleep(0.150)  # Model return-path delay, including the RTT probe.
            dest.sendall(data)
            delivered += len(data)
            if outage and paced and not paused and delivered >= FRAME_BYTES // 2:
                # Stop reading the bounded socketpair mid-IDR, not merely
                # delaying bytes after the writer has handed them to TCP.
                paused = True
                time.sleep(2.350)
    finally:
        if paced:
            print(f"upload: read {read_bytes}, delivered {delivered} bytes; "
                  f"last read at {last_read - started:.3f} s; "
                  f"largest gap between reads: {max_read_gap:.3f} s", file=sys.stderr, flush=True)
    try:
        dest.shutdown(socket.SHUT_WR)
    except OSError as error:
        if error.errno != errno.ENOTCONN:
            raise
    if outage and paced:
        assert 2.350 <= max_read_gap < 6, max_read_gap
    return delivered, time.monotonic() - started


def main(binary, outage=False):
    upstream, host_fd = socket.socketpair()
    # The host uses the same acceptor seam as embedded FIPS. A local stream
    # pair avoids putting a second autotuned TCP receive window *before* the
    # rate limiter, which would allow the host to send ahead of the link.
    with upstream, host_fd, socket.socket() as listener:
        if outage:
            host_fd.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16 * 1024)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(10)
        upstream.settimeout(12)
        fd = host_fd.fileno()
        env = {**os.environ, "MD_LOG_LEVEL": "debug"}
        if outage:
            env["MD_ROUTE_WRITE_OUTAGE"] = "1"
        with subprocess.Popen([binary, "--slow-host", str(fd)], pass_fds=(fd,),
                              stdout=subprocess.PIPE, text=True, env=env) as host:
            try:
                host_fd.close()
                pin, token = host.stdout.readline().split()
                with subprocess.Popen([binary, "--slow-peer", str(listener.getsockname()[1]),
                                       pin, token], env=env) as peer:
                    try:
                        downstream, _ = listener.accept()
                        with downstream, concurrent.futures.ThreadPoolExecutor(2) as executor:
                            downstream.settimeout(12)
                            downstream.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                            upload = executor.submit(forward, upstream, downstream, True, outage)
                            download = executor.submit(forward, downstream, upstream, False, outage)
                            assert peer.wait(timeout=20) == 0
                            host_rc = host.wait(timeout=5)
                            host_output = host.stdout.read()
                            assert host_rc == 0, host_output
                            print(host_output, end="")
                            sent, seconds = upload.result(timeout=5)
                            try:
                                download.result(timeout=5)
                            except ConnectionResetError:
                                # The peer can close with a delayed final ping
                                # still unread. Both endpoints already passed.
                                if not outage:
                                    raise
                            assert sent >= 2 * FRAME_BYTES
                            assert seconds >= sent / (BYTES_PER_SECOND * (2 if outage else 1))
                            print(f"Verified two framed IDRs and bidirectional keepalives: "
                                  f"{sent} encrypted bytes in {seconds:.2f} s")
                    finally:
                        if peer.poll() is None:
                            peer.kill()
            finally:
                if host.poll() is None:
                    host.kill()


if __name__ == "__main__":
    main(sys.argv[1], outage="--outage" in sys.argv[2:])
