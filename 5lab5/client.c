#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#define SERVER_PORT 8123
#define SERVER_IP "127.0.0.1"
#define MAX_BUFFER 2048

int main(int argc, char *argv[]) {
    long number;
    if (argc > 1) {
        char *endptr;
        number = strtol(argv[1], &endptr, 10);
        if (*endptr != '\0') {
            fprintf(stderr, "Invalid number: %s\n", argv[1]);
            return 1;
        }
    } else {
        printf("Enter a number: ");
        if (scanf("%ld", &number) != 1) {
            fprintf(stderr, "Invalid input\n");
            return 1;
        }
    }

    int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sock_fd < 0) {
        perror("Socket creation failed");
        return 1;
    }

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(SERVER_PORT)
    };
    
    if (inet_pton(AF_INET, SERVER_IP, &server_addr.sin_addr) <= 0) {
        perror("Invalid address / Address not supported");
        close(sock_fd);
        return 1;
    }

    printf("Connecting to server at %s:%d...\n", SERVER_IP, SERVER_PORT);
    if (connect(sock_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        perror("Connection failed");
        close(sock_fd);
        return 1;
    }
    printf("Connected successfully!\n");

    char buffer[MAX_BUFFER];
    int len = snprintf(buffer, sizeof(buffer), "%ld\n", number);
    int sent = 0;
    while (sent < len) {
        ssize_t n = write(sock_fd, buffer + sent, len - sent);
        if (n < 0) {
            perror("Send failed");
            close(sock_fd);
            return 1;
        }
        sent += n;
    }
    printf("Sent: %ld\n", number);

    ssize_t n;
    while ((n = read(sock_fd, buffer, sizeof(buffer) - 1)) > 0) {
        buffer[n] = '\0';
        printf("%s", buffer);
    }
    if (n < 0) {
        perror("Receive failed");
        close(sock_fd);
        return 1;
    }

    close(sock_fd);
    return 0;
}
