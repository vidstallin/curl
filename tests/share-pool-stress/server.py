#!/usr/bin/env python3
# -*- coding: utf-8 -*-
#***************************************************************************
#                                  _   _ ____  _
#  Project                     ___| | | |  _ \| |
#                             / __| | | | |_) | |
#                            | (__| |_| |  _ <| |___
#                             \___|\___/|_| \_\_____|
#
# Copyright (C) Daniel Stenberg, <daniel@haxx.se>, et al.
#
# This software is licensed as described in the file COPYING, which
# you should have received as part of this distribution. The terms
# are also available at https://curl.se/docs/copyright.html.
#
# You may opt to use, copy, modify, merge, publish, distribute and/or sell
# copies of the Software, and permit persons to whom the Software is
# furnished to do so, under the terms of the COPYING file.
#
# This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
# KIND, either express or implied.
#
# SPDX-License-Identifier: curl
#
###########################################################################
#
"""HTTP/1.1 keep-alive server for the share pool stress test.

  server.py <port>...

The path of a request selects the behaviour:
  /ok           small response, the connection stays open
  /big          64 KB response
  /close        response with "Connection: close"
  /silentclose  normal response, then the server closes without telling
  /drop         close without a response
  /reset        reset the connection without a response
  /slow         response after 0.5 s (the client times out before)

Idle connections are closed after a random 0.2 to 1.2 seconds, and every
connection is closed after a random number of requests. With the environment
variable STRESS_CERT naming a PEM file with certificate and key, the server
speaks TLS.
"""
import asyncio
import os
import random
import socket
import ssl
import struct
import sys

SMALL = b"x" * 64
BIG = b"y" * 65536


async def handle(reader, writer):
    idle = random.uniform(0.2, 1.2)
    max_requests = random.randint(3, 40)
    n = 0
    try:
        while True:
            try:
                line = await asyncio.wait_for(reader.readline(), timeout=idle)
            except asyncio.TimeoutError:
                break
            if not line:
                break
            parts = line.split()
            path = parts[1].decode() if len(parts) > 1 else "/"
            while True:
                h = await reader.readline()
                if h in (b"\r\n", b"\n", b""):
                    break
            n += 1
            if path.startswith("/drop"):
                break
            if path.startswith("/reset"):
                sock = writer.get_extra_info("socket")
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                struct.pack("ii", 1, 0))
                break
            if path.startswith("/slow"):
                await asyncio.sleep(0.5)
            body = BIG if path.startswith("/big") else SMALL
            close = path.startswith("/close") or n >= max_requests
            head = "HTTP/1.1 200 OK\r\nContent-Length: %d\r\n" % len(body)
            if close:
                head += "Connection: close\r\n"
            writer.write(head.encode() + b"\r\n" + body)
            await writer.drain()
            if close or path.startswith("/silentclose"):
                break
    except (ConnectionError, OSError):
        pass
    finally:
        try:
            writer.close()
        except Exception:
            pass


async def main():
    ports = [int(p) for p in sys.argv[1:]]
    servers = []
    ctx = None
    if os.environ.get("STRESS_CERT"):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(os.environ["STRESS_CERT"])
    for p in ports:
        servers.append(await asyncio.start_server(handle, "127.0.0.1", p,
                                                  backlog=1024, ssl=ctx))
    print("listening on", ports, flush=True)
    await asyncio.gather(*(s.serve_forever() for s in servers))

asyncio.run(main())
