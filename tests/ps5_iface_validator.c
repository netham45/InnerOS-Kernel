#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "phase3_module1060.h"

int main(int argc, char **argv)
{
    FILE *file;
    long size;
    uint8_t *bytes;
    phase3_blob_view_t parsed;
    int verdict;
    if (argc != 2 || !(file = fopen(argv[1], "rb"))) return 2;
    if (fseek(file, 0, SEEK_END) || (size = ftell(file)) <= 0 ||
        fseek(file, 0, SEEK_SET) || !(bytes = malloc((size_t)size)) ||
        fread(bytes, 1, (size_t)size, file) != (size_t)size)
        return 3;
    fclose(file);
    verdict = phase3_blob_validate(bytes, (size_t)size, &parsed);
    if (verdict || parsed.header.init_offset >= parsed.header.image_size ||
        parsed.header.dispatch_offset >= parsed.header.image_size) {
        fprintf(stderr, "loader validator verdict=%d\n", verdict);
        return 1;
    }
    printf("user loader validator exit0; file_size=%ld image_size=%llu init=%llu dispatch=%llu\n",
           size, (unsigned long long)parsed.header.image_size,
           (unsigned long long)parsed.header.init_offset,
           (unsigned long long)parsed.header.dispatch_offset);
    free(bytes);
    return 0;
}
