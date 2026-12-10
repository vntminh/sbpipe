#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WRITERS 4
#define READERS 4
#define RUN_SECONDS 65
#define MAX_RECORDS (UINT64_C(64) * 1024 * 1024)
#define RECORD_MAGIC UINT32_C(0x53425031)

struct record {
    uint64_t sequence;
    uint32_t writer_id;
    uint32_t magic;
    unsigned char payload[48];
};

_Static_assert(sizeof(struct record) == 64, "record must be exactly 64 bytes");

struct writer_state {
    pthread_mutex_t lock;
    unsigned char *seen;
    uint64_t written;
    uint64_t received;
    uint64_t highest_sequence;
};

struct worker {
    int fd;
    unsigned int id;
    uint64_t read_count;
};

static struct writer_state states[WRITERS];
static pthread_barrier_t start_barrier;
static atomic_bool stop_writing;

static _Noreturn void fail(const char *message)
{
    fprintf(stderr, "FAIL: %s\n", message);
    fflush(stderr);
    _Exit(EXIT_FAILURE);
}

static void check_thread(int result, const char *operation)
{
    if (result) {
        fprintf(stderr, "FAIL: %s: %s\n", operation, strerror(result));
        fflush(stderr);
        _Exit(EXIT_FAILURE);
    }
}

static void start_together(void)
{
    int result = pthread_barrier_wait(&start_barrier);

    if (result != PTHREAD_BARRIER_SERIAL_THREAD)
        check_thread(result, "start barrier");
}

static struct record make_record(unsigned int writer_id, uint64_t sequence)
{
    struct record record = {
        .sequence = sequence,
        .writer_id = writer_id,
        .magic = RECORD_MAGIC,
    };
    uint64_t state = (sequence << 2) | writer_id;
    size_t i;

    state += UINT64_C(0x9e3779b97f4a7c15);
    for (i = 0; i < sizeof(record.payload); i++) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        record.payload[i] = (unsigned char)(state >> 56);
    }
    return record;
}

static void check_record(const struct record *record)
{
    struct writer_state *state;
    struct record expected;
    size_t offset;
    unsigned char mask;

    if (record->magic != RECORD_MAGIC || record->writer_id >= WRITERS ||
        record->sequence >= MAX_RECORDS)
        fail("invalid record header");

    expected = make_record(record->writer_id, record->sequence);
    if (memcmp(record->payload, expected.payload, sizeof(record->payload)))
        fail("record payload does not match its writer and sequence");

    state = &states[record->writer_id];
    offset = (size_t)(record->sequence / 8);
    mask = (unsigned char)(1U << (record->sequence % 8));

    check_thread(pthread_mutex_lock(&state->lock), "lock verification table");
    if (state->seen[offset] & mask) {
        fprintf(stderr, "FAIL: duplicate record, writer=%" PRIu32
                " sequence=%" PRIu64 "\n", record->writer_id, record->sequence);
        fflush(stderr);
        _Exit(EXIT_FAILURE);
    }
    state->seen[offset] |= mask;
    state->received++;
    if (record->sequence > state->highest_sequence)
        state->highest_sequence = record->sequence;
    check_thread(pthread_mutex_unlock(&state->lock), "unlock verification table");
}

static void *write_records(void *argument)
{
    struct worker *worker = argument;
    uint64_t sequence = 0;

    start_together();
    while (!atomic_load_explicit(&stop_writing, memory_order_relaxed)) {
        struct record record;
        ssize_t result;

        if (sequence == MAX_RECORDS)
            fail("writer reached the test record limit");

        record = make_record(worker->id, sequence);
        do {
            result = write(worker->fd, &record, sizeof(record));
        } while (result < 0 && errno == EINTR);

        if (result != (ssize_t)sizeof(record))
            fail("writer did not write exactly one complete record");

        sequence++;
    }

    states[worker->id].written = sequence;
    if (close(worker->fd))
        fail("close writer descriptor");

    return NULL;
}

static void *read_records(void *argument)
{
    struct worker *worker = argument;
    struct record record;
    ssize_t result;

    start_together();
    for (;;) {
        result = read(worker->fd, &record, sizeof(record));
        if (result < 0 && errno == EINTR)
            continue;
        if (result == 0)
            break;
        if (result != (ssize_t)sizeof(record))
            fail("reader did not receive exactly one complete record");

        check_record(&record);
        worker->read_count++;
    }

    if (close(worker->fd))
        fail("close reader descriptor");

    return NULL;
}

static int open_device(const char *device, int flags)
{
    int fd = open(device, flags);

    if (fd < 0) {
        perror(device);
        exit(EXIT_FAILURE);
    }
    return fd;
}

static double run_for_interval(void)
{
    struct timespec start, end, deadline;
    int result;

    if (clock_gettime(CLOCK_MONOTONIC, &start))
        fail("read start time");
    deadline = start;
    deadline.tv_sec += RUN_SECONDS;

    do {
        result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
    } while (result == EINTR);
    check_thread(result, "wait for stress interval");

    atomic_store_explicit(&stop_writing, true, memory_order_relaxed);
    if (clock_gettime(CLOCK_MONOTONIC, &end))
        fail("read stop time");

    return (double)(end.tv_sec - start.tv_sec) +
           (double)(end.tv_nsec - start.tv_nsec) / 1000000000.0;
}

int main(int argc, char **argv)
{
    const char *device = argc == 2 ? argv[1] : "/dev/sbpipe0";
    struct worker writers[WRITERS] = {0}, readers[READERS] = {0};
    pthread_t writer_threads[WRITERS], reader_threads[READERS];
    uint64_t total_written = 0, total_read = 0;
    struct pollfd initial;
    unsigned int i;
    double seconds;

    if (argc > 2)
        fail("usage: test_stress [device]");

    initial.fd = open_device(device, O_RDWR);
    initial.events = POLLIN;
    if (poll(&initial, 1, 0) != 0)
        fail("device must start empty");

    check_thread(pthread_barrier_init(&start_barrier, NULL,
                                     WRITERS + READERS + 1), "init barrier");

    for (i = 0; i < WRITERS; i++) {
        states[i].seen = calloc((size_t)(MAX_RECORDS / 8), 1);
        if (!states[i].seen)
            fail("allocate verification bitmap");
        check_thread(pthread_mutex_init(&states[i].lock, NULL),
                     "init verification mutex");
        writers[i].id = i;
        writers[i].fd = open_device(device, O_WRONLY);
    }

    for (i = 0; i < READERS; i++)
        readers[i].fd = open_device(device, O_RDONLY);
    if (close(initial.fd))
        fail("close setup descriptor");

    for (i = 0; i < WRITERS; i++)
        check_thread(pthread_create(&writer_threads[i], NULL, write_records,
                                    &writers[i]), "create writer");
    for (i = 0; i < READERS; i++)
        check_thread(pthread_create(&reader_threads[i], NULL, read_records,
                                    &readers[i]), "create reader");

    printf("START: %d writers, %d readers, %d seconds, device=%s\n",
           WRITERS, READERS, RUN_SECONDS, device);
    fflush(stdout);
    start_together();
    seconds = run_for_interval();

    for (i = 0; i < WRITERS; i++)
        check_thread(pthread_join(writer_threads[i], NULL), "join writer");
    for (i = 0; i < READERS; i++)
        check_thread(pthread_join(reader_threads[i], NULL), "join reader");

    for (i = 0; i < WRITERS; i++) {
        printf("writer %u: written=%" PRIu64 ", verified=%" PRIu64 "\n", i,
               states[i].written, states[i].received);
        if (!states[i].written || states[i].written != states[i].received ||
            states[i].highest_sequence >= states[i].written) {
            fflush(stdout);
            fail("missing or unexpected sequence in writer stream");
        }
        total_written += states[i].written;
        free(states[i].seen);
        check_thread(pthread_mutex_destroy(&states[i].lock),
                     "destroy verification mutex");
    }

    for (i = 0; i < READERS; i++) {
        printf("reader %u: verified=%" PRIu64 "\n", i, readers[i].read_count);
        if (!readers[i].read_count) {
            fflush(stdout);
            fail("a reader did not receive any records");
        }
        total_read += readers[i].read_count;
    }
    if (total_read != total_written)
        fail("total records read and written differ");
    check_thread(pthread_barrier_destroy(&start_barrier), "destroy barrier");

    printf("PASS: elapsed=%.3f s, written=%" PRIu64 ", read=%" PRIu64
           ", record_size=%zu bytes\n", seconds, total_written, total_read,
           sizeof(struct record));
    return EXIT_SUCCESS;
}
