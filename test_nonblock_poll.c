#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEVICE "/dev/sbpipe0"
#define CAPACITY_PATH "/sys/module/sbpipe/parameters/capacity"

static void require(int condition, const char *step)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", step);
        exit(EXIT_FAILURE);
    }
}

static void expect_errno(ssize_t result, int expected, const char *step)
{
    int actual = errno;

    if (result != -1 || actual != expected) {
        fprintf(stderr, "FAIL: %s (return=%zd, errno=%d, expected errno=%d)\n",
                step, result, actual, expected);
        exit(EXIT_FAILURE);
    }
}

static void expect_poll(int fd, short expected, const char *state)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
    int result = poll(&pfd, 1, 0);

    if (result != 1 || pfd.revents != expected) {
        fprintf(stderr,
                "FAIL: poll(%s) returned %d, events=0x%x, expected=0x%x\n",
                state, result, (unsigned short)pfd.revents,
                (unsigned short)expected);
        exit(EXIT_FAILURE);
    }
}

int main(void)
{
    char long_write[128];
    char record[64];
    char *prefix, *output;
    size_t capacity, prefix_length, i;
    FILE *parameter;
    int fd;

    parameter = fopen(CAPACITY_PATH, "r");
    if (!parameter) {
        perror(CAPACITY_PATH);
        return EXIT_FAILURE;
    }
    require(fscanf(parameter, "%zu", &capacity) == 1 && capacity >= 64,
            "invalid module capacity");
    require(fclose(parameter) == 0, "close capacity parameter");
    prefix_length = capacity - 10;

    prefix = malloc(prefix_length);
    output = malloc(capacity);
    require(prefix && output, "allocate test buffers");
    memset(prefix, 'A', prefix_length);
    memset(long_write, 'B', sizeof(long_write));
    for (i = 0; i < sizeof(record); i++)
        record[i] = (char)i;

    fd = open(DEVICE, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        perror(DEVICE);
        return EXIT_FAILURE;
    }

    expect_errno(lseek(fd, 0, SEEK_SET), ESPIPE, "stream rejects lseek");
    puts("PASS: lseek returns ESPIPE");

    expect_poll(fd, POLLOUT, "empty");
    expect_errno(read(fd, output, 1), EAGAIN, "empty with an open writer");
    puts("PASS: empty nonblocking read returns EAGAIN");

    require(write(fd, prefix, prefix_length) == (ssize_t)prefix_length,
            "leave exactly 10 bytes free");
    expect_poll(fd, POLLIN | POLLOUT, "10 bytes free");
    expect_errno(write(fd, record, sizeof(record)), EAGAIN,
                 "64-byte write with only 10 bytes free");

    require(write(fd, long_write, sizeof(long_write)) == 10,
            "128-byte write should fill exactly 10 free bytes");
    expect_poll(fd, POLLIN, "full");
    expect_errno(write(fd, record, 1), EAGAIN, "one-byte write when full");

    require(read(fd, output, capacity) == (ssize_t)capacity, "drain full FIFO");
    require(memcmp(output, prefix, prefix_length) == 0, "prefix was changed");
    require(memcmp(output + prefix_length, long_write, 10) == 0,
            "wrong bytes appended after the EAGAIN and partial write");
    puts("PASS: short writes are all-or-nothing and long writes can be partial");

    require(write(fd, prefix, prefix_length) == (ssize_t)prefix_length,
            "advance write position near end of ring");
    require(read(fd, output, prefix_length) == (ssize_t)prefix_length &&
            memcmp(output, prefix, prefix_length) == 0,
            "advance read position to match write position");
    require(write(fd, record, sizeof(record)) == (ssize_t)sizeof(record),
            "write a whole 64-byte record across the end of the ring");
    require(read(fd, output, sizeof(record)) == (ssize_t)sizeof(record) &&
            memcmp(output, record, sizeof(record)) == 0,
            "read the same record back across the end of the ring");
    puts("PASS: 64-byte record survives FIFO wraparound");

    expect_poll(fd, POLLOUT, "drained");
    puts("PASS: poll readiness reflects empty, partial and full FIFO");

    require(close(fd) == 0, "close read/write descriptor");
    fd = open(DEVICE, O_RDONLY | O_NONBLOCK);
    require(fd >= 0, "open read-only descriptor");
    require(read(fd, output, 1) == 0, "drained FIFO without a writer returns EOF");
    require(close(fd) == 0, "close read-only descriptor");
    puts("PASS: nonblocking reader receives EOF after the last writer closes");

    free(output);
    free(prefix);
    return EXIT_SUCCESS;
}
