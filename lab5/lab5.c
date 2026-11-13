/* CSCI 4220 Lab 5 - Multi-threaded Fibonacci server
 *
 * Usage: ./a.out <port>
 *
 * Main thread: accept() only.
 * Child thread (one per TCP connection): reads "n\n" requests, spawns 3
 *   worker (grandchild) threads, joins them, assembles the response.
 * Worker threads: compute their range of Fibonacci numbers (no caching)
 *   and return a heap-allocated result to the child thread.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <signal.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define NUM_WORKERS 3
#define BUFSIZE 1024

typedef unsigned long long u64;

/* ---------- small growable string ---------- */

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} strbuf;

static void sb_init(strbuf *sb) {
  sb->cap = 128;
  sb->len = 0;
  sb->data = malloc(sb->cap);
  if (sb->data == NULL) { perror("malloc"); exit(EXIT_FAILURE); }
  sb->data[0] = '\0';
}

static void sb_append(strbuf *sb, const char *s) {
  size_t n = strlen(s);
  if (sb->len + n + 1 > sb->cap) {
    while (sb->len + n + 1 > sb->cap) sb->cap *= 2;
    sb->data = realloc(sb->data, sb->cap);
    if (sb->data == NULL) { perror("realloc"); exit(EXIT_FAILURE); }
  }
  memcpy(sb->data + sb->len, s, n + 1);
  sb->len += n;
}

/* ---------- worker threads ---------- */

typedef struct {
  int id;          /* thread number, starting at 1 */
  long start;      /* 1-based index of first Fibonacci number */
  long end;        /* 1-based index of last Fibonacci number (inclusive) */
} work_args;

typedef struct {
  char *line;      /* formatted "T# [a-b]: ... => sum\n" (NULL if no work) */
  u64 sum;
} work_result;

/* nth Fibonacci number, F(1) = F(2) = 1, computed from scratch (no cache) */
static u64 fib(long n) {
  u64 a = 1, b = 1;
  for (long i = 3; i <= n; i++) {
    u64 t = a + b;
    a = b;
    b = t;
  }
  return n <= 2 ? 1 : b;
}

static void *worker(void *arg) {
  work_args *wa = (work_args *)arg;
  work_result *res = malloc(sizeof(work_result));
  if (res == NULL) { perror("malloc"); exit(EXIT_FAILURE); }
  res->sum = 0;
  res->line = NULL;

  if (wa->start <= wa->end) {
    strbuf sb;
    char tmp[64];
    sb_init(&sb);
    snprintf(tmp, sizeof(tmp), "T%d [%ld-%ld]:", wa->id, wa->start, wa->end);
    sb_append(&sb, tmp);
    for (long i = wa->start; i <= wa->end; i++) {
      u64 f = fib(i);
      res->sum += f;
      snprintf(tmp, sizeof(tmp), " %llu", f);
      sb_append(&sb, tmp);
    }
    snprintf(tmp, sizeof(tmp), " => %llu\n", res->sum);
    sb_append(&sb, tmp);
    res->line = sb.data;
  }

  free(wa);
  pthread_exit(res);
  return NULL;
}

/* ---------- connection (child) threads ---------- */

static int send_all(int fd, const char *buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t rc = send(fd, buf + sent, len - sent, 0);
    if (rc < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    sent += (size_t)rc;
  }
  return 0;
}

/* parse a positive integer from a line; returns -1 if invalid */
static long parse_n(const char *line) {
  while (isspace((unsigned char)*line)) line++;
  if (*line == '\0') return -1;
  char *endp;
  errno = 0;
  long n = strtol(line, &endp, 10);
  while (isspace((unsigned char)*endp)) endp++;
  if (errno != 0 || *endp != '\0' || n <= 0) return -1;
  return n;
}

static int handle_request(int fd, long n) {
  pthread_t tids[NUM_WORKERS];
  long chunk = (n + NUM_WORKERS - 1) / NUM_WORKERS; /* ceil(n / 3) */

  for (int i = 0; i < NUM_WORKERS; i++) {
    work_args *wa = malloc(sizeof(work_args));
    if (wa == NULL) { perror("malloc"); exit(EXIT_FAILURE); }
    wa->id = i + 1;
    wa->start = i * chunk + 1;
    wa->end = (i + 1) * chunk;
    if (wa->end > n) wa->end = n;
    int rc = pthread_create(&tids[i], NULL, worker, wa);
    if (rc != 0) {
      fprintf(stderr, "pthread_create: %s\n", strerror(rc));
      exit(EXIT_FAILURE);
    }
  }

  strbuf resp;
  sb_init(&resp);
  u64 total = 0;

  for (int i = 0; i < NUM_WORKERS; i++) {
    void *ret;
    int rc = pthread_join(tids[i], &ret);
    if (rc != 0) {
      fprintf(stderr, "pthread_join: %s\n", strerror(rc));
      exit(EXIT_FAILURE);
    }
    work_result *res = (work_result *)ret;
    if (res->line != NULL) {
      sb_append(&resp, res->line);
      free(res->line);
    }
    total += res->sum; /* final sum computed by parent after join */
    free(res);
  }

  char tmp[64];
  snprintf(tmp, sizeof(tmp), "SUM: %llu\n\n", total);
  sb_append(&resp, tmp);

  int rc = send_all(fd, resp.data, resp.len);
  free(resp.data);
  return rc;
}

static void *client_thread(void *arg) {
  int fd = *(int *)arg;
  free(arg);

  pthread_t self = pthread_self();
  printf("CHILD %lu: Handling new connection\n", (unsigned long)self);

  char buf[BUFSIZE];
  size_t used = 0;

  for (;;) {
    ssize_t n = recv(fd, buf + used, sizeof(buf) - 1 - used, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      perror("recv");
      break;
    }
    if (n == 0) break; /* client closed */
    used += (size_t)n;
    buf[used] = '\0';

    /* process every complete line */
    char *start = buf;
    char *nl;
    while ((nl = strchr(start, '\n')) != NULL) {
      *nl = '\0';
      long val = parse_n(start);
      if (val > 0) {
        printf("CHILD %lu: Rcvd request for n=%ld\n", (unsigned long)self, val);
        if (handle_request(fd, val) < 0) goto done;
      } else if (*start != '\0' && *start != '\r') {
        printf("CHILD %lu: Ignoring invalid request\n", (unsigned long)self);
      }
      start = nl + 1;
    }

    /* shift leftover partial line to front */
    size_t rem = used - (size_t)(start - buf);
    memmove(buf, start, rem);
    used = rem;
    if (used == sizeof(buf) - 1) used = 0; /* overlong line: discard */
  }

done:
  printf("CHILD %lu: Client disconnected\n", (unsigned long)self);
  close(fd);
  return NULL;
}

/* ---------- main thread: accept() only ---------- */

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);

  if (argc != 2) {
    fprintf(stderr, "ERROR: Invalid argument(s)\nUSAGE: %s <port>\n", argv[0]);
    return EXIT_FAILURE;
  }

  int port = atoi(argv[1]);
  if (port <= 0 || port > 65535) {
    fprintf(stderr, "ERROR: Invalid port\n");
    return EXIT_FAILURE;
  }

  signal(SIGPIPE, SIG_IGN);

  int listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) { perror("socket"); return EXIT_FAILURE; }

  int opt = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons((unsigned short)port);

  if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    perror("bind");
    return EXIT_FAILURE;
  }
  if (listen(listener, 32) < 0) {
    perror("listen");
    return EXIT_FAILURE;
  }

  printf("MAIN: Listening on port %d\n", port);

  for (;;) {
    struct sockaddr_in client;
    socklen_t clen = sizeof(client);
    int fd = accept(listener, (struct sockaddr *)&client, &clen);
    if (fd < 0) {
      if (errno == EINTR) continue;
      perror("accept");
      continue;
    }

    printf("MAIN: Accepted connection from %s:%d\n",
           inet_ntoa(client.sin_addr), ntohs(client.sin_port));

    int *fdp = malloc(sizeof(int));
    if (fdp == NULL) { perror("malloc"); close(fd); continue; }
    *fdp = fd;

    pthread_t tid;
    int rc = pthread_create(&tid, NULL, client_thread, fdp);
    if (rc != 0) {
      fprintf(stderr, "pthread_create: %s\n", strerror(rc));
      free(fdp);
      close(fd);
      continue;
    }
    pthread_detach(tid);
  }

  close(listener);
  return EXIT_SUCCESS;
}
