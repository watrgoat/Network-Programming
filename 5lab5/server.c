#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <signal.h>

#define MAX_BUF 16384
#define NUM_WORKERS 3

typedef struct {
    long start;
    long end;
    unsigned long long *res_arr;
} WorkerArgs;

void *worker(void *arg) {
    WorkerArgs *data = (WorkerArgs *)arg;

    unsigned long long a = 0, b = 1, c;
    for (long i = 0; i <= data->end; i++) {
        if (i >= data->start) {
            data->res_arr[i - data->start] = a;
        }
        c = a + b;
        a = b;
        b = c;
    }

    return NULL;
}

void *child(void *arg) {
    int fd = *(int *)arg;
    free(arg);

    char buf[256];
    ssize_t n;

    // handle requests until the client disconnects
    while ((n = read(fd, buf, sizeof buf - 1)) > 0) {
        buf[n] = '\0';

        char *endptr;
        long work = strtol(buf, &endptr, 10);
        if (endptr == buf || work < 1) break;

        long chunk = (work + NUM_WORKERS - 1) / NUM_WORKERS; // ceil div

        pthread_t threads[NUM_WORKERS];
        WorkerArgs args[NUM_WORKERS];

        for (int i = 0; i < NUM_WORKERS; i++) {
            // start and end are inclusive
            args[i].start = (i * chunk) + 1;
            args[i].end = (i == NUM_WORKERS - 1) ? work : (i + 1) * chunk;
            args[i].res_arr = malloc((args[i].end - args[i].start + 1) * sizeof(unsigned long long));

            if (!args[i].res_arr || pthread_create(&threads[i], NULL, worker, &args[i]) != 0) {
                free(args[i].res_arr);
                break;
            }
        }

        char response[MAX_BUF];
        int offset = 0;
        unsigned long long total = 0;

        for (int i = 0; i < NUM_WORKERS; i++) {
            pthread_join(threads[i], NULL);
            unsigned long long sum = 0;
            offset += snprintf(response + offset, sizeof(response) - offset, "T%d [%ld-%ld]: ", i + 1, args[i].start, args[i].end);
            for (long j = 0; j < args[i].end - args[i].start + 1; j++) {
                offset += snprintf(response + offset, sizeof(response) - offset, "%llu ", args[i].res_arr[j]);
                sum += args[i].res_arr[j];
            }
            offset += snprintf(response + offset, sizeof(response) - offset, "=> %llu\n", sum);
            total += sum;
            free(args[i].res_arr);
        }
        offset += snprintf(response + offset, sizeof(response) - offset, "SUM: %llu\n\n", total);

        // send response to client
        if (send(fd, response, offset, 0) < 0) break;
    }

    close(fd);
    return NULL;
}

int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "USAGE: %s <port>\n", argv[0]);
        return 1;
    }
    int port = atoi(argv[1]);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "ERROR: invalid port\n");
        return 1;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }

    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 1; }
    if (listen(s, 16) < 0) { perror("listen"); return 1; }

    while (1) {
        int *fd = malloc(sizeof *fd);
        if (!fd) continue;
        *fd = accept(s, NULL, NULL);
        if (*fd < 0) { perror("accept"); free(fd); continue; }

        pthread_t tid;
        if (pthread_create(&tid, NULL, child, fd) != 0) {
            perror("pthread_create");
            close(*fd);
            free(fd);
            continue;
        }
        pthread_detach(tid);
    }
}
