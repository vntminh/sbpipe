#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define READER_TIMED_OUT 3

static int wait_for_read(pid_t child, int read_fd)
{
    const struct timespec pause = { .tv_nsec = 10 * 1000 * 1000 };
    char path[64];
    int attempt;

    snprintf(path, sizeof(path), "/proc/%ld/syscall", (long)child);
    for (attempt = 0; attempt < 100; attempt++) {
        FILE *entry = fopen(path, "r");
        long number;
        unsigned long first_arg;

        if (!entry)
            return -1;

        int scanned = fscanf(entry, "%ld %lx", &number, &first_arg);

        fclose(entry);
        if (scanned == 2 && number == SYS_read &&
            first_arg == (unsigned long)read_fd)
            return 0;

        nanosleep(&pause, NULL);
    }
    return -1;
}

static int read_message(int fd)
{
    char received[4];
    ssize_t count = read(fd, received, sizeof(received));

    if (count == -1 && errno == ETIMEDOUT) {
        fprintf(stderr,
                "FAIL: read returned ETIMEDOUT while a writer was waiting for the mutex\n");
        return READER_TIMED_OUT;
    }
    if (count != (ssize_t)sizeof(received) ||
        memcmp(received, "PING", sizeof(received)) != 0) {
        fprintf(stderr, "FAIL: reader did not receive PING\n");
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
    const char *device = argc == 2 ? argv[1] : "/dev/sbpipe0";
    int write_fd, read_fd, status;
    pid_t child;

    if (argc > 2) {
        fprintf(stderr, "Usage: %s [device]\n", argv[0]);
        return EXIT_FAILURE;
    }

    write_fd = open(device, O_RDWR);
    if (write_fd < 0) {
        perror("open writer");
        return EXIT_FAILURE;
    }
    read_fd = open(device, O_RDONLY);
    if (read_fd < 0) {
        perror("open reader");
        return EXIT_FAILURE;
    }

    child = fork();
    if (child < 0) {
        perror("fork");
        return EXIT_FAILURE;
    }
    if (child == 0) {
        close(write_fd);
        _exit(read_message(read_fd));
    }

    close(read_fd);
    if (wait_for_read(child, read_fd)) {
        fprintf(stderr, "FAIL: could not observe reader blocked in read\n");
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
        return EXIT_FAILURE;
    }

    ssize_t count = write(write_fd, "PING", 4);

    close(write_fd);
    if (count != 4) {
        fprintf(stderr, "FAIL: writer did not send PING\n");
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
        return EXIT_FAILURE;
    }

    if (waitpid(child, &status, 0) < 0 || !WIFEXITED(status)) {
        fprintf(stderr, "FAIL: reader did not exit normally\n");
        return EXIT_FAILURE;
    }
    if (WEXITSTATUS(status) != EXIT_SUCCESS)
        return WEXITSTATUS(status);

    puts("PASS: writer made progress while reader was waiting");
    return EXIT_SUCCESS;
}
