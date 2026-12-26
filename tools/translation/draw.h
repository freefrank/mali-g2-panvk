/* One cleared RGBA8 target, one or more draws of overlapping triangles. */
#pragma once
#define BENCH_DRAW 1
#include "bench.h"

static int
verify_draw(const struct config *c, const void *data, size_t pitch)
{
   if (pitch < 4 * c->width)
      return 1;
   uint32_t hash = 2166136261u;
   for (unsigned y = 0; y < c->height; y++) {
      const uint8_t *row = (const uint8_t *)data + pitch * y;
      for (unsigned x = 0; x < c->width; x++) {
         const uint8_t expected[] = {x & 255, y & 255, c->layers, 255};
         for (unsigned i = 0; i < 4; i++) {
            uint8_t value = row[4 * x + i];
            if (value != expected[i]) {
               fprintf(stderr, "pixel %u,%u channel %u got %u expected %u\n",
                       x, y, i, value, expected[i]);
               return 1;
            }
            hash = (hash ^ value) * 16777619u;
         }
      }
   }
   printf("verified pixels=%u hash=%08x\n", c->width * c->height, hash);
   return 0;
}

int run_draw(const struct config *c);

int
main(int argc, char **argv)
{
   if ((argc != 7 && (argc != 8 || strcmp(argv[7], "--no-timestamps"))) ||
       (strcmp(argv[1], "over") && strcmp(argv[1], "off"))) {
      fprintf(stderr, "usage: %s over|off width height layers draws samples [--no-timestamps]\n", argv[0]);
      return 2;
   }
   const struct config c = {arg(argv[4], 64), arg(argv[5], 4096), arg(argv[6], 256),
                            3, arg(argv[2], 4096), arg(argv[3], 4096), !strcmp(argv[1], "over"),
                            argc == 7};
   if ((uint64_t)c.width * c.height * c.layers * c.draws > 268435456u) {
      fprintf(stderr, "too many covered pixels per batch\n");
      return 2;
   }
#ifdef BENCH_D3D12
   const char *api = "d3d12";
#else
   const char *api = "vulkan";
#endif
#ifdef _WIN32
   const char *abi = GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")
                        ? "wine" : "windows";
#elif defined(__aarch64__)
   const char *abi = "linux-arm64";
#else
   const char *abi = "linux-host";
#endif
   printf("draw api=%s abi=%s blend=%s size=%ux%u layers=%u draws=%u samples=%u warmup=%u%s\n",
          api, abi, argv[1], c.width, c.height, c.layers, c.draws, c.samples, c.warmup,
          c.timestamps ? "" : " timestamps=0");
   int status = run_draw(&c);
   if (status)
      return status;
   printf("process_ns=%" PRIu64 " caller_ns=%" PRIu64 " elapsed_ns=%" PRIu64 "\n",
          elapsed_cpu_ns(cpu_start, cpu_end), elapsed_cpu_ns(caller_start, caller_end), elapsed_ns);
   for (unsigned i = 0; i < c.samples; i++) {
      const struct timing *t = &timings[i];
      printf("ns %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
             i, t->record, t->submit, t->wait, t->gpu);
   }
   return 0;
}
