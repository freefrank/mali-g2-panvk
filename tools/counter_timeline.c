/* GPU counters sampled every few hundred microseconds, to see which part of a frame they belong to.
 * usage: counter_timeline <period us, 100 and up> <milliseconds> > out.bin
 * SIGINT or SIGTERM ends capture early and exports completed samples.
 * out.bin: records of 2 + 4 * 128 little-endian u64: start and end (CLOCK_MONOTONIC_RAW, ns), then the counters of
 * the front end, tiler, L2 (summed over the slices) and shader core (summed over the cores) blocks.
 * Read it with tools/analysis/cnttl.py. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct version { uint16_t major, minor; };
struct setflags { uint32_t flags; };
struct item { uint16_t type, version; uint32_t pad; union { struct { uint8_t mode, pad[7]; uint64_t period_ns; } mode;
   struct { uint8_t block, set, pad[6]; uint64_t mask[2]; } enable; uint64_t raw[3]; } u; };
struct setup_in { uint32_t count, size; uint64_t ptr; };
union setup { struct setup_in in; struct { uint32_t meta_size, mmap_size; } out; };
struct cmd { uint16_t cmd, pad[3]; uint64_t user[2]; };
struct access { uint64_t seq, offset; };
struct sample_meta { uint64_t start, end, seq, user; uint32_t flags, pad; };
struct block_meta { uint8_t type, idx, set, pad; uint32_t state, offset, pad2; };

#define DIE(...) do { fprintf(stderr, __VA_ARGS__); fprintf(stderr, ": %s\n", strerror(errno)); return 1; } while (0)

static volatile sig_atomic_t stop_requested;

static void request_stop(int sig)
{
   (void)sig;
   stop_requested = 1;
}

int main(int argc, char **argv)
{
   struct sigaction action = {.sa_handler = request_stop, .sa_flags = SA_RESTART};
   sigemptyset(&action.sa_mask);
   if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) DIE("sigaction");
   uint64_t period = (argc > 1 ? strtoull(argv[1], 0, 0) : 200) * 1000, ms = argc > 2 ? strtoull(argv[2], 0, 0) : 500;
   int fd = open("/dev/mali0", O_RDWR | O_CLOEXEC);
   if (fd < 0) DIE("mali0");
   struct version v = {1, 0};
   if (ioctl(fd, _IOWR(0x80, 52, struct version), &v)) DIE("version");
   struct setflags sf = {0};
   if (ioctl(fd, _IOW(0x80, 1, struct setflags), &sf)) DIE("set_flags");

   struct item req[6] = {0};
   req[0].type = 0x1000; req[0].u.mode.mode = 1; req[0].u.mode.period_ns = period;
   for (int b = 0; b < 4; b++) {
      req[1 + b].type = 0x1001;
      req[1 + b].u.enable.block = b;
      req[1 + b].u.enable.mask[0] = req[1 + b].u.enable.mask[1] = ~0ull;
   }
   union setup s = {.in = {6, sizeof(struct item), (uintptr_t)req}};
   int r = ioctl(fd, _IOWR(0x80, 57, union setup), &s);
   if (r < 0) DIE("setup");
   uint8_t *map = mmap(0, s.out.mmap_size, PROT_READ, MAP_SHARED, r, 0);
   if (map == MAP_FAILED) DIE("mmap");
   uint32_t msize = s.out.meta_size;
   struct cmd c = {.cmd = 1};
   if (ioctl(r, _IOW(0xBF, 0, struct cmd), &c)) DIE("start");

   size_t rec = 2 + 4 * 128, cap = ms * 1000000 / period + 16, n = 0;
   uint64_t *out = calloc(cap * rec, 8), t0 = 0, lost = 0, last = 0;
   while (n < cap && !stop_requested) {
      struct pollfd p = {.fd = r, .events = POLLIN};
      int ready = poll(&p, 1, 1000);
      if (ready < 0 && errno == EINTR) continue;
      if (ready <= 0) DIE("poll after %zu samples", n);
      struct access a;
      if (ioctl(r, _IOR(0xBF, 1, struct access), &a)) {
         if (errno == EAGAIN || errno == EINTR) continue;
         DIE("get");
      }
      uint64_t *o = out + n * rec;
      memset(o, 0, rec * 8);
      for (uint8_t *m = map + a.offset; *(uint16_t *)m; m += msize) {
         uint16_t type = *(uint16_t *)m & 0xfff;
         if (type == 0) {
            struct sample_meta *sm = (void *)(m + 8);
            o[0] = sm->start; o[1] = sm->end;
            if (n && sm->seq != last + 1) lost += sm->seq - last - 1;
            last = sm->seq;
         } else if (type == 2) {
            struct block_meta *b = (void *)(m + 8);
            if (b->type > 3) continue;
            const uint64_t *val = (void *)(map + b->offset);
            for (int i = 0; i < 128; i++) o[2 + b->type * 128 + i] += val[i];
         }
      }
      while (ioctl(r, _IOW(0xBF, 0x10, struct access), &a))
         if (errno != EINTR) DIE("put");
      if (!t0) t0 = o[0];
      n++;
      if (o[1] - t0 > ms * 1000000) break;
   }
   c.cmd = 2;
   ioctl(r, _IOW(0xBF, 0, struct cmd), &c);
   if (fwrite(out, rec * 8, n, stdout) != n || fflush(stdout)) DIE("write");
   fprintf(stderr, "%zu samples, %llu lost, metadata item %u bytes\n", n, (unsigned long long)lost, msize);
   return n ? 0 : 1;
}
