#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../ps5/probes/ps5log.h"
/* Include the implementation to discover its ephemeral test listener, without
 * adding a production-only listener inspection API. */
#include "../ps5/probes/ps5log.c"

#define RECORD_COUNT (RING_LINES * 8)
#define MESSAGE_BYTES 800

static pthread_mutex_t producer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t producer_changed = PTHREAD_COND_INITIALIZER;
static unsigned produced;
static int producer_finished;

static int
connect_collector(void)
{
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    int client = socket(AF_INET, SOCK_STREAM, 0);

    assert(client >= 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(client, (struct sockaddr *)&address, length) == 0);
    return (client);
}

static int
accepted_descriptor(void)
{
    struct timespec delay = { .tv_nsec = 1000000 };

    for (;;) {
        for (size_t index = 0; index < MAX_CLIENTS; ++index) {
            int descriptor = atomic_load_explicit(&emergency_fds[index],
                memory_order_acquire) - 1;
            if (descriptor >= 0)
                return (descriptor);
        }
        nanosleep(&delay, NULL);
    }
}

static unsigned
authentication(unsigned sequence)
{
    return (sequence * UINT32_C(2654435761) ^ UINT32_C(0x5a17c3e9));
}

static void
make_message(char message[MESSAGE_BYTES + 1], unsigned sequence)
{
    int used = snprintf(message, MESSAGE_BYTES + 1,
        "ORDER %04u AUTH=%08x ", sequence, authentication(sequence));

    assert(used > 0 && used < MESSAGE_BYTES);
    for (size_t index = (size_t)used; index < MESSAGE_BYTES; ++index)
        message[index] = (char)('a' + (sequence + index) % 26);
    message[MESSAGE_BYTES] = '\0';
}

static void *
produce_records(void *unused)
{
    (void)unused;
    for (unsigned sequence = 0; sequence < RECORD_COUNT; ++sequence) {
        char message[MESSAGE_BYTES + 1];

        make_message(message, sequence);
        ps5log("%s", message);
        pthread_mutex_lock(&producer_lock);
        produced++;
        pthread_cond_broadcast(&producer_changed);
        pthread_mutex_unlock(&producer_lock);
    }
    pthread_mutex_lock(&producer_lock);
    producer_finished = 1;
    pthread_cond_broadcast(&producer_changed);
    pthread_mutex_unlock(&producer_lock);
    return (NULL);
}

static void
check_record(char *line, unsigned sequence)
{
    char expected[MESSAGE_BYTES + 1];
    char *message = strstr(line, ": ORDER ");
    size_t length = strlen(line);

    assert(message != NULL);
    message += 2;
    assert(length > 0 && line[length - 1] == '\n');
    line[length - 1] = '\0';
    make_message(expected, sequence);
    assert(strcmp(message, expected) == 0);
}

static void
stress_backpressure(void)
{
    pthread_t producer;
    struct timespec deadline;
    int receive_capacity = 4096;

    alarm(15);
    assert(ps5log_init("ps5log-test", 0) == 0);
    ps5log_enable_backpressure();
    assert(pthread_create(&producer, NULL, produce_records, NULL) == 0);

    pthread_mutex_lock(&producer_lock);
    while (produced < RING_LINES)
        assert(pthread_cond_wait(&producer_changed, &producer_lock) == 0);
    assert(produced == RING_LINES);
    assert(!producer_finished);
    pthread_mutex_unlock(&producer_lock);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0);
    assert(setsockopt(client, SOL_SOCKET, SO_RCVBUF, &receive_capacity,
        sizeof(receive_capacity)) == 0);
    struct sockaddr_in address;
    socklen_t address_length = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address,
        &address_length) == 0);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(client, (struct sockaddr *)&address, address_length) == 0);

    int server = accepted_descriptor();
    int send_capacity = 4096;
    assert(setsockopt(server, SOL_SOCKET, SO_SNDBUF, &send_capacity,
        sizeof(send_capacity)) == 0);
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_nsec += 100000000;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&producer_lock);
    while (!producer_finished) {
        int result = pthread_cond_timedwait(&producer_changed, &producer_lock,
            &deadline);
        if (result == ETIMEDOUT)
            break;
        assert(result == 0);
    }
    assert(!producer_finished);
    pthread_mutex_unlock(&producer_lock);

    FILE *stream = fdopen(client, "r");
    char *line = NULL;
    size_t capacity = 0;
    assert(stream != NULL);
    for (unsigned sequence = 0; sequence < RECORD_COUNT; ++sequence) {
        assert(getline(&line, &capacity, stream) > 0);
        check_record(line, sequence);
    }
    free(line);
    assert(pthread_join(producer, NULL) == 0);
    fclose(stream);
    alarm(0);
}

static void
normal_semantics(void)
{
    alarm(2);
    assert(ps5log_init("ps5log-test", 0) == 0);
    int client = connect_collector();
    (void)accepted_descriptor();
    ps5log("normal-semantics");
    char received[1024] = {0};
    size_t used = 0;
    do {
        assert(used < sizeof(received) - 1);
        ssize_t count = recv(client, received + used,
            sizeof(received) - 1 - used, 0);
        assert(count > 0);
        used += (size_t)count;
    } while (strchr(received, '\n') == NULL);
    assert(strstr(received, "normal-semantics") != NULL);
    close(client);
    alarm(0);
}

static void
census_record_delivery(void)
{
    char record[2048], received[sizeof(record)];
    size_t used = 0;

    alarm(2);
    assert(ps5log_init("ps5log-test", 0) == 0);
    int client = connect_collector();
    (void)accepted_descriptor();
    memset(record, 'a', sizeof(record));
    record[0] = '{';
    record[sizeof(record) - 2] = '}';
    record[sizeof(record) - 1] = '\n';
    assert(ps5log_census_write(record, sizeof(record), 100) == 0);
    while (used < sizeof(received)) {
        ssize_t count = recv(client, received + used,
            sizeof(received) - used, 0);

        assert(count > 0);
        used += (size_t)count;
    }
    assert(memcmp(record, received, sizeof(record)) == 0);
    close(client);
    alarm(0);
}

static void
census_record_timeout(void)
{
    char fill[4096];
    int capacity = 4096;
    struct timespec begin, end;

    alarm(2);
    memset(fill, 'x', sizeof(fill));
    assert(ps5log_init("ps5log-test", 0) == 0);
    int client = connect_collector();
    int server = accepted_descriptor();
    assert(setsockopt(client, SOL_SOCKET, SO_RCVBUF, &capacity,
        sizeof(capacity)) == 0);
    assert(setsockopt(server, SOL_SOCKET, SO_SNDBUF, &capacity,
        sizeof(capacity)) == 0);
    for (;;) {
        ssize_t sent = send(server, fill, sizeof(fill), MSG_DONTWAIT);
        if (sent > 0)
            continue;
        if (sent < 0 && errno == EINTR)
            continue;
        assert(sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        break;
    }
    assert(clock_gettime(CLOCK_MONOTONIC, &begin) == 0);
    assert(ps5log_census_write(fill, sizeof(fill), 10) == -1);
    assert(errno == ETIMEDOUT);
    assert(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    assert((end.tv_sec - begin.tv_sec) * 1000 +
        (end.tv_nsec - begin.tv_nsec) / 1000000 < 500);
    close(client);
    alarm(0);
}

static void
emergency_stalled_reader(void)
{
    char fill[4096];
    int capacity = 4096;

    alarm(2);
    memset(fill, 'x', sizeof(fill));
    assert(ps5log_init("ps5log-test", 0) == 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0);
    assert(setsockopt(client, SOL_SOCKET, SO_RCVBUF, &capacity,
        sizeof(capacity)) == 0);
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(client, (struct sockaddr *)&address, length) == 0);
    int server = accepted_descriptor();
    assert(setsockopt(server, SOL_SOCKET, SO_SNDBUF, &capacity,
        sizeof(capacity)) == 0);
    for (;;) {
        ssize_t sent = send(server, fill, sizeof(fill), MSG_DONTWAIT);
        if (sent > 0)
            continue;
        if (sent < 0 && errno == EINTR)
            continue;
        assert(sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        break;
    }
    ps5log_emergency_write("EXIT 124 backpressure\n", 22);
    close(client);
    alarm(0);
}

static void
run_child(void (*check)(void), const char *name)
{
    pid_t child = fork();
    int status;

    assert(child >= 0);
    if (child == 0) {
        check();
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stdout, "PS5LOG_BACKPRESSURE_FAIL check=%s status=%d\n",
            name, status);
        fflush(stdout);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

int
main(void)
{
    run_child(normal_semantics, "normal");
    run_child(stress_backpressure, "ordered-stress");
    run_child(emergency_stalled_reader, "emergency");
    run_child(census_record_delivery, "census-full-record");
    run_child(census_record_timeout, "census-bounded-wait");
    printf("PS5LOG_BACKPRESSURE_OK records=%u ring=%u normal=1 emergency=1\n",
        (unsigned)RECORD_COUNT, (unsigned)RING_LINES);
    return (0);
}
