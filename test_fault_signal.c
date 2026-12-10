#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define DEVICE "/dev/sbpipe0"
#define CAPACITY_PATH "/sys/module/sbpipe/parameters/capacity"
#define RECORD_SIZE 64

static volatile sig_atomic_t saw_alarm;

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

static void expect_error(ssize_t result, int expected, const char *message)
{
    int actual = errno;

    if (result != -1 || actual != expected) {
        fprintf(stderr, "FAIL: %s (return=%zd errno=%d, expected %d)\n",
                message, result, actual, expected);
        exit(EXIT_FAILURE);
    }
}

static int open_device(int flags)
{
    int fd = open(DEVICE, flags);

    if (fd < 0) {
        perror(DEVICE);
        exit(EXIT_FAILURE);
    }
    return fd;
}

static size_t read_capacity(void)
{
    size_t capacity;
    FILE *param = fopen(CAPACITY_PATH, "r");

    if (!param) {
        perror(CAPACITY_PATH);
        exit(EXIT_FAILURE);
    }
    require(fscanf(param, "%zu", &capacity) == 1 && capacity >= RECORD_SIZE,
            "invalid capacity");
    require(fclose(param) == 0, "close capacity parameter");
    return capacity;
}

static void test_faults(void)
{
    long page_length = sysconf(_SC_PAGESIZE);
    unsigned char *pages, *crossing;
    unsigned char actual[RECORD_SIZE], expected[RECORD_SIZE];
    size_t page_size, i;
    int fd;

    require(page_length >= RECORD_SIZE, "unexpected page size");
    page_size = (size_t)page_length;
    pages = mmap(NULL, page_size * 2, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(pages != MAP_FAILED, "map two pages");
    require(mprotect(pages + page_size, page_size, PROT_NONE) == 0,
            "protect second page");

    /* The first half can be copied, while the second half must fault. */
    crossing = pages + page_size - RECORD_SIZE / 2;
    memset(crossing, 0xA5, RECORD_SIZE / 2);
    for (i = 0; i < sizeof(expected); i++)
        expected[i] = (unsigned char)i;

    fd = open_device(O_RDWR | O_NONBLOCK);
    expect_error(read(fd, actual, 1), EAGAIN, "FIFO must start empty");

    require(write(fd, expected, sizeof(expected)) == (ssize_t)sizeof(expected),
            "seed FIFO for faulting read");
    expect_error(read(fd, crossing, sizeof(expected)), EFAULT,
                 "read into partially inaccessible memory");
    require(read(fd, actual, sizeof(actual)) == (ssize_t)sizeof(actual) &&
            memcmp(actual, expected, sizeof(expected)) == 0,
            "faulting read must leave the whole record available");
    puts("PASS: read returns EFAULT and preserves FIFO data");

    require(write(fd, expected, 8) == 8, "seed FIFO for faulting write");
    expect_error(write(fd, crossing, sizeof(expected)), EFAULT,
                 "write from partially inaccessible memory");
    require(read(fd, actual, sizeof(actual)) == 8 &&
            memcmp(actual, expected, 8) == 0,
            "faulting write must leave the original eight bytes unchanged");
    expect_error(read(fd, actual, 1), EAGAIN, "faulting write appended data");
    puts("PASS: write returns EFAULT and appends no bytes");

    require(close(fd) == 0, "close nonblocking descriptor");
    require(munmap(pages, page_size * 2) == 0, "unmap test pages");
}

static void catch_alarm(int sig)
{
    (void)sig;
    saw_alarm = 1;
}

static void test_signals(size_t capacity)
{
    struct sigaction action = { .sa_handler = catch_alarm };
    unsigned char *expected = malloc(capacity);
    unsigned char *actual = malloc(capacity);
    unsigned char byte = 0xFF;
    ssize_t result;
    int fd;

    require(expected && actual, "allocate full-FIFO verification buffers");
    memset(expected, 0x5A, capacity);
    require(sigemptyset(&action.sa_mask) == 0, "clear signal mask");
    require(sigaction(SIGALRM, &action, NULL) == 0,
            "install handler without SA_RESTART");

    fd = open_device(O_RDWR);
    saw_alarm = 0;
    alarm(1);
    result = read(fd, &byte, 1);
    expect_error(result, EINTR, "signal interrupts read on empty FIFO");
    alarm(0);
    require(saw_alarm, "read returned before signal handler ran");
    puts("PASS: signal interrupts blocking read with EINTR");

    require(write(fd, expected, capacity) == (ssize_t)capacity,
            "fill FIFO before blocking write");
    saw_alarm = 0;
    alarm(1);
    result = write(fd, &byte, 1);
    expect_error(result, EINTR, "signal interrupts write on full FIFO");
    alarm(0);
    require(saw_alarm, "write returned before signal handler ran");
    require(read(fd, actual, capacity) == (ssize_t)capacity &&
            memcmp(actual, expected, capacity) == 0,
            "interrupted write must leave FIFO data unchanged");
    puts("PASS: signal interrupts blocking write with EINTR and preserves FIFO");

    require(close(fd) == 0, "close blocking descriptor");
    free(actual);
    free(expected);
}

int main(void)
{
    size_t capacity = read_capacity();

    test_faults();
    test_signals(capacity);
    return EXIT_SUCCESS;
}
