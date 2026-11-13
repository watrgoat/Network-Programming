#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLOCK_SIZE 512
#define PACKET_SIZE 516
#define MAX_SESSIONS 1024

#define OP_RRQ 1
#define OP_WRQ 2
#define OP_DATA 3
#define OP_ACK 4
#define OP_ERROR 5

typedef struct {
    pid_t pid;
    int op;
    int pipefd;
    char filename[PACKET_SIZE];
} Session;

const char *error_msgs[] = {
    "Not defined",
    "File not found",
    "Access violation",
    "Disk full or allocation exceeded",
    "Illegal TFTP operation",
    "Unknown transfer ID",
    "File already exists",
    "No such user"
};

Session sessions[MAX_SESSIONS];
int timeout_secs;
int retry_limit;

void die(const char *s)
{
    perror(s);
    exit(EXIT_FAILURE);
}

int parse_arg(const char *s, int lo, int hi)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || *s == '\0' || *end != '\0' || v < lo || v > hi)
        return -1;
    return (int)v;
}

void put16(unsigned char *buf, uint16_t v)
{
    buf[0] = v >> 8;
    buf[1] = v & 0xff;
}

uint16_t get16(const unsigned char *buf)
{
    return (buf[0] << 8) | buf[1];
}

void send_packet(int sock, struct sockaddr_in *to, unsigned char *buf, size_t len)
{
    if (sendto(sock, buf, len, 0, (struct sockaddr *)to, sizeof(*to)) < 0)
        die("ERROR: sendto() failed");
}

void send_error(int sock, struct sockaddr_in *to, int code, const char *msg)
{
    unsigned char buf[PACKET_SIZE];
    size_t len = strlen(msg);

    put16(buf, OP_ERROR);
    put16(buf + 2, code);
    memcpy(buf + 4, msg, len + 1);
    send_packet(sock, to, buf, len + 5);
}

// waits up to the timeout for a packet from our client, anything from another tid gets an error back
ssize_t wait_packet(int sock, struct sockaddr_in *client, unsigned char *buf)
{
    struct sockaddr_in from;
    socklen_t fromlen;
    struct timeval tv;
    fd_set fds;
    ssize_t n;
    int rc;

    while (1) {
        FD_ZERO(&fds);
        FD_SET(sock, &fds);
        tv.tv_sec = timeout_secs;
        tv.tv_usec = 0;

        rc = select(sock + 1, &fds, NULL, NULL, &tv);
        if (rc < 0) {
            if (errno == EINTR) continue;
            die("ERROR: select() failed");
        }
        if (rc == 0)
            return -1;

        fromlen = sizeof(from);
        n = recvfrom(sock, buf, PACKET_SIZE, 0, (struct sockaddr *)&from, &fromlen);
        if (n < 0)
            die("ERROR: recvfrom() failed");

        if (from.sin_addr.s_addr != client->sin_addr.s_addr || from.sin_port != client->sin_port) {
            send_error(sock, &from, 5, error_msgs[5]);
            continue;
        }
        if (n >= 4)
            return n;
    }
}

long handle_wrq(int sock, struct sockaddr_in *client, int fd, const char *name)
{
    unsigned char buf[PACKET_SIZE], ack[4];
    uint16_t block = 0;
    long total = 0;
    int tries = 0, len;
    ssize_t n;

    put16(ack, OP_ACK);
    put16(ack + 2, block);
    send_packet(sock, client, ack, 4);

    while (1) {
        n = wait_packet(sock, client, buf);
        if (n < 0) {
            if (++tries > retry_limit) {
                printf("TFTP (%s): retry limit reached; terminating...\n", name);
                return -1;
            }
            printf("TFTP (%s): timed out; resent ACK (block %u)\n", name, block);
            send_packet(sock, client, ack, 4);
            continue;
        }

        if (get16(buf) == OP_ERROR) {
            printf("TFTP (%s): rcvd ERROR; terminating...\n", name);
            return -1;
        }
        if (get16(buf) != OP_DATA) {
            send_error(sock, client, 4, error_msgs[4]);
            printf("TFTP (%s): rcvd invalid packet; sent ERROR; terminating...\n", name);
            return -1;
        }

        // our last ack was probably lost, so just send it again
        if (get16(buf + 2) == block) {
            send_packet(sock, client, ack, 4);
            continue;
        }
        if (get16(buf + 2) != (uint16_t)(block + 1))
            continue;

        block++;
        tries = 0;
        len = n - 4;
        if (write(fd, buf + 4, len) != len) {
            send_error(sock, client, 3, error_msgs[3]);
            perror("ERROR: write() failed");
            return -1;
        }
        total += len;

        put16(ack + 2, block);
        send_packet(sock, client, ack, 4);

        if (len < BLOCK_SIZE) {
            printf("TFTP (%s): rcvd %d bytes DATA (block %u); sent ACK; terminating...\n", name, len, block);
            return total;
        }
        printf("TFTP (%s): rcvd %d bytes DATA (block %u); sent ACK\n", name, len, block);
    }
}

long handle_rrq(int sock, struct sockaddr_in *client, int fd, const char *name)
{
    unsigned char buf[PACKET_SIZE], data[PACKET_SIZE];
    uint16_t block = 0;
    long total = 0;
    int tries, len;
    ssize_t n;

    put16(data, OP_DATA);

    do {
        len = read(fd, data + 4, BLOCK_SIZE);
        if (len < 0) {
            send_error(sock, client, 0, "Could not read file");
            perror("ERROR: read() failed");
            return -1;
        }

        block++;
        put16(data + 2, block);
        send_packet(sock, client, data, len + 4);
        printf("TFTP (%s): sent %d bytes DATA (block %u)\n", name, len, block);

        tries = 0;
        while (1) {
            n = wait_packet(sock, client, buf);
            if (n < 0) {
                if (++tries > retry_limit) {
                    printf("TFTP (%s): retry limit reached; terminating...\n", name);
                    return -1;
                }
                printf("TFTP (%s): timed out; resent %d bytes DATA (block %u)\n", name, len, block);
                send_packet(sock, client, data, len + 4);
                continue;
            }
            if (get16(buf) == OP_ERROR) {
                printf("TFTP (%s): rcvd ERROR; terminating...\n", name);
                return -1;
            }
            // duplicate acks are ignored on purpose (sorcerer's apprentice bug)
            if (get16(buf) == OP_ACK && get16(buf + 2) == block)
                break;
        }

        total += len;
        if (len < BLOCK_SIZE)
            printf("TFTP (%s): rcvd ACK; terminating...\n", name);
        else
            printf("TFTP (%s): rcvd ACK\n", name);
    } while (len == BLOCK_SIZE);

    return total;
}

void run_session(int op, const char *name, int fd, struct sockaddr_in *client, int out)
{
    struct sockaddr_in addr;
    long total;
    int sock;

    // binding to port 0 lets the kernel hand out an ephemeral port as our tid
    if ((sock = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
        die("ERROR: socket() failed");
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(0);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
        die("ERROR: bind() failed");

    if (op == OP_WRQ)
        total = handle_wrq(sock, client, fd, name);
    else
        total = handle_rrq(sock, client, fd, name);

    close(fd);
    close(sock);

    if (total < 0) {
        if (op == OP_WRQ)
            unlink(name);
        exit(EXIT_FAILURE);
    }
    if (write(out, &total, sizeof(total)) != sizeof(total))
        die("ERROR: write() failed");
    close(out);
    exit(EXIT_SUCCESS);
}

void handle_request(int sock, unsigned char *buf, ssize_t n, struct sockaddr_in *client)
{
    char *name, *mode, *end = (char *)buf + n;
    const char *type;
    int op, fd, code, slot, pfd[2];
    pid_t pid;

    op = n >= 2 ? get16(buf) : 0;
    name = (char *)buf + 2;
    mode = (op == OP_RRQ || op == OP_WRQ) ? memchr(name, '\0', end - name) : NULL;

    if (!mode || mode == name || !memchr(mode + 1, '\0', end - mode - 1)) {
        send_error(sock, client, 4, error_msgs[4]);
        printf("TFTP: rcvd invalid request; sent ERROR (%s)\n", error_msgs[4]);
        return;
    }
    mode++;
    type = op == OP_RRQ ? "RRQ" : "WRQ";

    if (strcasecmp(mode, "octet") != 0) {
        send_error(sock, client, 0, "Only octet mode is supported");
        printf("TFTP: rcvd %s \"%s\"; sent ERROR (unsupported mode \"%s\")\n", type, name, mode);
        return;
    }
    if (strchr(name, '/')) {
        send_error(sock, client, 2, error_msgs[2]);
        printf("TFTP: rcvd %s \"%s\"; sent ERROR (%s)\n", type, name, error_msgs[2]);
        return;
    }

    for (slot = 0; slot < MAX_SESSIONS && sessions[slot].pid != 0; slot++);
    if (slot == MAX_SESSIONS) {
        send_error(sock, client, 0, "Server busy");
        printf("TFTP: rcvd %s \"%s\"; sent ERROR (server busy)\n", type, name);
        return;
    }

    if (op == OP_RRQ)
        fd = open(name, O_RDONLY);
    else
        fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0644);

    if (fd < 0) {
        if (errno == ENOENT) code = 1;
        else if (errno == EACCES) code = 2;
        else if (errno == EEXIST) code = 6;
        else code = 0;
        send_error(sock, client, code, error_msgs[code]);
        printf("TFTP: rcvd %s \"%s\"; sent ERROR (%s)\n", type, name, error_msgs[code]);
        return;
    }

    if (pipe(pfd) < 0)
        die("ERROR: pipe() failed");

    // print before forking so this line always shows up ahead of the child's output
    if (op == OP_WRQ)
        printf("TFTP: rcvd WRQ \"%s\"; sent ACK\n", name);
    else
        printf("TFTP: rcvd RRQ \"%s\"\n", name);

    if ((pid = fork()) < 0)
        die("ERROR: fork() failed");

    if (pid == 0) {
        close(sock);
        close(pfd[0]);
        run_session(op, name, fd, client, pfd[1]);
    }

    close(fd);
    close(pfd[1]);
    sessions[slot].pid = pid;
    sessions[slot].op = op;
    sessions[slot].pipefd = pfd[0];
    strcpy(sessions[slot].filename, name);
}

void reap_children(void)
{
    Session *s;
    pid_t pid;
    long total;
    int status, i;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (i = 0; i < MAX_SESSIONS && sessions[i].pid != pid; i++);
        if (i == MAX_SESSIONS)
            continue;
        s = &sessions[i];

        if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS &&
            read(s->pipefd, &total, sizeof(total)) == sizeof(total)) {
            printf("TFTP: completed %s for \"%s\" (%s %ld bytes)\n",
                   s->op == OP_RRQ ? "RRQ" : "WRQ", s->filename,
                   s->op == OP_RRQ ? "sent" : "rcvd", total);
        } else {
            printf("TFTP: aborted %s for \"%s\"\n", s->op == OP_RRQ ? "RRQ" : "WRQ", s->filename);
        }

        close(s->pipefd);
        s->pid = 0;
    }
}

int main(int argc, char **argv)
{
    struct sockaddr_in addr, client;
    socklen_t clientlen;
    unsigned char buf[PACKET_SIZE + 1];
    struct timeval tv;
    fd_set fds;
    ssize_t n;
    int sock, port, rc;

    if (argc != 4) {
        fprintf(stderr, "ERROR: usage: %s <port> <timeout> <retry-limit>\n", argv[0]);
        return EXIT_FAILURE;
    }

    port = parse_arg(argv[1], 1024, 49151);
    timeout_secs = parse_arg(argv[2], 1, 3600);
    retry_limit = parse_arg(argv[3], 0, 1000);

    if (port < 0) {
        fprintf(stderr, "ERROR: port must be in the registered range (1024-49151)\n");
        return EXIT_FAILURE;
    }
    if (timeout_secs < 0) {
        fprintf(stderr, "ERROR: timeout must be a positive number of seconds\n");
        return EXIT_FAILURE;
    }
    if (retry_limit < 0) {
        fprintf(stderr, "ERROR: retry limit must be a non-negative integer\n");
        return EXIT_FAILURE;
    }

    setvbuf(stdout, NULL, _IONBF, 0);

    if ((sock = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
        die("ERROR: socket() failed");

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
        die("ERROR: bind() failed");

    printf("TFTP: server running \"octet\" mode with %d-second timeout and retry limit of %d\n",
           timeout_secs, retry_limit);

    while (1) {
        FD_ZERO(&fds);
        FD_SET(sock, &fds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        rc = select(sock + 1, &fds, NULL, NULL, &tv);
        if (rc < 0 && errno != EINTR)
            die("ERROR: select() failed");

        reap_children();
        if (rc <= 0)
            continue;

        clientlen = sizeof(client);
        n = recvfrom(sock, buf, PACKET_SIZE, 0, (struct sockaddr *)&client, &clientlen);
        if (n < 0)
            die("ERROR: recvfrom() failed");

        handle_request(sock, buf, n, &client);
    }

    return EXIT_SUCCESS;
}
