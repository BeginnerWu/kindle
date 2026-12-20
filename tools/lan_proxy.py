#!/usr/bin/env python3
"""Minimal HTTP CONNECT proxy for IPv4-only clients (e.g. Kindle) reaching
IPv6-only servers.

Run it on a LAN machine that has IPv6 connectivity, for example a Windows PC
that can open the server in a browser:

    python tools/lan_proxy.py 3128

Then set in the Kindle's /mnt/us/lightreader/config.ini:

    [server]
    proxy = 192.168.1.20:3128

Use the LAN IPv4 address of the machine running this script. Allow port 3128
through its firewall for the local/private network. TLS still runs end to end
between the Kindle and the real server, so certificate verification is
unchanged. Only use this on a trusted local network.
"""

import argparse
import select
import socket
import threading


def tunnel(client, target):
    socks = {client, target}
    try:
        while socks:
            readable, _, _ = select.select(list(socks), [], [], 300)
            if not readable:
                break
            for sock in readable:
                try:
                    data = sock.recv(65536)
                except OSError:
                    data = b""
                if data:
                    other = target if sock is client else client
                    try:
                        other.sendall(data)
                    except OSError:
                        return
                else:
                    socks.discard(sock)
                    other = target if sock is client else client
                    try:
                        other.shutdown(socket.SHUT_WR)
                    except OSError:
                        pass
                    try:
                        sock.close()
                    except OSError:
                        pass
    finally:
        for sock in (client, target):
            try:
                sock.close()
            except OSError:
                pass


def handle(client, verbose):
    try:
        client.settimeout(15)
        data = b""
        while b"\r\n\r\n" not in data and len(data) < 16384:
            chunk = client.recv(4096)
            if not chunk:
                return
            data += chunk
        head, _, extra = data.partition(b"\r\n\r\n")
        if not extra and b"\r\n\r\n" not in data:
            return
        line = head.split(b"\r\n", 1)[0].decode("latin1")
        parts = line.split()
        if len(parts) != 3 or parts[0].upper() != "CONNECT":
            client.sendall(b"HTTP/1.1 405 Method Not Allowed\r\n"
                           b"Content-Length: 0\r\n\r\n")
            return
        authority = parts[1]
        if authority.startswith("["):
            close = authority.find("]")
            if close < 0 or close + 2 > len(authority):
                raise ValueError("bad authority")
            host = authority[1:close]
            port = int(authority[close + 2:])
        else:
            host, port_s = authority.rsplit(":", 1)
            port = int(port_s)
        if not host or port <= 0 or port > 65535:
            raise ValueError("bad authority")
        try:
            target = socket.create_connection((host, port), timeout=15)
        except OSError:
            client.sendall(b"HTTP/1.1 502 Bad Gateway\r\n"
                           b"Content-Length: 0\r\n\r\n")
            return
        if verbose:
            print(f"CONNECT {host}:{port}", flush=True)
        client.sendall(b"HTTP/1.1 200 Connection established\r\n\r\n")
        if extra:
            target.sendall(extra)
        client.settimeout(None)
        target.settimeout(None)
        tunnel(client, target)
    except (OSError, ValueError):
        pass
    finally:
        try:
            client.close()
        except OSError:
            pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", nargs="?", type=int, default=3128,
                        help="TCP port to listen on (default: 3128)")
    parser.add_argument("--bind", default="0.0.0.0",
                        help="IPv4 address to bind (default: 0.0.0.0)")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(16)
    print(f"HTTP CONNECT proxy listening on {args.bind}:{args.port}",
          flush=True)
    while True:
        client, addr = srv.accept()
        if args.verbose:
            print(f"client {addr[0]}", flush=True)
        threading.Thread(target=handle, args=(client, args.verbose),
                         daemon=True).start()


if __name__ == "__main__":
    main()
