/***************************************************************************
 *                                  _   _ ____  _
 *  Project                     ___| | | |  _ \| |
 *                             / __| | | | |_) | |
 *                            | (__| |_| |  _ <| |___
 *                             \___|\___/|_| \_\_____|
 *
 * Copyright (C) Daniel Stenberg, <daniel@haxx.se>, et al.
 *
 * This software is licensed as described in the file COPYING, which
 * you should have received as part of this distribution. The terms
 * are also available at https://curl.se/docs/copyright.html.
 *
 * You may opt to use, copy, modify, merge, publish, distribute and/or sell
 * copies of the Software, and permit persons to whom the Software is
 * furnished to do so, under the terms of the COPYING file.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 * SPDX-License-Identifier: curl
 *
 ***************************************************************************/
/*
 * Stress test for the connection pool of a share that is used by transfers
 * in several threads. See README.md.
 *
 *   stress <seconds> <port1> <port2> <port3> [multi-threads] [easy-threads]
 *
 * - "multi" threads: each drives its own multi handle with several
 *   transfers.
 * - "easy" threads: each calls curl_easy_perform() in a loop.
 *
 * All easy handles use one share with CURL_LOCK_DATA_CONNECT. No handle is
 * used by more than one thread. To be run with ThreadSanitizer against
 * server.py. With the environment variable STRESS_CERT set, HTTPS is used.
 */
#include <curl/curl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define XFERS_PER_MULTI 6
#define MAX_RESULT 100
#define MAX_THREADS 64

static CURLSH *g_share;
static pthread_mutex_t g_share_mutex[CURL_LOCK_DATA_LAST];
static int g_ports[3];
static const char *g_scheme = "http";
static double g_deadline;
static atomic_long g_results[MAX_RESULT];
static atomic_long g_removed;

static double now(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void lock_cb(CURL *h, curl_lock_data d, curl_lock_access a, void *u)
{
  (void)h;
  (void)a;
  (void)u;
  pthread_mutex_lock(&g_share_mutex[d]);
}

static void unlock_cb(CURL *h, curl_lock_data d, void *u)
{
  (void)h;
  (void)u;
  pthread_mutex_unlock(&g_share_mutex[d]);
}

static size_t write_cb(char *p, size_t s, size_t n, void *u)
{
  (void)p;
  (void)u;
  return s * n;
}

static unsigned int rnd(unsigned int *seed, unsigned int n)
{
  return (unsigned int)rand_r(seed) % n;
}

/* Set up `h` for a random request. */
static void setup(CURL *h, unsigned int *seed)
{
  static const char * const paths[] = {
    "ok", "ok", "ok", "ok", "ok", "ok", "ok", "ok", "ok", "ok", "ok", "ok",
    "big", "big", "close", "close", "silentclose", "silentclose",
    "drop", "reset", "slow"
  };
  char url[128];
  const char *path = paths[rnd(seed, sizeof(paths) / sizeof(paths[0]))];
  const char *host = rnd(seed, 4) ? "127.0.0.1" : "localhost";
  int port = g_ports[rnd(seed, 3)];
  unsigned int r = rnd(seed, 100);

  if(r < 2)
    port = 1; /* connection refused */

  curl_easy_reset(h);
  snprintf(url, sizeof(url), "%s://%s:%d/%s", g_scheme, host, port, path);
  curl_easy_setopt(h, CURLOPT_URL, url);
  /* never use a proxy from the environment (http_proxy, ALL_PROXY, ...):
     the requests have to reach the local test server */
  curl_easy_setopt(h, CURLOPT_PROXY, "");
  curl_easy_setopt(h, CURLOPT_SHARE, g_share);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
  curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 0L);
  curl_easy_setopt(h, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
  curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, strcmp(path, "slow") ? 5000L : 150L);
  r = rnd(seed, 100);
  if(r < 15)
    curl_easy_setopt(h, CURLOPT_USERPWD, "user1:secret1");
  else if(r < 30)
    curl_easy_setopt(h, CURLOPT_USERPWD, "user2:secret2");
  r = rnd(seed, 100);
  if(r < 3)
    curl_easy_setopt(h, CURLOPT_FORBID_REUSE, 1L);
  else if(r < 6)
    curl_easy_setopt(h, CURLOPT_FRESH_CONNECT, 1L);
  else if(r < 12)
    curl_easy_setopt(h, CURLOPT_MAXAGE_CONN, 1L);
  else if(r < 18)
    curl_easy_setopt(h, CURLOPT_MAXCONNECTS, 4L);
}

static void count_result(CURLcode res)
{
  if((int)res < MAX_RESULT)
    atomic_fetch_add(&g_results[res], 1);
}

static void *multi_thread(void *arg)
{
  unsigned int seed = (unsigned int)(size_t)arg * 7919u + 1u;
  CURLM *multi = curl_multi_init();
  CURL *h[XFERS_PER_MULTI];
  int active[XFERS_PER_MULTI];
  int i;

  for(i = 0; i < XFERS_PER_MULTI; i++) {
    h[i] = curl_easy_init();
    active[i] = 0;
  }

  while(now() < g_deadline) {
    int running = 0;
    int left = 0;
    CURLMsg *msg;

    for(i = 0; i < XFERS_PER_MULTI; i++) {
      if(!active[i] && rnd(&seed, 3)) {
        if(!rnd(&seed, 20)) {
          /* a new easy handle from time to time */
          curl_easy_cleanup(h[i]);
          h[i] = curl_easy_init();
        }
        setup(h[i], &seed);
        curl_multi_add_handle(multi, h[i]);
        active[i] = 1;
      }
    }

    curl_multi_perform(multi, &running);
    curl_multi_poll(multi, NULL, 0, 10, NULL);

    msg = curl_multi_info_read(multi, &left);
    while(msg) {
      if(msg->msg == CURLMSG_DONE) {
        count_result(msg->data.result);
        for(i = 0; i < XFERS_PER_MULTI; i++) {
          if(h[i] == msg->easy_handle) {
            curl_multi_remove_handle(multi, h[i]);
            active[i] = 0;
          }
        }
      }
      msg = curl_multi_info_read(multi, &left);
    }

    /* cancel a running transfer from time to time */
    if(!rnd(&seed, 50)) {
      i = (int)rnd(&seed, XFERS_PER_MULTI);
      if(active[i]) {
        curl_multi_remove_handle(multi, h[i]);
        active[i] = 0;
        atomic_fetch_add(&g_removed, 1);
      }
    }
  }

  for(i = 0; i < XFERS_PER_MULTI; i++) {
    if(active[i])
      curl_multi_remove_handle(multi, h[i]);
    curl_easy_cleanup(h[i]);
  }
  curl_multi_cleanup(multi);
  return NULL;
}

static void *easy_thread(void *arg)
{
  unsigned int seed = (unsigned int)(size_t)arg * 104729u + 3u;
  CURL *h = curl_easy_init();

  while(now() < g_deadline) {
    if(!rnd(&seed, 20)) {
      curl_easy_cleanup(h);
      h = curl_easy_init();
    }
    setup(h, &seed);
    count_result(curl_easy_perform(h));
  }
  curl_easy_cleanup(h);
  return NULL;
}

int main(int argc, char **argv)
{
  pthread_t threads[MAX_THREADS];
  int nmulti = argc > 5 ? atoi(argv[5]) : 6;
  int neasy = argc > 6 ? atoi(argv[6]) : 2;
  int n = 0;
  int i;
  long total = 0;

  if(argc < 5 || nmulti < 0 || neasy < 0 || nmulti + neasy > MAX_THREADS) {
    fprintf(stderr, "usage: stress <seconds> <port1> <port2> <port3> "
            "[multi-threads] [easy-threads]\n");
    return 2;
  }
  for(i = 0; i < 3; i++)
    g_ports[i] = atoi(argv[2 + i]);
  if(getenv("STRESS_CERT"))
    g_scheme = "https"; /* server.py uses TLS then */

  curl_global_init(CURL_GLOBAL_ALL);
  for(i = 0; i < CURL_LOCK_DATA_LAST; i++)
    pthread_mutex_init(&g_share_mutex[i], NULL);
  g_share = curl_share_init();
  curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, lock_cb);
  curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, unlock_cb);
  curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
  curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
  curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);

  g_deadline = now() + atof(argv[1]);
  for(i = 0; i < nmulti; i++, n++)
    pthread_create(&threads[n], NULL, multi_thread, (void *)(size_t)(n + 1));
  for(i = 0; i < neasy; i++, n++)
    pthread_create(&threads[n], NULL, easy_thread, (void *)(size_t)(n + 1));
  for(i = 0; i < n; i++)
    pthread_join(threads[i], NULL);

  curl_share_cleanup(g_share);
  curl_global_cleanup();

  printf("%s\nresults:", curl_version());
  for(i = 0; i < MAX_RESULT; i++) {
    long c = atomic_load(&g_results[i]);
    if(c) {
      printf(" %s=%ld;", curl_easy_strerror((CURLcode)i), c);
      total += c;
    }
  }
  printf("\ntotal=%ld cancelled=%ld\n", total, atomic_load(&g_removed));
  if(!atomic_load(&g_results[CURLE_OK])) {
    /* the test did not test anything, e.g. because the server is not up */
    fprintf(stderr, "no transfer succeeded\n");
    return 1;
  }
  return 0;
}
