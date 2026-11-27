#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
    int descriptors[2];
    char input[600];
    char output[640];

    memset(input, 'x', sizeof(input));
    input[sizeof(input) - 1] = '\0';
    assert(pipe(descriptors) == 0);
    assert(dprintf(descriptors[1], "prefix:%s:%d", input, 42) ==
        7 + (int)strlen(input) + 3);
    close(descriptors[1]);
    ssize_t count = read(descriptors[0], output, sizeof(output));
    assert(count == 7 + (ssize_t)strlen(input) + 3);
    output[count] = '\0';
    assert(strncmp(output, "prefix:", 7) == 0);
    assert(strcmp(output + count - 3, ":42") == 0);
    close(descriptors[0]);
    puts("dprintf compatibility: PASS");
    return 0;
}
