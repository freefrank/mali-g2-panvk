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
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static pthread_once_t trace_once = PTHREAD_ONCE_INIT;
static int trace_fd = -1;
static int trace_file_fd = -1;
static size_t trace_file_limit = 8388608;
/* Written by the lines of single events, and by everything else that is not a statistic: shaders
 * compiled while a game loads must not use up what there is for the events. */
static atomic_size_t trace_file_bytes[2];
static long long trace_start_s;
static long long trace_after_s;
bool panvk_g2_diagnostics;
int32_t panvk_g2_profile_pid;
const volatile int32_t *panvk_g2_live_map;

void
panvk_g2_live_init(void)
{
   const char *path = debug_get_option("PANVK_G2_LIVE", NULL);
   int32_t unset[PANVK_G2_LIVE_COUNT];

   if (panvk_g2_diagnostics && debug_get_bool_option("PANVK_G2_TRACE_WINDOW", false))
      panvk_g2_profile_pid = getpid();
   if (!path || !path[0] || panvk_g2_live_map)
      return;
   const int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
   if (fd < 0)
      return;
   struct stat st;
   memset(unset, 0xff, sizeof(unset));
   if (!fstat(fd, &st) && S_ISREG(st.st_mode) &&
       (st.st_size >= (off_t)sizeof(unset) || pwrite(fd, unset, sizeof(unset), 0) == sizeof(unset))) {
      void *map = mmap(NULL, sizeof(unset), PROT_READ, MAP_SHARED, fd, 0);
      if (map != MAP_FAILED)
         panvk_g2_live_map = map;
   }
   close(fd);
}

DEBUG_GET_ONCE_NUM_OPTION(g2_rec_opt, "PANVK_G2_REC_OPT",
                          PANVK_G2_REC_OPT_CS_FLUSH | PANVK_G2_REC_OPT_VIEW_MEMO)

unsigned
panvk_g2_rec_opt(void)
{
   return panvk_g2_live(PANVK_G2_LIVE_REC_OPT, debug_get_option_g2_rec_opt());
}

DEBUG_GET_ONCE_NUM_OPTION(g2_fsreq, "PANVK_G2_FSREQ", 0)

unsigned panvk_g2_ubo_buffers[2];
unsigned panvk_g2_present_count;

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

   const char *path = debug_get_option(
      "PANVK_G2_TRACE_FILE",
      "/storage/emulated/0/Download/panvk-g2-driver-events.log");
   if (panvk_g2_profile_pid)
      trace_file_limit = 67108864;
   if (path[0])
      trace_file_fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
   if (trace_file_fd >= 0) {
      struct stat statbuf;
      if (fstat(trace_file_fd, &statbuf) || !S_ISREG(statbuf.st_mode) ||
          statbuf.st_size >= trace_file_limit) {
         close(trace_file_fd);
         trace_file_fd = -1;
      } else {
         atomic_store_explicit(&trace_file_bytes[0], statbuf.st_size, memory_order_relaxed);
         atomic_store_explicit(&trace_file_bytes[1], statbuf.st_size, memory_order_relaxed);
      }
   }
   /* A system call for every line: only without a file. */
   if (trace_file_fd < 0)
      trace_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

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
   /* The drain interval can last longer than the recording. Only its GPU
    * headers belong in the trace, not another window of unprofiled events. */
   if (!panvk_g2_diagnostics ||
       (!panvk_g2_recording() &&
        !(panvk_g2_dumping() && !strncmp(format, "pprof", 5))))
      return;
   int saved_errno = errno;
   pthread_once(&trace_once, init_trace);
   if (trace_fd < 0 && trace_file_fd < 0)
      goto out;

   struct timespec now;
   clock_gettime(CLOCK_MONOTONIC, &now);
   static const char *const not_events[] = {
      "submitstat", "recstat", "irdstat", "bdapush", "bufwstat", "ubopush", "dvsstat", "acqstat",
      "sbwstat", "earlyzs", "latstat", "gapstat", "pprof", "shader ready", "image ",
   };
   bool event = true;
   for (unsigned i = 0; i < ARRAY_SIZE(not_events) && event; i++)
      event = strncmp(format, not_events[i], strlen(not_events[i])) != 0;
   if (event && trace_after_s && now.tv_sec - trace_start_s < trace_after_s)
      goto out;
   /* Periodic statistics lines are few and must survive a log already full of per-pass lines; so
    * must the sampled trackhit / trackfsw lines and the image lines (at most 20000 per process). */
   const bool is_stat = strncmp(format, "submitstat", 10) == 0 ||
                        strncmp(format, "recstat", 7) == 0 ||
                        strncmp(format, "irdstat", 7) == 0 ||
                        strncmp(format, "bufwstat", 8) == 0 ||
                        strncmp(format, "dvsstat", 7) == 0 ||
                        strncmp(format, "acqstat", 7) == 0 ||
                        strncmp(format, "gapstat", 7) == 0 ||
                        strncmp(format, "track", 5) == 0 ||
                        strncmp(format, "pprof ", 6) == 0 ||
                        strncmp(format, "image ", 6) == 0;
   /* Writing thousands of lines a frame costs most of the frame rate: stop with the file full. */
   if (trace_fd < 0 && !is_stat &&
       atomic_load_explicit(&trace_file_bytes[event], memory_order_relaxed) >= trace_file_limit)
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
   if (trace_file_fd >= 0 &&
       (is_stat || atomic_fetch_add_explicit(&trace_file_bytes[event], length + 1,
                                             memory_order_relaxed) < trace_file_limit)) {
      const struct iovec lines[] = {
         {.iov_base = message, .iov_len = length},
         {.iov_base = "\n", .iov_len = 1},
      };
      writev(trace_file_fd, lines, 2);
   }
out:
   errno = saved_errno;
}

void
panvk_g2_trace_block(const char *text, unsigned long length)
{
   pthread_once(&trace_once, init_trace);
   if (trace_file_fd >= 0 && length && panvk_g2_dumping())
      (void)!write(trace_file_fd, text, length);
}

#define CPU_MARKS 8192
bool panvk_g2_cpu_marks;
static struct {
   unsigned long long t0, t1;
   unsigned tid, arg;
   char kind;
} cpu_marks[CPU_MARKS];
static atomic_uint cpu_mark_next;

void
panvk_g2_cpu_mark(char kind, unsigned long long t0, unsigned long long t1, unsigned arg)
{
   if (!panvk_g2_cpu_marks || !panvk_g2_recording())
      return;
   const unsigned i = atomic_fetch_add_explicit(&cpu_mark_next, 1, memory_order_relaxed);
   __typeof__(cpu_marks[0]) *m = &cpu_marks[i % CPU_MARKS];
   m->t0 = t0;
   m->t1 = t1;
   m->tid = syscall(SYS_gettid);
   m->arg = arg;
   m->kind = kind;
}

/* Called by one thread at a time. A mark being written meanwhile may come out torn: measuring
 * only, and the script drops what makes no sense. */
void
panvk_g2_cpu_mark_dump(void)
{
   static unsigned from;
   const unsigned end = atomic_load_explicit(&cpu_mark_next, memory_order_relaxed);
   if (end - from > CPU_MARKS)
      from = end - CPU_MARKS;
   char text[8192];
   int length = 0;
   for (; from != end; from++) {
      const __typeof__(cpu_marks[0]) m = cpu_marks[from % CPU_MARKS];
      length += snprintf(text + length, sizeof(text) - length, " pprof cpu %c %u %llu %llu %u\n",
                         m.kind ? m.kind : '?', m.tid, m.t0, m.t1, m.arg);
      if (length > (int)sizeof(text) - 128) {
         panvk_g2_trace_block(text, length);
         length = 0;
      }
   }
   panvk_g2_trace_block(text, length);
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
