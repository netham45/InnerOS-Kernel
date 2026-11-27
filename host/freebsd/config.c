#define LKL_CONFIG_IMPLEMENTATION
#include "lkl_config.h"
#ifdef getenv
#undef getenv
#endif

#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CONFIG_FILE_CAPACITY (64U * 1024U)
#define CONFIG_ENTRY_CAPACITY 128U
#define CONFIG_PATH_CAPACITY 4096U

struct config_entry {
    const char *key;
    const char *value;
};

static pthread_mutex_t config_lock = PTHREAD_MUTEX_INITIALIZER;
static char config_file[CONFIG_FILE_CAPACITY + 1U];
static char config_name[CONFIG_PATH_CAPACITY];
static struct config_entry config_entries[CONFIG_ENTRY_CAPACITY];
static size_t config_entry_count;
static int config_result;
static bool config_loaded;
static bool config_uses_file;

static bool
valid_key(const char *key)
{
    if (key == NULL || key[0] == '\0')
        return false;
    for (const unsigned char *cursor = (const unsigned char *)key;
        *cursor != '\0'; cursor++) {
        if ((*cursor < 'A' || *cursor > 'Z') &&
            (*cursor < '0' || *cursor > '9') && *cursor != '_')
            return false;
    }
    return true;
}

static char *
trim_left(char *text)
{
    while (*text == ' ' || *text == '\t' || *text == '\r')
        text++;
    return text;
}

static void
trim_right(char *text)
{
    size_t length = strlen(text);
    while (length != 0 && (text[length - 1] == ' ' ||
        text[length - 1] == '\t' || text[length - 1] == '\r'))
        text[--length] = '\0';
}

static int
parse_config(size_t length)
{
    char *line = config_file;
    char *end = config_file + length;

    config_entry_count = 0;
    while (line < end) {
        char *newline = memchr(line, '\n', (size_t)(end - line));
        if (newline == NULL)
            newline = end;
        if (newline < end)
            *newline = '\0';
        char *content = trim_left(line);
        trim_right(content);
        if (*content != '\0' && *content != '#') {
            char *equals = strchr(content, '=');
            if (equals == NULL)
                return EINVAL;
            *equals = '\0';
            trim_right(content);
            char *value = trim_left(equals + 1);
            trim_right(value);
            if (!valid_key(content) || config_entry_count ==
                CONFIG_ENTRY_CAPACITY)
                return EINVAL;
            for (size_t index = 0; index < config_entry_count; index++) {
                if (strcmp(config_entries[index].key, content) == 0)
                    return EEXIST;
            }
            config_entries[config_entry_count++] =
                (struct config_entry) { .key = content, .value = value };
        }
        line = newline + (newline < end ? 1 : 0);
    }
    return 0;
}

static int
read_config(const char *path)
{
    struct stat status;
    size_t used = 0;
    int descriptor;

    if (path == NULL || path[0] == '\0' || strlen(path) >= sizeof(config_name))
        return EINVAL;
    descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return errno;
    if (fstat(descriptor, &status) != 0) {
        int error = errno;
        close(descriptor);
        return error;
    }
    if (!S_ISREG(status.st_mode) || status.st_size < 0 ||
        (uintmax_t)status.st_size > CONFIG_FILE_CAPACITY) {
        close(descriptor);
        return EFBIG;
    }
    while (used < CONFIG_FILE_CAPACITY) {
        ssize_t amount = read(descriptor, config_file + used,
            CONFIG_FILE_CAPACITY - used);
        if (amount < 0 && errno == EINTR)
            continue;
        if (amount < 0) {
            int error = errno;
            close(descriptor);
            return error;
        }
        if (amount == 0)
            break;
        used += (size_t)amount;
    }
    if (used == CONFIG_FILE_CAPACITY) {
        char extra;
        ssize_t amount;
        do {
            amount = read(descriptor, &extra, 1);
        } while (amount < 0 && errno == EINTR);
        if (amount != 0) {
            int error = amount < 0 ? errno : EFBIG;
            close(descriptor);
            return error;
        }
    }
    if (close(descriptor) != 0)
        return errno;
    config_file[used] = '\0';
    int result = parse_config(used);
    if (result == 0) {
        memcpy(config_name, path, strlen(path) + 1);
        config_uses_file = true;
    }
    return result;
}

int
lkl_config_load(const char *path)
{
    int result;

    pthread_mutex_lock(&config_lock);
    if (config_loaded) {
        result = path != NULL && config_uses_file &&
            strcmp(path, config_name) == 0 ? config_result : EALREADY;
        pthread_mutex_unlock(&config_lock);
        return result;
    }
#ifndef __PROSPERO__
    if (path == NULL || path[0] == '\0')
        path = getenv("LKL_CONFIG_FILE");
    if (path == NULL || path[0] == '\0') {
        config_loaded = true;
        config_result = 0;
        pthread_mutex_unlock(&config_lock);
        return 0;
    }
#else
    if (path == NULL || path[0] == '\0')
        path = "/data/lkl-supervisor.conf";
#endif
    config_result = read_config(path);
    config_loaded = true;
    result = config_result;
    pthread_mutex_unlock(&config_lock);
    return result;
}

int
lkl_config_load_argv(int argc, char *const argv[], int *consumed)
{
    const char *path = NULL;
    int count = 0;

    if (argc < 0 || (argc != 0 && argv == NULL))
        return EINVAL;
    if (argc >= 2 && strcmp(argv[0], "--config") == 0) {
        path = argv[1];
        count = 2;
    } else if (argc >= 1 && strncmp(argv[0], "--config=", 9) == 0) {
        path = argv[0] + 9;
        count = 1;
    }
    if (consumed != NULL)
        *consumed = count;
    return lkl_config_load(path);
}

const char *
lkl_config_get(const char *key)
{
    const char *value = NULL;

    if (!valid_key(key))
        return NULL;
    (void)lkl_config_load(NULL);
    pthread_mutex_lock(&config_lock);
    if (config_result == 0 && config_uses_file) {
        for (size_t index = 0; index < config_entry_count; index++) {
            if (strcmp(config_entries[index].key, key) == 0) {
                value = config_entries[index].value;
                break;
            }
        }
    }
    pthread_mutex_unlock(&config_lock);
#ifndef __PROSPERO__
    if (value == NULL && !config_uses_file)
        value = getenv(key);
#endif
    return value;
}

int
lkl_config_status(void)
{
    (void)lkl_config_load(NULL);
    pthread_mutex_lock(&config_lock);
    int result = config_result;
    pthread_mutex_unlock(&config_lock);
    return result;
}

const char *
lkl_config_path(void)
{
    (void)lkl_config_load(NULL);
    return config_uses_file ? config_name : NULL;
}

#if !PS5_PERF_LEAN
#include "lkl_hot_trace.h"

int lkl_hot_trace_state;

int
lkl_hot_trace_resolve(void)
{
    const char *value = lkl_config_get("LKL_TRACE_HOT");
    int state = value != NULL && strcmp(value, "1") == 0 ? 1 : -1;

    __atomic_store_n(&lkl_hot_trace_state, state, __ATOMIC_RELAXED);
    return (state);
}
#endif
