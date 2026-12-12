#include "panvk_g2_trace.h"

#include "util/u_debug.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static pthread_once_t trace_once = PTHREAD_ONCE_INIT;
static int trace_fd = -1;
static int trace_file_fd = -1;
static atomic_size_t trace_file_bytes;
static long long trace_start_s;
static long long trace_after_s;
bool panvk_g2_diagnostics;

DEBUG_GET_ONCE_NUM_OPTION(g2_fsreq, "PANVK_G2_FSREQ", 0)

unsigned
panvk_g2_fsreq(void)
{
   return debug_get_option_g2_fsreq();
}
unsigned long panvk_g2_rec_stats[PANVK_G2_REC_COUNT];

static void
init_trace(void)
{
   if (!panvk_g2_diagnostics || !debug_get_bool_option("PANVK_G2_TRACE", true))
      return;

   trace_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
   const char *path = debug_get_option(
      "PANVK_G2_TRACE_FILE",
      "/storage/emulated/0/Download/panvk-g2-driver-events.log");
   if (path[0])
      trace_file_fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
   if (trace_file_fd >= 0) {
      struct stat statbuf;
      if (fstat(trace_file_fd, &statbuf) || !S_ISREG(statbuf.st_mode) ||
          statbuf.st_size >= 8388608) {
         close(trace_file_fd);
         trace_file_fd = -1;
      } else {
         atomic_store_explicit(&trace_file_bytes, statbuf.st_size,
                               memory_order_relaxed);
      }
   }

   /* Per-event lines only after this many seconds, so a capped log holds the
    * scene being measured rather than loading. Statistics lines always go. */
   struct timespec start;
   clock_gettime(CLOCK_MONOTONIC, &start);
   trace_start_s = start.tv_sec;
   trace_after_s = debug_get_num_option("PANVK_G2_TRACE_AFTER_S", 0);
}

void
panvk_g2_trace(const char *format, ...)
{
   if (!panvk_g2_diagnostics)
      return;
   int saved_errno = errno;
   pthread_once(&trace_once, init_trace);
   if (trace_fd < 0 && trace_file_fd < 0)
      goto out;

   struct timespec now;
   clock_gettime(CLOCK_MONOTONIC, &now);
   if (trace_after_s && now.tv_sec - trace_start_s < trace_after_s &&
       strncmp(format, "submitstat", 10) && strncmp(format, "recstat", 7) &&
       strncmp(format, "irdstat", 7) && strncmp(format, "bdapush", 7) &&
       strncmp(format, "bufwstat", 8) && strncmp(format, "ubopush", 7) &&
       strncmp(format, "dvsstat", 7) && strncmp(format, "acqstat", 7) &&
       strncmp(format, "sbwstat", 7) && strncmp(format, "earlyzs", 7) &&
       strncmp(format, "shader ready", 12))
      goto out;
   char message[1024];
   int prefix = snprintf(message, sizeof(message),
                         "PANVK_G2_V1 pid=%ld tid=%ld t=%lld.%06ld ",
                         (long)getpid(), syscall(SYS_gettid),
                         (long long)now.tv_sec, now.tv_nsec / 1000);
   if (prefix < 0 || (size_t)prefix >= sizeof(message))
      goto out;
   va_list args;
   va_start(args, format);
   vsnprintf(message + prefix, sizeof(message) - prefix, format, args);
   va_end(args);

   const struct sockaddr_in destination = {
      .sin_family = AF_INET,
      .sin_port = htons(28643),
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
   };
   size_t length = strlen(message);
   if (trace_fd >= 0)
      sendto(trace_fd, message, length, MSG_DONTWAIT,
             (const struct sockaddr *)&destination, sizeof(destination));
   /* Periodic statistics lines are few and must survive a log already full of per-pass lines. */
   const bool is_stat = strncmp(format, "submitstat", 10) == 0 ||
                        strncmp(format, "recstat", 7) == 0 ||
                        strncmp(format, "irdstat", 7) == 0 ||
                        strncmp(format, "bufwstat", 8) == 0 ||
                        strncmp(format, "dvsstat", 7) == 0 ||
                        strncmp(format, "acqstat", 7) == 0;
   if (trace_file_fd >= 0 &&
       (atomic_fetch_add_explicit(&trace_file_bytes, length + 1,
                                  memory_order_relaxed) < 8388608 || is_stat)) {
      const struct iovec lines[] = {
         {.iov_base = message, .iov_len = length},
         {.iov_base = "\n", .iov_len = 1},
      };
      writev(trace_file_fd, lines, 2);
   }
out:
   errno = saved_errno;
}

static pthread_mutex_t draw_key_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
   unsigned long long key;
   unsigned long n;
} draw_keys[48];
static unsigned long draw_key_other;

void
panvk_g2_draw_key(unsigned long long key)
{
   pthread_mutex_lock(&draw_key_lock);
   unsigned i;
   for (i = 0; i < 48 && draw_keys[i].n; i++) {
      if (draw_keys[i].key == key)
         break;
   }
   if (i == 48) {
      draw_key_other++;
   } else {
      draw_keys[i].key = key;
      draw_keys[i].n++;
   }
   pthread_mutex_unlock(&draw_key_lock);
}

void
panvk_g2_draw_key_dump(void)
{
   pthread_mutex_lock(&draw_key_lock);
   for (unsigned i = 0; i < 48 && draw_keys[i].n; i++)
      panvk_g2_trace("dvsstat k=%016llx n=%lu", draw_keys[i].key, draw_keys[i].n);
   if (draw_key_other)
      panvk_g2_trace("dvsstat other n=%lu", draw_key_other);
   memset(draw_keys, 0, sizeof(draw_keys));
   draw_key_other = 0;
   pthread_mutex_unlock(&draw_key_lock);
}

void
panfrost_valhall_compile_error(const char *reason, const char *instruction)
{
   panvk_g2_trace("compiler error reason=%s instruction=%s", reason, instruction);
}

__attribute__((destructor)) static void
finish_trace(void)
{
   if (trace_fd >= 0)
      close(trace_fd);
   if (trace_file_fd >= 0)
      close(trace_file_fd);
}
