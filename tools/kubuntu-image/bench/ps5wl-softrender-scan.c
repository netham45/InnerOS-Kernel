#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool pid_name(const char *name)
{
    if (!isdigit((unsigned char)*name))
        return false;
    for (; *name; name++) {
        if (!isdigit((unsigned char)*name))
            return false;
    }
    return true;
}

static void read_comm(const char *path, char name[17])
{
    FILE *file = fopen(path, "r");
    if (!file) {
        strcpy(name, "unknown");
        return;
    }
    if (!fgets(name, 17, file))
        strcpy(name, "unknown");
    fclose(file);
    name[strcspn(name, "\n")] = '\0';
    for (char *cursor = name; *cursor; cursor++) {
        if (!isalnum((unsigned char)*cursor) && *cursor != '_' &&
            *cursor != '-' && *cursor != '.')
            *cursor = '_';
    }
}

static void inspect_process(const char *root, const char *pid, long long now,
                            unsigned *scanned, unsigned *offenders)
{
    char path[1024];
    char name[17];
    unsigned llvmpipe_threads = 0, lavapipe_threads = 0;
    bool swrast = false, kms_swrast = false, vulkan_lvp = false;
    if (snprintf(path, sizeof(path), "%s/%s/maps", root, pid) >= (int)sizeof(path))
        return;
    FILE *maps = fopen(path, "r");
    if (!maps)
        return;
    (*scanned)++;
    char line[4096];
    while (fgets(line, sizeof(line), maps)) {
        swrast |= strstr(line, "/swrast_dri.so") != NULL;
        kms_swrast |= strstr(line, "kms_swrast_dri.so") != NULL;
        vulkan_lvp |= strstr(line, "libvulkan_lvp.so") != NULL;
        if (swrast && kms_swrast && vulkan_lvp)
            break;
    }
    fclose(maps);
    if (snprintf(path, sizeof(path), "%s/%s/task", root, pid) >= (int)sizeof(path))
        return;
    DIR *tasks = opendir(path);
    if (tasks) {
        struct dirent *entry;
        while ((entry = readdir(tasks))) {
            if (!pid_name(entry->d_name))
                continue;
            char task_comm[1024];
            if (snprintf(task_comm, sizeof(task_comm), "%s/%s/comm", path,
                         entry->d_name) >= (int)sizeof(task_comm))
                continue;
            read_comm(task_comm, name);
            if (strncmp(name, "llvmpipe-", 9) == 0)
                llvmpipe_threads++;
            if (strncmp(name, "lavapipe", 8) == 0 || strncmp(name, "lvp-", 4) == 0)
                lavapipe_threads++;
        }
        closedir(tasks);
    }
    if (!llvmpipe_threads && !lavapipe_threads && !swrast && !kms_swrast && !vulkan_lvp)
        return;
    if (snprintf(path, sizeof(path), "%s/%s/comm", root, pid) >= (int)sizeof(path))
        return;
    read_comm(path, name);
    printf("bench_softrender unix_s=%lld pid=%s comm=%s llvmpipe_threads=%u lavapipe_threads=%u swrast_dri=%u kms_swrast=%u libvulkan_lvp=%u\n",
           now, pid, name, llvmpipe_threads, lavapipe_threads,
           swrast, kms_swrast, vulkan_lvp);
    (*offenders)++;
}

int main(int argc, char **argv)
{
    const char *root = "/proc";
    if (argc == 2)
        root = argv[1];
    else if (argc != 1) {
        fprintf(stderr, "usage: %s [proc-root]\n", argv[0]);
        return 2;
    }
    DIR *proc = opendir(root);
    if (!proc) {
        perror(root);
        return 1;
    }
    time_t time_now = time(NULL);
    if (time_now == (time_t)-1) {
        perror("time");
        closedir(proc);
        return 1;
    }
    unsigned scanned = 0, offenders = 0;
    struct dirent *entry;
    while ((entry = readdir(proc))) {
        if (pid_name(entry->d_name))
            inspect_process(root, entry->d_name, (long long)time_now,
                            &scanned, &offenders);
    }
    closedir(proc);
    printf("bench_softrender_summary unix_s=%lld scanned=%u offenders=%u\n",
           (long long)time_now, scanned, offenders);
    return fflush(stdout) == EOF ? 1 : 0;
}
