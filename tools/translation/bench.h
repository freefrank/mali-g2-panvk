/* Shared protocol for the offscreen D3D12 and Vulkan probes. */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#define MAX_INFLIGHT 4

struct config {
#ifdef BENCH_DRAW
   unsigned layers, draws, samples, warmup, width, height, blend, timestamps;
#else
   unsigned groups, dispatches, samples, warmup, independent, wide, record_only, shared, inflight;
#endif
};

#ifndef BENCH_DRAW
struct batch_window {
   unsigned slot, wait_count, wait_first;
};

static struct batch_window
batch_window(const struct config *c, unsigned frame)
{
   const unsigned depth = c->inflight ? c->inflight : 1;
   const unsigned n = frame < c->warmup ? frame + 1 : frame - c->warmup + 1;
   const unsigned slot = (n - 1) % depth;
   if (n == (frame < c->warmup ? c->warmup : c->samples))
      return (struct batch_window){slot, n < depth ? n : depth, 0};
   return (struct batch_window){slot, n >= depth, n % depth};
}
#endif

static void
adapter(const void *data, size_t bytes)
{
   const unsigned char *id = data;
   printf("adapter=");
   for (size_t i = 0; i < bytes; i++)
      printf("%02x", id[i]);
   printf("\n");
}

static uint64_t
now_ns(void)
{
#ifdef _WIN32
   LARGE_INTEGER t;
   static LARGE_INTEGER hz;
   if (!hz.QuadPart)
      QueryPerformanceFrequency(&hz);
   QueryPerformanceCounter(&t);
   return t.QuadPart / hz.QuadPart * 1000000000ull +
          t.QuadPart % hz.QuadPart * 1000000000ull / hz.QuadPart;
#else
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1000000000ull + t.tv_nsec;
#endif
}

struct timing {
   uint64_t record, submit, wait, gpu;
};
static struct timing timings[256];
static uint64_t cpu_start, cpu_end, caller_start, caller_end;
static uint64_t elapsed_ns;

/* Process time includes driver/translation workers in this process. A
 * separate server (Wine or a Vulkan bridge) isn't charged to this clock. */
static uint64_t
cpu_ns(int caller)
{
#ifdef _WIN32
   FILETIME created, exited, kernel, user;
   BOOL ok = caller ? GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)
                    : GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
   if (!ok)
      return UINT64_MAX;
   return ((((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) +
           (((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime)) * 100;
#else
   struct timespec t;
   if (clock_gettime(caller ? CLOCK_THREAD_CPUTIME_ID : CLOCK_PROCESS_CPUTIME_ID, &t))
      return UINT64_MAX;
   return t.tv_sec * 1000000000ull + t.tv_nsec;
#endif
}

static uint64_t
elapsed_cpu_ns(uint64_t start, uint64_t end)
{
   return end != UINT64_MAX && end > start ? end - start : 0;
}

static void
sample(const struct config *c, unsigned frame, uint64_t start,
       uint64_t recorded, uint64_t submitted, uint64_t done, uint64_t gpu_ns)
{
   if (frame == c->warmup)
      elapsed_ns = start;
   if (frame + 1 == c->warmup) {
      cpu_start = cpu_ns(0);
      caller_start = cpu_ns(1);
   }
   if (frame + 1 == c->warmup + c->samples) {
      elapsed_ns = done - elapsed_ns;
      caller_end = cpu_ns(1);
      cpu_end = cpu_ns(0);
   }
   if (frame >= c->warmup)
      timings[frame - c->warmup] =
         (struct timing){recorded - start, submitted - recorded, done - submitted, gpu_ns};
}

#ifndef BENCH_DRAW
static uint32_t
peer_mix(unsigned i)
{
   const unsigned peer = (i & ~63u) + (i + 7u) % 64u;
   const uint32_t s = (peer + 11u) * 2654435769u;
   const uint32_t row[] = {s, s + 17u, s ^ 0xfedcba98u, s + 33u, s * 3u,
                           s - 55u, s ^ 0x76543210u, s - 77u, ~s};
   const unsigned j = i % 4;
   return (row[j] ^ row[j + 4]) + row[j + 2] * 31u + row[j + 5];
}

/* Each step adds i + d and optionally (d + 1) * peer_mix(i). Compose the
 * coefficients once so validation doesn't repeat the entire GPU workload. */
static int
verify(const struct config *c, const uint32_t *values)
{
   const unsigned width = c->groups * 64;
   const unsigned words = width * (c->independent ? c->dispatches : 1);
   uint32_t b = 0, constant = 0, mix = 0;
   for (unsigned f = 0; f < c->warmup + c->samples; f++) {
      for (unsigned d = 0; d < (c->independent ? 1 : c->dispatches); d++) {
         b = b * 1664525u + 1;
         constant = constant * 1664525u + 1013904223u + d;
         mix = mix * 1664525u + d + 1u;
      }
   }
   uint32_t hash = 2166136261u;
   for (unsigned i = 0; i < words; i++) {
      const unsigned step = c->independent ? i / width : 0;
      uint32_t expected = b * (i + step) + constant;
      if (c->shared)
         expected += (mix + b * step) * peer_mix(i);
      if (values[i] != expected) {
         fprintf(stderr, "word %u got %08x expected %08x\n", i, values[i], expected);
         return 1;
      }
      hash = (hash ^ values[i]) * 16777619u;
   }
   printf("verified words=%u hash=%08x\n", words, hash);
   return 0;
}
#endif

static unsigned
arg(const char *str, unsigned max)
{
   char *end;
   unsigned long n = strtoul(str, &end, 10);
   if (!*str || strspn(str, "0123456789") != strlen(str) || *end || !n || n > max) {
      fprintf(stderr, "expected a number from 1 to %u, got %s\n", max, str);
      exit(2);
   }
   return (unsigned)n;
}

#ifndef BENCH_DRAW
int run_bench(const struct config *c);

int
main(int argc, char **argv)
{
   if (argc < 5 ||
       (strcmp(argv[1], "chain") && strcmp(argv[1], "split")
#ifndef BENCH_D3D12
                     && strcmp(argv[1], "chain-uav") && strcmp(argv[1], "split-uav")
#endif
                     )) {
      fprintf(stderr, "usage: %s chain|split"
#ifndef BENCH_D3D12
                      "|chain-uav|split-uav"
#endif
                      " groups dispatches samples [--shared] [--record-only | --inflight=N]\n", argv[0]);
      return 2;
   }
   struct config c = {arg(argv[2], 65535), arg(argv[3], 4096),
                      arg(argv[4], 256), 3, !strncmp(argv[1], "split", 5),
                      strstr(argv[1], "-uav") != NULL, 0, 0, 0};
   for (int i = 5; i < argc; i++) {
      if (!strcmp(argv[i], "--shared") && !c.shared)
         c.shared = 1;
      else if (!strcmp(argv[i], "--record-only") && !c.record_only)
         c.record_only = 1;
      else if (!strncmp(argv[i], "--inflight=", 11) && !c.inflight)
         c.inflight = arg(argv[i] + 11, MAX_INFLIGHT);
      else {
         fprintf(stderr, "unknown or duplicate option: %s\n", argv[i]);
         return 2;
      }
   }
   const char *diag = getenv("DX_BENCH_WAIT_DIAG");
   if (c.inflight && (c.record_only || (diag && !strcmp(diag, "1")))) {
      fprintf(stderr, "--inflight conflicts with --record-only and DX_BENCH_WAIT_DIAG=1\n");
      return 2;
   }
   if (!c.inflight && diag && !strcmp(diag, "2")) {
      fprintf(stderr, "DX_BENCH_WAIT_DIAG=2 requires --inflight=N\n");
      return 2;
   }
   if ((uint64_t)c.groups * c.dispatches > 262144) {
      fprintf(stderr, "groups * dispatches exceeds 262144\n");
      return 2;
   }
#ifdef BENCH_D3D12
   const char *api = "d3d12";
#else
   const char *api = c.wide ? "vulkan-uav" : "vulkan";
#endif
#ifdef _WIN32
   const char *abi = GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")
                        ? "wine" : "windows";
#elif defined(__aarch64__)
   const char *abi = "linux-arm64";
#else
   const char *abi = "linux-host";
#endif
   printf("%s api=%s abi=%s mode=%s groups=%u dispatches=%u samples=%u warmup=%u%s",
          c.record_only ? "record-only" : "bench", api, abi, c.independent ? "split" : "chain",
          c.groups, c.dispatches, c.samples, c.warmup, c.shared ? " shared=1" : "");
   if (c.inflight)
      printf(" inflight=%u", c.inflight);
   putchar('\n');
   int status = run_bench(&c);
   if (status)
      return status;
   if (c.record_only) {
      printf("recorded batches=%u dispatches=%u\n", c.warmup + c.samples,
             (c.warmup + c.samples) * c.dispatches);
      return 0;
   }
   printf("process_ns=%" PRIu64 " caller_ns=%" PRIu64,
          elapsed_cpu_ns(cpu_start, cpu_end), elapsed_cpu_ns(caller_start, caller_end));
   if (c.inflight)
      printf(" elapsed_ns=%" PRIu64, elapsed_ns);
   putchar('\n');
   for (unsigned i = 0; i < c.samples; i++) {
      const struct timing *t = &timings[i];
      printf("ns %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
             i, t->record, t->submit, t->wait, t->gpu);
   }
   return 0;
}
#endif
