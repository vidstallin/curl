<!--
Copyright (C) Daniel Stenberg, <daniel@haxx.se>, et al.

SPDX-License-Identifier: curl
-->

# Stress test for a share's connection pool used from several threads

`CURLSHOPT_SHARE` documents for `CURL_LOCK_DATA_CONNECT`: "It is not supported
to share connections between multiple concurrent threads." This directory
holds a reproducer for what goes wrong when an application does it anyway, as
reported in [#22529](https://github.com/curl/curl/issues/22529) and
[#4915](https://github.com/curl/curl/issues/4915).

It is a stand-alone program and not part of the test suite.

## What it does

`stress.c` starts 6 threads that drive a multi handle with up to 6 transfers
each, and 2 threads that call `curl_easy_perform()` in a loop. All easy
handles use one share with `CURL_LOCK_DATA_CONNECT`, `CURL_LOCK_DATA_DNS` and
`CURL_LOCK_DATA_SSL_SESSION` and mutex callbacks. No easy or multi handle is
used by more than one thread. Transfers are also cancelled, easy handles are
reused and replaced, and some requests use credentials,
`CURLOPT_FORBID_REUSE`, `CURLOPT_FRESH_CONNECT`, `CURLOPT_MAXAGE_CONN` or
`CURLOPT_MAXCONNECTS`. HTTP/1.1 only, so no connection is multiplexed.

`server.py` is the HTTP or HTTPS server on localhost. Besides normal
responses it drops and resets connections, answers too late, closes
connections without telling, and closes idle connections after 0.2 to 1.2
seconds.

## Running it

Linux, with a compiler that supports ThreadSanitizer, cmake, python3 and the
zlib headers:

    ./run.sh [runs] [seconds]

`run.sh` builds libcurl of this source tree as a static library with
`-fsanitize=thread` and debug assertions (`ENABLE_DEBUG`), links `stress.c`
against it, starts the server and runs the test, 3 times for 20 seconds by
default. It then counts the ThreadSanitizer reports by location. A run ends
with exit code 0 (no report), 1 (no transfer succeeded, so nothing was
tested), 66 (ThreadSanitizer reports), 134 (debug assertion) or 139 (crash).

The transfers never use a proxy, also when `http_proxy`, `https_proxy` or
`ALL_PROXY` are set in the environment.

With `SSL_DIR` set to the root of an OpenSSL installation, libcurl is built
with TLS and the test uses HTTPS with a self-signed certificate. OpenSSL is
not instrumented then, so reports from inside OpenSSL can show up that
ThreadSanitizer cannot judge.

The build uses `-O0`. At `-O1` gcc merges the load of `conn->attached_xfers`
with the neighbouring bit field `conn->bits` in `cpool_conn_can_be_closed()`,
and ThreadSanitizer reports this load against writes to `conn->bits` by the
thread that owns the connection. The source only reads the bits of a
connection without a transfer.

## What it covers

Each transfer runs in one thread, and a connection is used by one transfer at
a time. The threads meet in the pool: when a connection is added, looked up,
returned, found dead or evicted. Not covered: multiplexed connections used
from several threads, `curl_easy_upkeep()`, connect-only transfers and
`CURLMOPT_NETWORK_CHANGED`.
